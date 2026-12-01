#include "turn_timing.h"

#include "clock_sync.h"

#include <esp_log.h>

#include <string>

namespace latency {
namespace {

constexpr char kTag[] = "LATENCY";

// 判定“新的一句”：相邻语音段间隔超过该值时不并入同一轮首末跨度。
// 无 AEC 的单麦板 VAD 会在静默期给出零散误触发，必须靠停顿切分隔离。
constexpr int64_t kSegmentGapUs = 1500 * 1000;
// 短于该值的语音段视为噪声（咳嗽、碰撞、VAD 抖动），不计入说话时长。
// 必须 >= AFE 的 vad_min_noise_ms（当前 300ms）：否则 VAD 不可能在这么短的
// 时间内判出落音，把它算作有效语音只会让 active_ms 虚高。
constexpr int64_t kMinSegmentUs = 300 * 1000;
// 一句话内部累计静音超过该值：说明前面的段其实是静默期误触发，
// 以最近一段重新起算，避免 speech_ms 被拉成十几秒。
constexpr int64_t kMaxInnerSilenceUs = 2000 * 1000;

std::string Num(int64_t v) { return std::to_string(static_cast<long long>(v)); }

// 未取到值时输出 unknown，避免下游把 0 当成真实时间戳。
std::string Us(int64_t v) { return v > 0 ? Num(v) : std::string("unknown"); }

std::string ServerMs(int64_t mono_us) {
    if (mono_us <= 0) {
        return "unknown";
    }
    const int64_t server_ms = ClockSync::GetInstance().ToServerMs(mono_us);
    if (server_ms <= 0) {
        return "unknown";
    }
    return Num(server_ms);
}

std::string DiffMs(int64_t from_us, int64_t to_us) {
    if (from_us <= 0 || to_us <= 0) {
        return "unknown";
    }
    return Num((to_us - from_us) / 1000);
}

}  // namespace

TurnTiming& TurnTiming::GetInstance() {
    static TurnTiming instance;
    return instance;
}

void TurnTiming::BeginListening() {
    std::lock_guard<std::mutex> lock(mutex_);
    // 上一轮到此为止：例如服务端主动问候、或整轮没有下行音频。
    CloseTurnLocked();
    ResetLocked();
    in_listening_ = true;
    ++turn_;
    ESP_LOGI(kTag, "TURN_BEGIN turn=%u", static_cast<unsigned>(turn_));
}
void TurnTiming::OnSpeechStart(int64_t mono_us) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (mono_us <= 0) {
        return;
    }
    // 不在 listening 窗口内（speaking 尾部 / idle）的边沿一律丢弃。
    if (!in_listening_) {
        ESP_LOGI(kTag, "SPEECH_START turn=%u t_us=%s server_ms=%s dropped=not_listening",
                 static_cast<unsigned>(turn_), Us(mono_us).c_str(), ServerMs(mono_us).c_str());
        return;
    }

    const char* reason = "first";
    if (first_rx_us_ != 0) {
        // 本轮已收到回复音频后又起音：realtime 模式下这是新的一轮。
        CloseTurnLocked();
        ResetLocked();
        in_listening_ = true;
        ++turn_;
        reason = "new_turn";
    } else if (segment_end_us_ != 0 && mono_us - segment_end_us_ > kSegmentGapUs) {
        // 离上一段太久：判定为新的一句，丢弃之前累积的首末跨度，
        // 避免长时间静默里的 VAD 误触发把 speech_ms 拉成几十秒。
        speech_start_us_ = 0;
        speech_end_us_ = 0;
        active_us_ = 0;
        segments_ = 0;
        dropped_segments_ = 0;
        inner_silence_us_ = 0;
        reason = "new_sentence";
    } else if (segment_start_us_ != 0) {
        // 上一段还没落音又来了起音：以新起点为准。
        reason = "restart";
    } else if (speech_start_us_ != 0) {
        // 同一句话被 VAD 切成多段，这是后续段。
        reason = "next_segment";
    }

    segment_start_us_ = mono_us;
    segment_end_us_ = 0;
    ESP_LOGI(kTag, "SPEECH_START turn=%u t_us=%s server_ms=%s reason=%s",
             static_cast<unsigned>(turn_), Us(mono_us).c_str(), ServerMs(mono_us).c_str(), reason);
}

