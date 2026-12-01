#ifndef AUDIO_RECORDER_H
#define AUDIO_RECORDER_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// 录音方向：上行是用户说话，下行是服务端回话。
enum class RecordDirection {
    kUplink,
    kDownlink,
};

// 本地语音录音：把一段 PCM 落成 WAV。
//
// 上行取自 AFE 处理后的上行音频（16kHz / 16bit / 单声道），与发给服务端的数据同源；
// 下行取自 Opus 解码后的播放 PCM，与写进 I2S 的数据同源。
// 两条链路可以同时各录一份，互不影响。
//
// 所有 FAT 操作（挂载、打开、写入、回填 WAV 头）都在本类自己的低优先级任务里执行，
// 音频任务只做一次内存拷贝入队，不会因为 Flash 写入而阻塞音频路径。
class AudioRecorder {
public:
    AudioRecorder() = default;
    ~AudioRecorder();

    AudioRecorder(const AudioRecorder&) = delete;
    AudioRecorder& operator=(const AudioRecorder&) = delete;

    // 开始一段新录音。filename 只给裸文件名（不含路径），由调用方按方向决定前缀。
    // 该方向已在录音时返回 false，不会打断正在进行的录音。
    bool Start(RecordDirection direction, const std::string& filename);
    // 追加 PCM。该方向未在录音时直接丢弃。
    void Feed(RecordDirection direction, const std::vector<int16_t>& pcm);
    // 请求收尾：排空队列后回填 WAV 头并关闭文件。异步执行。
    void Stop(RecordDirection direction);

    // 等待已提交的命令全部执行完。仅供关机/调试使用。
    void Flush();

    bool IsRecording(RecordDirection direction) const;
    // 最近一次保存成功的文件完整路径；未保存过时为空。
    std::string LastFilePath(RecordDirection direction) const;

    // 单段录音的上限字节数（由 Kconfig 决定）。
    static uint32_t MaxRecordBytes();
    // 下行单段固定 3 秒，与上行 30 秒上限无关。
    static constexpr uint32_t kDownlinkSeconds = 3;
    static constexpr uint32_t kDownlinkRecordBytes = kDownlinkSeconds * 16000 * 2;

private:
    enum class CommandType {
        kStart,
        kData,
        kStop,
    };

    struct Command {
        CommandType type = CommandType::kData;
        RecordDirection direction = RecordDirection::kUplink;
        std::string name;
        std::vector<int16_t> pcm;
    };

    // 每个方向一个独立文件句柄，上行和下行可以同时录制。
    struct Channel {
        bool recording = false;
        std::atomic<uint32_t> dropped_blocks{0};
        std::string last_filepath;
        // 仅写入任务访问。
        FILE* file = nullptr;
        uint32_t bytes_written = 0;
    };

    static size_t Idx(RecordDirection direction) {
        return direction == RecordDirection::kUplink ? 0 : 1;
    }

    void EnsureTaskLocked();
    void WriterTask();
    static void WriterTaskEntry(void* arg);

    // 以下方法只在写入任务里调用，调用时已释放 mutex_。
    bool Mount();
    void PruneOldRecords(RecordDirection direction);
    bool OpenFile(Channel& ch, const std::string& filename);
    void WritePcm(Channel& ch, const std::vector<int16_t>& pcm);
    void CloseFile(Channel& ch);
    void WriteWavHeader(Channel& ch, uint32_t data_bytes);

    mutable std::mutex mutex_;
    std::condition_variable cv_;

    std::deque<Command> commands_;
    size_t pending_bytes_ = 0;
    bool writing_ = false;
    bool exiting_ = false;
    TaskHandle_t task_ = nullptr;
    Channel channels_[2];
};

#endif  // AUDIO_RECORDER_H
