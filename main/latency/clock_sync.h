#ifndef LATENCY_CLOCK_SYNC_H
#define LATENCY_CLOCK_SYNC_H

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

#include <esp_timer.h>

namespace latency {

// 设备单调时钟与服务端时钟的粗对齐（仅用于时延测量调试）。
//
// 每次音频通道打开后，通过 WebSocket 文本帧发送若干探针：
//   发: {"type":"time_sync","id":N,"mono_us":T}
//   回: {"type":"time_sync","id":N,"mono_us":T,"server_ms":S}
// 取 RTT 最小的样本作为锚点，假设上下行对称：
//   server_ms(mono_us) ≈ mono_us / 1000 + offset_ms
// 误差上界约为 rtt_ms / 2。
class ClockSync {
public:
    static ClockSync& GetInstance();

    ClockSync(const ClockSync&) = delete;
    ClockSync& operator=(const ClockSync&) = delete;

    // 注册文本帧发送函数（由 Application 绑定到 Protocol）。
    void SetSender(std::function<bool(const std::string&)> sender);

    // 开始一轮同步（音频通道建立时调用）。
    void Start();
    // 音频通道关闭时调用，停止后续探针。
    void Stop();

    // 收到 type=time_sync 回包时调用。
    void OnReply(uint32_t id, int64_t mono_us_echo, int64_t server_ms, int64_t recv_mono_us);

    bool valid() const;
    int64_t offset_ms() const;
    // 本轮样本中的最小 RTT（用它定锚点，受排队影响最小）。
    int64_t rtt_ms() const;
    // 本轮样本中的最大 RTT，用于观察链路抖动；无有效样本时返回 -1。
    int64_t rtt_max_ms() const;

    // 把设备单调时钟（微秒）换算成服务端 epoch 毫秒；未对齐时返回 -1。
    int64_t ToServerMs(int64_t mono_us) const;

private:
    ClockSync() = default;
    ~ClockSync() = default;

    void EnsureTimerLocked();
    void ArmTimerLocked();
    void SendNextProbe(std::unique_lock<std::mutex>& lock);
    static void OnTimer(void* arg);
    void FinishLocked(bool ok, const char* reason);

    mutable std::mutex mutex_;
    std::function<bool(const std::string&)> sender_;
    esp_timer_handle_t timer_ = nullptr;

    bool active_ = false;
    uint32_t next_id_ = 1;
    uint32_t sent_ = 0;
    uint32_t received_ = 0;
    int64_t round_start_us_ = 0;
    // 当前等待回包的探针；0 表示没有悬挂中的探针。
    uint32_t pending_id_ = 0;
    int64_t pending_mono_us_ = 0;

    bool best_valid_ = false;
    int64_t best_rtt_us_ = 0;
    // 本轮所有有效样本的最大 RTT：只用于诊断抖动，不参与锚点计算。
    int64_t max_rtt_us_ = 0;
    int64_t best_anchor_mono_us_ = 0;
    int64_t best_anchor_server_ms_ = 0;
};

}  // namespace latency

#endif  // LATENCY_CLOCK_SYNC_H