void TurnTiming::OnSpeechEnd(int64_t mono_us) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (mono_us <= 0) {
        return;
    }
    if (segment_start_us_ == 0) {
        // 本轮还没起音就收到落音：属于上一轮遗留的尾部边沿。
        ESP_LOGI(kTag, "SPEECH_END turn=%u t_us=%s server_ms=%s dropped=no_start",
                 static_cast<unsigned>(turn_), Us(mono_us).c_str(), ServerMs(mono_us).c_str());
        return;
    }

    segment_end_us_ = mono_us;
    const int64_t segment_ms = (mono_us - segment_start_us_) / 1000;
    const bool accepted = CommitSegmentLocked();
    // speech_ms：本轮开口到此刻的跨度；active_ms：真实发声累计（不含静音）。
    ESP_LOGI(kTag,
             "SPEECH_END turn=%u t_us=%s server_ms=%s segment_ms=%lld reason=%s"
             " speech_ms=%s active_ms=%s segments=%u dropped=%u",
             static_cast<unsigned>(turn_), Us(mono_us).c_str(), ServerMs(mono_us).c_str(),
             static_cast<long long>(segment_ms), accepted ? "accepted" : "noise",
             DiffMs(speech_start_us_, speech_end_us_).c_str(),
             active_us_ > 0 ? Num(active_us_ / 1000).c_str() : "unknown",
             static_cast<unsigned>(segments_), static_cast<unsigned>(dropped_segments_));
}

// 把刚结束的一段并入本轮首末跨度。过短的段视为噪声丢弃。
// 返回 true 表示该段已计入。
bool TurnTiming::CommitSegmentLocked() {
    if (segment_start_us_ == 0 || segment_end_us_ <= segment_start_us_) {
        return false;
    }
    const int64_t duration_us = segment_end_us_ - segment_start_us_;
    if (duration_us < kMinSegmentUs) {
        ++dropped_segments_;
        segment_start_us_ = 0;
        segment_end_us_ = 0;
        return false;
    }

    // 段内静音累计过多：说明之前那些“段”是静默期的零散误触发。
    // 以本段为新的起点重新计算，否则 speech_ms 会被拉成十几秒。
    if (speech_end_us_ != 0) {
        const int64_t gap_us = segment_start_us_ - speech_end_us_;
        if (gap_us > 0) {
            inner_silence_us_ += gap_us;
        }
        if (inner_silence_us_ > kMaxInnerSilenceUs) {
            speech_start_us_ = segment_start_us_;
            active_us_ = 0;
            segments_ = 0;
            inner_silence_us_ = 0;
        }
    }

    if (speech_start_us_ == 0) {
        speech_start_us_ = segment_start_us_;
    }
    // 用户补说半句：结束时刻更新到更晚的一次。
    speech_end_us_ = segment_end_us_;
    active_us_ += duration_us;
    ++segments_;
    segment_start_us_ = 0;
    return true;
}

void TurnTiming::OnFirstAudioReceived(int64_t mono_us) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (mono_us <= 0) {
        return;
    }
    if (first_rx_us_ != 0) {
        // 每轮只报首帧；后续帧不刷屏。
        return;
    }
    first_rx_us_ = mono_us;
    // speech_end_to_rx_ms：说完 → 首帧到达（上行传输 + 服务端 ASR/LLM/TTS）。
    ESP_LOGI(kTag,
             "FIRST_AUDIO_RX turn=%u t_us=%s server_ms=%s"
             " speech_end_to_rx_ms=%s start_to_rx_ms=%s clock_rtt_ms=%lld clock_rtt_max_ms=%lld",
             static_cast<unsigned>(turn_), Us(mono_us).c_str(), ServerMs(mono_us).c_str(),
             DiffMs(speech_end_us_, mono_us).c_str(), DiffMs(speech_start_us_, mono_us).c_str(),
             static_cast<long long>(ClockSync::GetInstance().rtt_ms()),
             static_cast<long long>(ClockSync::GetInstance().rtt_max_ms()));
    // 汇总行不在这里打：出声时刻还没到，打完会出现 unknown 字段。
    // 统一在 OnFirstAudioOutput() 出声后输出完整的一轮。
    printed_speech_end_us_ = speech_end_us_;
}

