#ifndef LATENCY_TURN_TIMING_H
#define LATENCY_TURN_TIMING_H

#include <cstdint>
#include <mutex>

namespace latency {

// 单轮语音时延记录：说话开始 / 说话结束 / 收到第一帧回复音频。
//
// 一轮 = 一次进入 listening 到下一次进入 listening 之间。这样可以把上一轮
// 遗留在 speaking 尾部的 VAD 边沿挡在轮次之外（无 AEC 的单麦板尤甚）。
//
// 三个时刻都是 esp_timer_get_time() 单调时钟微秒，同轴，可直接相减。
// 仅打印串口，不落盘、不上报。
//
// 串口输出（grep "LATENCY"），边沿逐条打印，另有每轮一条汇总：
//   LATENCY: TURN_BEGIN turn=1
//   LATENCY: SPEECH_START turn=1 t_us=... server_ms=... reason=first
//   LATENCY: SPEECH_END turn=1 t_us=... server_ms=... segment_ms=1800 reason=accepted ...
//   LATENCY: FIRST_AUDIO_RX turn=1 t_us=... server_ms=... end_to_rx_ms=320 start_to_rx_ms=2100
//   LATENCY: TURN_SUMMARY turn=1 reason=first_audio speech_start_us=... ...
class TurnTiming {
public:
    static TurnTiming& GetInstance();

    TurnTiming(const TurnTiming&) = delete;
    TurnTiming& operator=(const TurnTiming&) = delete;

    // 进入 listening：结束上一轮（必要时补打印）并开始新的一轮。
    void BeginListening();
    // 用户开口：本轮第一次起音生效，后续 VAD 抖动不改写。
    void OnSpeechStart(int64_t mono_us);
    // 用户说完：取本轮最后一次落音；本轮尚未起音时忽略（属于上一轮的尾巴）。
    void OnSpeechEnd(int64_t mono_us);
    // 收到服务端首帧音频（每轮只记录第一帧）。
    void OnFirstAudioReceived(int64_t mono_us);
    // 首帧音频真正写入 I2S（≈扬声器出声）。
    void OnFirstAudioOutput(int64_t received_us, int64_t output_us);
    // 会话结束（通道关闭）：补打印尚未输出的轮次。
    void Finish();

private:
    TurnTiming() = default;
    ~TurnTiming() = default;

    void PrintLocked(const char* reason);
    void CloseTurnLocked();
    void ResetLocked();
    bool CommitSegmentLocked();

    mutable std::mutex mutex_;
    uint32_t turn_ = 0;
    bool in_listening_ = false;
    bool output_reported_ = false;
    // 当前有效语音段：相邻段间隔超过 kSegmentGapUs 就换句，短于 kMinSegmentUs 视为噪声。
    int64_t segment_start_us_ = 0;
    int64_t segment_end_us_ = 0;
    // 输出用的权威时间点（首个有效段起点 / 末个有效段终点）。
    int64_t speech_start_us_ = 0;
    int64_t speech_end_us_ = 0;
    int64_t printed_speech_end_us_ = 0;
    int64_t first_rx_us_ = 0;
    int64_t first_output_us_ = 0;
    // 一句话内部累计静音：超过 kMaxInnerSilenceUs 就以最新一段重新起算。
    int64_t inner_silence_us_ = 0;
    // 段数与有效段累计时长，用于判断 VAD 是否把一句话切碎。
    uint32_t segments_ = 0;
    int64_t active_us_ = 0;
    uint32_t dropped_segments_ = 0;
};

}  // namespace latency

#endif  // LATENCY_TURN_TIMING_H
