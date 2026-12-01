#include "clock_sync.h"

#include <esp_log.h>

#include <cstdio>

namespace latency {
namespace {

constexpr char kTag[] = "ClockSync";
// 每轮探针数量与间隔：太小会和上行音频抢带宽，太大则整轮耗时接近首句延迟。
constexpr uint32_t kProbeCount = 4;
constexpr int64_t kProbeIntervalUs = 150 * 1000;

int64_t NowUs() { return esp_timer_get_time(); }

}  // namespace

ClockSync& ClockSync::GetInstance() {
    static ClockSync instance;
    return instance;
}

void ClockSync::SetSender(std::function<bool(const std::string&)> sender) {
    std::lock_guard<std::mutex> lock(mutex_);
    sender_ = std::move(sender);
}

void ClockSync::Start() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!sender_) {
        return;
    }
    active_ = true;
    sent_ = 0;
    received_ = 0;
    pending_id_ = 0;
    pending_mono_us_ = 0;
    round_start_us_ = NowUs();
    // 新会话重新评估：旧锚点可能因晶振漂移而过期。
    best_valid_ = false;
    best_rtt_us_ = 0;
    max_rtt_us_ = 0;
    best_anchor_mono_us_ = 0;
    best_anchor_server_ms_ = 0;

    EnsureTimerLocked();
    // 首次探针由定时器任务发出，避免在调用方（主事件循环）里阻塞一个网络往返。
    if (timer_ != nullptr) {
        esp_timer_stop(timer_);
        esp_timer_start_once(timer_, 0);
    } else {
        SendNextProbe(lock);
    }
}

void ClockSync::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    active_ = false;
    pending_id_ = 0;
    pending_mono_us_ = 0;
    if (timer_ != nullptr) {
        esp_timer_stop(timer_);
    }
}

void ClockSync::EnsureTimerLocked() {
    if (timer_ != nullptr) {
        return;
    }
    // 单次定时器：每次投递后重新 arm，用于推进下一发并处理丢包。
    esp_timer_create_args_t args = {
        .callback = &ClockSync::OnTimer,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "clock_sync",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&args, &timer_) != ESP_OK) {
        ESP_LOGE(kTag, "failed to create sync timer");
        timer_ = nullptr;
    }
}

void ClockSync::ArmTimerLocked() {
    if (timer_ != nullptr) {
        esp_timer_stop(timer_);
        esp_timer_start_once(timer_, kProbeIntervalUs);
    }
}

void ClockSync::OnTimer(void* arg) {
    auto* self = static_cast<ClockSync*>(arg);
    std::unique_lock<std::mutex> lock(self->mutex_);
    if (!self->active_) {
        return;
    }
    // 上一个探针超时未回：放弃它，继续下一发。
    self->pending_id_ = 0;
    self->pending_mono_us_ = 0;
    self->SendNextProbe(lock);
}

// 必须在持有 mutex_ 时调用。发送动作在锁外执行：传输层可能阻塞一个往返，
// 而 WebSocket 接收线程会调用 OnReply() 获取同一把锁。
void ClockSync::SendNextProbe(std::unique_lock<std::mutex>& lock) {
    if (!active_ || !sender_ || sent_ >= kProbeCount) {
        if (active_ && pending_id_ == 0) {
            FinishLocked(received_ > 0, received_ > 0 ? "done" : "all_lost");
        }
        return;
    }

    const uint32_t id = next_id_++;
    const int64_t mono_us = NowUs();
    pending_id_ = id;
    pending_mono_us_ = mono_us;
    ++sent_;
    ArmTimerLocked();

    // CONFIG_NEWLIB_NANO_FORMAT=y 时 snprintf 不支持 %lld，统一用 std::to_string。
    const std::string payload = "{\"type\":\"time_sync\",\"id\":" + std::to_string(id) +
                                ",\"mono_us\":" + std::to_string(mono_us) + "}";
    auto sender = sender_;

    lock.unlock();
    const bool ok = sender(payload);
    lock.lock();

    if (!ok && active_) {
        // 发送失败不计入有效样本，直接结束本轮，避免在坏链路上反复重试。
        FinishLocked(false, "send_failed");
    }
}

void ClockSync::OnReply(uint32_t id, int64_t mono_us_echo, int64_t server_ms,
                        int64_t recv_mono_us) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_) {
        return;
    }
    // 只接受当前悬挂中的探针，避免迟到回包污染样本。
    if (id == 0 || id != pending_id_) {
        return;
    }
    const int64_t sent_us =
        pending_mono_us_ > 0 ? pending_mono_us_ : (mono_us_echo > 0 ? mono_us_echo : 0);
    pending_id_ = 0;
    pending_mono_us_ = 0;
    ++received_;

    if (sent_us > 0 && recv_mono_us > sent_us && server_ms > 0) {
        const int64_t rtt_us = recv_mono_us - sent_us;
        // 最大 RTT 只用于观察抖动，不参与锚点选择。
        if (rtt_us > max_rtt_us_) {
            max_rtt_us_ = rtt_us;
        }
        // NTP 经典做法：最小 RTT 的样本受排队影响最小。
        if (!best_valid_ || rtt_us < best_rtt_us_) {
            best_valid_ = true;
            best_rtt_us_ = rtt_us;
            best_anchor_mono_us_ = sent_us + rtt_us / 2;
            best_anchor_server_ms_ = server_ms;
        }
    }

    if (received_ >= kProbeCount) {
        FinishLocked(best_valid_, best_valid_ ? "done" : "no_valid_sample");
    }
}

void ClockSync::FinishLocked(bool ok, const char* reason) {
    active_ = false;
    pending_id_ = 0;
    pending_mono_us_ = 0;
    if (timer_ != nullptr) {
        esp_timer_stop(timer_);
    }

    if (!ok) {
        ESP_LOGW(kTag, "sync failed (%s): samples=%u/%u", reason, static_cast<unsigned>(received_),
                 static_cast<unsigned>(sent_));
        return;
    }

    const int64_t rtt_ms = best_rtt_us_ / 1000;
    const int64_t rtt_max_ms = max_rtt_us_ / 1000;
    const int64_t offset_ms = best_anchor_server_ms_ - best_anchor_mono_us_ / 1000;
    // offset_ms 是 epoch 量级（~1.8e12），不能放进 32 位 int。
    ESP_LOGI(kTag, "synced: rtt=%lld ms rtt_max=%lld ms offset=%lld ms samples=%u/%u",
             static_cast<long long>(rtt_ms), static_cast<long long>(rtt_max_ms),
             static_cast<long long>(offset_ms), static_cast<unsigned>(received_),
             static_cast<unsigned>(sent_));
}

bool ClockSync::valid() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return best_valid_;
}

int64_t ClockSync::offset_ms() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return best_valid_ ? best_anchor_server_ms_ - best_anchor_mono_us_ / 1000 : -1;
}

int64_t ClockSync::rtt_ms() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return best_valid_ ? best_rtt_us_ / 1000 : -1;
}

int64_t ClockSync::rtt_max_ms() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return best_valid_ ? max_rtt_us_ / 1000 : -1;
}

int64_t ClockSync::ToServerMs(int64_t mono_us) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!best_valid_ || mono_us <= 0) {
        return -1;
    }
    return mono_us / 1000 + (best_anchor_server_ms_ - best_anchor_mono_us_ / 1000);
}

}  // namespace latency