void TurnTiming::OnFirstAudioOutput(int64_t received_us, int64_t output_us) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (output_us <= 0 || output_reported_) {
        return;
    }
    output_reported_ = true;
    first_output_us_ = output_us;

    // 核心指标：说话结束 → 第一帧声音写入 I2S，统一用整数毫秒。
    // speech_end_to_output = speech_end_to_rx（网络+服务端）+ rx_to_output（端侧解码/排队）。
    ESP_LOGI(kTag,
             "E2E turn=%u speech_end_to_output_ms=%s = speech_end_to_rx_ms=%s + rx_to_output_ms=%s",
             static_cast<unsigned>(turn_), DiffMs(speech_end_us_, output_us).c_str(),
             DiffMs(speech_end_us_, first_rx_us_).c_str(), DiffMs(first_rx_us_, output_us).c_str());

    // downlink_ms：首帧到达 → 写入 I2S（解码 + 重采样 + 播放排队），端侧下行耗时。
    // end_to_output_ms：说完 → 扬声器出声，用户感知的完整延迟。
    ESP_LOGI(kTag,
             "FIRST_AUDIO_OUT turn=%u t_us=%s server_ms=%s received_us=%s"
             " downlink_ms=%s end_to_output_ms=%s start_to_output_ms=%s",
             static_cast<unsigned>(turn_), Us(output_us).c_str(), ServerMs(output_us).c_str(),
             Us(received_us).c_str(), DiffMs(received_us, output_us).c_str(),
             DiffMs(speech_end_us_, output_us).c_str(),
             DiffMs(speech_start_us_, output_us).c_str());

    // 出声后输出完整汇总：此时三个时间点与出声时刻都已确定，不会出现 unknown。
    PrintLocked("first_output");
    printed_speech_end_us_ = speech_end_us_;
}

void TurnTiming::Finish() {
    std::lock_guard<std::mutex> lock(mutex_);
    CloseTurnLocked();
    ResetLocked();
}

void TurnTiming::CloseTurnLocked() {
    // 没有任何时间点的一轮（例如刚进入 listening 就退出）不打印。
    if (speech_start_us_ == 0 && speech_end_us_ == 0 && first_rx_us_ == 0) {
        return;
    }
    if (output_reported_) {
        // 已出声：只有"说完"边沿在出声后才补到时才重打。
        if (speech_end_us_ != printed_speech_end_us_) {
            PrintLocked("turn_end");
        }
        return;
    }
    // 整轮没有出声（无下行音频 / 被打断 / 纯文本回复）。
    PrintLocked("no_output");
}

void TurnTiming::ResetLocked() {
    in_listening_ = false;
    segment_start_us_ = 0;
    segment_end_us_ = 0;
    speech_start_us_ = 0;
    speech_end_us_ = 0;
    printed_speech_end_us_ = 0;
    first_rx_us_ = 0;
    first_output_us_ = 0;
    output_reported_ = false;
    inner_silence_us_ = 0;
    segments_ = 0;
    active_us_ = 0;
    dropped_segments_ = 0;
}

void TurnTiming::PrintLocked(const char* reason) {
    // 核心指标放最前面：说完 → 第一帧声音写入 I2S（毫秒），一眼可见。
    std::string line = "TURN_SUMMARY turn=" + Num(turn_) + " reason=" + reason;
    line += " speech_end_to_output_ms=" + DiffMs(speech_end_us_, first_output_us_);
    line += " (= speech_end_to_rx_ms=" + DiffMs(speech_end_us_, first_rx_us_);
    line += " + rx_to_output_ms=" + DiffMs(first_rx_us_, first_output_us_) + ")";
    line += " | speech_ms=" + DiffMs(speech_start_us_, speech_end_us_);
    line += " active_ms=" + (active_us_ > 0 ? Num(active_us_ / 1000) : std::string("unknown"));
    line += " start_to_output_ms=" + DiffMs(speech_start_us_, first_output_us_);
    line += " segments=" + Num(segments_) + " dropped=" + Num(dropped_segments_);
    line += " | speech_start_us=" + Us(speech_start_us_);
    line += " speech_end_us=" + Us(speech_end_us_);
    line += " first_rx_us=" + Us(first_rx_us_);
    line += " first_output_us=" + Us(first_output_us_);
    line += " | speech_start_server_ms=" + ServerMs(speech_start_us_);
    line += " speech_end_server_ms=" + ServerMs(speech_end_us_);
    line += " first_rx_server_ms=" + ServerMs(first_rx_us_);
    line += " first_output_server_ms=" + ServerMs(first_output_us_);
    line += " clock_rtt_ms=" + Num(ClockSync::GetInstance().rtt_ms());
    line += " clock_rtt_max_ms=" + Num(ClockSync::GetInstance().rtt_max_ms());
    ESP_LOGI(kTag, "%s", line.c_str());
}

}  // namespace latency
