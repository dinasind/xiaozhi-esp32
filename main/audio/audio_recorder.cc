#include "audio_recorder.h"

#include "sdkconfig.h"

#if CONFIG_AUDIO_LOCAL_RECORD

#include <esp_err.h>
#include <esp_log.h>
#include <esp_vfs_fat.h>
#include <dirent.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>

namespace {

constexpr char kTag[] = "AudioRecorder";
constexpr char kMountPoint[] = "/rec";
// 文件名前缀，用于识别本模块写的录音文件并区分方向。
constexpr char kUplinkPrefix[] = "up_";
constexpr char kDownlinkPrefix[] = "down_";

// WAV 固定参数：16kHz / 16bit / mono。
constexpr uint32_t kSampleRate = 16000;
constexpr uint16_t kChannels = 1;
constexpr uint16_t kBitsPerSample = 16;
constexpr uint32_t kByteRate = kSampleRate * kChannels * (kBitsPerSample / 8);

// 未落盘音频的内存上限：上下行合计约 3 秒 16kHz 单声道 PCM。
// 音频任务只做入队；超过上限时丢最旧的音频块，绝不让 Flash 写入反压音频路径。
constexpr size_t kMaxPendingBytes = 3 * kByteRate;

constexpr uint32_t kWriterTaskStack = 4096;
constexpr UBaseType_t kWriterTaskPriority = 2;

void WriteLe16(FILE* f, uint16_t v) {
    const uint8_t buf[2] = {static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8)};
    fwrite(buf, 1, sizeof(buf), f);
}

void WriteLe32(FILE* f, uint32_t v) {
    const uint8_t buf[4] = {static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8),
                            static_cast<uint8_t>(v >> 16), static_cast<uint8_t>(v >> 24)};
    fwrite(buf, 1, sizeof(buf), f);
}

// 排序键 = 文件名里的 YYYYmmdd-HHMMSS-mmm（去掉方向前缀）。
// 必须这样排而不是按整个文件名字典序：'d' < 'u'，否则所有 down_ 会永远排在最前，
// 清理时把下行录音优先删光。
std::string SortKeyOf(const char* name) {
    size_t prefix_len = strlen(kDownlinkPrefix);
    if (strncmp(name, kUplinkPrefix, strlen(kUplinkPrefix)) == 0) {
        prefix_len = strlen(kUplinkPrefix);
    }
    return std::string(name + prefix_len);
}

}  // namespace

AudioRecorder::~AudioRecorder() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        exiting_ = true;
    }
    cv_.notify_all();
    // 等写入任务把队列排空、关文件并自行退出，避免它在析构后继续访问成员。
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [this]() { return task_ == nullptr; });
}

uint32_t AudioRecorder::MaxRecordBytes() { return CONFIG_AUDIO_LOCAL_RECORD_MAX_SEC * kByteRate; }

bool AudioRecorder::IsRecording(RecordDirection direction) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return channels_[Idx(direction)].recording;
}

std::string AudioRecorder::LastFilePath(RecordDirection direction) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return channels_[Idx(direction)].last_filepath;
}

void AudioRecorder::EnsureTaskLocked() {
    if (task_ != nullptr || exiting_) {
        return;
    }
    if (xTaskCreate(&AudioRecorder::WriterTaskEntry, "audio_rec", kWriterTaskStack, this,
                    kWriterTaskPriority, &task_) != pdPASS) {
        ESP_LOGE(kTag, "Failed to create writer task");
        task_ = nullptr;
    }
}

void AudioRecorder::WriterTaskEntry(void* arg) { static_cast<AudioRecorder*>(arg)->WriterTask(); }

bool AudioRecorder::Start(RecordDirection direction, const std::string& filename) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (exiting_) {
        return false;
    }
    EnsureTaskLocked();
    if (task_ == nullptr) {
        return false;
    }
    Channel& ch = channels_[Idx(direction)];
    if (ch.recording) {
        // 同一方向已在录：不打断它，忽略这次起音。
        return false;
    }
    Command cmd;
    cmd.type = CommandType::kStart;
    cmd.direction = direction;
    cmd.name = filename;
    commands_.push_back(std::move(cmd));
    ch.recording = true;
    cv_.notify_all();
    return true;
}

void AudioRecorder::Feed(RecordDirection direction, const std::vector<int16_t>& pcm) {
    std::lock_guard<std::mutex> lock(mutex_);
    Channel& ch = channels_[Idx(direction)];
    if (!ch.recording || exiting_ || pcm.empty()) {
        return;
    }
    const size_t bytes = pcm.size() * sizeof(int16_t);
    Command cmd;
    cmd.type = CommandType::kData;
    cmd.direction = direction;
    cmd.pcm = pcm;
    commands_.push_back(std::move(cmd));
    pending_bytes_ += bytes;

    // 超预算时丢最旧的音频块；不丢 Start/Stop，保证打开/关闭顺序不变。
    while (pending_bytes_ > kMaxPendingBytes) {
        auto it = std::find_if(commands_.begin(), commands_.end(),
                               [](const Command& c) { return c.type == CommandType::kData; });
        if (it == commands_.end()) {
            break;
        }
        pending_bytes_ -= it->pcm.size() * sizeof(int16_t);
        channels_[Idx(it->direction)].dropped_blocks.fetch_add(1);
        commands_.erase(it);
    }
    cv_.notify_all();
}

void AudioRecorder::Stop(RecordDirection direction) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (exiting_ || task_ == nullptr) {
        return;
    }
    Channel& ch = channels_[Idx(direction)];
    if (!ch.recording) {
        return;
    }
    ch.recording = false;
    Command cmd;
    cmd.type = CommandType::kStop;
    cmd.direction = direction;
    commands_.push_back(std::move(cmd));
    cv_.notify_all();
}

void AudioRecorder::Flush() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (task_ == nullptr) {
        return;
    }
    cv_.wait(lock, [this]() { return commands_.empty() && !writing_; });
}

void AudioRecorder::WriterTask() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
        cv_.wait(lock, [this]() { return !commands_.empty() || exiting_; });

        if (commands_.empty()) {
            // exiting_ 且队列已空：收尾并退出，把句柄交还给析构方。
            lock.unlock();
            CloseFile(channels_[Idx(RecordDirection::kUplink)]);
            CloseFile(channels_[Idx(RecordDirection::kDownlink)]);
            lock.lock();
            task_ = nullptr;
            cv_.notify_all();
            break;
        }

        Command cmd = std::move(commands_.front());
        commands_.pop_front();
        if (cmd.type == CommandType::kData) {
            pending_bytes_ -= cmd.pcm.size() * sizeof(int16_t);
        }
        writing_ = true;
        lock.unlock();

        Channel& ch = channels_[Idx(cmd.direction)];
        switch (cmd.type) {
            case CommandType::kStart:
                CloseFile(ch);
                PruneOldRecords(cmd.direction);
                if (!OpenFile(ch, cmd.name)) {
                    std::lock_guard<std::mutex> inner(mutex_);
                    ch.recording = false;
                }
                break;
            case CommandType::kData:
                WritePcm(ch, cmd.pcm);
                break;
            case CommandType::kStop:
                CloseFile(ch);
                break;
        }

        lock.lock();
        writing_ = false;
        cv_.notify_all();
    }
    lock.unlock();
    vTaskDelete(nullptr);
}

bool AudioRecorder::Mount() {
    DIR* dir = opendir(kMountPoint);
    if (dir != nullptr) {
        closedir(dir);
        return true;
    }
    esp_vfs_fat_mount_config_t config = {};
    config.format_if_mount_failed = true;
    config.max_files = 4;
    config.allocation_unit_size = CONFIG_WL_SECTOR_SIZE;
    config.use_one_fat = false;

    wl_handle_t wl_handle = WL_INVALID_HANDLE;
    esp_err_t err = esp_vfs_fat_spiflash_mount_rw_wl(
        kMountPoint, CONFIG_AUDIO_LOCAL_RECORD_PARTITION, &config, &wl_handle);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to mount %s: %s", CONFIG_AUDIO_LOCAL_RECORD_PARTITION,
                 esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(kTag, "Mounted %s at %s", CONFIG_AUDIO_LOCAL_RECORD_PARTITION, kMountPoint);
    return true;
}

void AudioRecorder::PruneOldRecords(RecordDirection direction) {
    // 按剩余空间清理。三个关键点：
    // 1) 阈值不能超过分区实际可用空间，否则永远不满足，每段都会把文件删光；
    // 2) 必须按文件名里的时间戳排序，而不是整名字典序
    //    （"down_..." < "up_..."，否则下行永远被最先删）；
    // 3) 正在写入的文件不能删。
    uint64_t total = 0;
    uint64_t free_bytes = 0;
    if (esp_vfs_fat_info(kMountPoint, &total, &free_bytes) != ESP_OK) {
        return;
    }
    const uint64_t segment_bytes =
        direction == RecordDirection::kDownlink ? kDownlinkRecordBytes : MaxRecordBytes();
    // 小分区上留不出一整段时退化为「想办法留出一半空间」，避免阈值不可达。
    uint64_t need = std::min<uint64_t>(segment_bytes + 8192, total / 2);
    if (need < 16384) {
        need = 16384;
    }

    std::vector<std::pair<std::string, std::string>> records;  // {时间键, 文件名}
    DIR* dir = opendir(kMountPoint);
    if (dir == nullptr) {
        return;
    }
    struct dirent* entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        if (strncmp(entry->d_name, kUplinkPrefix, strlen(kUplinkPrefix)) != 0 &&
            strncmp(entry->d_name, kDownlinkPrefix, strlen(kDownlinkPrefix)) != 0) {
            continue;
        }
        bool in_use = false;
        for (const Channel& ch : channels_) {
            if (ch.file != nullptr && !ch.last_filepath.empty() &&
                ch.last_filepath.size() >= strlen(entry->d_name) &&
                ch.last_filepath.compare(ch.last_filepath.size() - strlen(entry->d_name),
                                         strlen(entry->d_name), entry->d_name) == 0) {
                in_use = true;
                break;
            }
        }
        if (in_use) {
            continue;
        }
        records.emplace_back(SortKeyOf(entry->d_name), entry->d_name);
    }
    closedir(dir);
    if (records.empty()) {
        return;
    }
    std::sort(records.begin(), records.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    for (const auto& record : records) {
        if (free_bytes >= need) {
            break;
        }
        const std::string path = std::string(kMountPoint) + "/" + record.second;
        if (unlink(path.c_str()) == 0) {
            uint64_t after_free = 0;
            if (esp_vfs_fat_info(kMountPoint, &total, &after_free) == ESP_OK) {
                free_bytes = after_free;
            }
            ESP_LOGI(kTag, "Pruned old record: %s", path.c_str());
        }
    }
    if (free_bytes < need) {
        ESP_LOGW(kTag, "Low space: %llu bytes free, want %llu",
                 static_cast<unsigned long long>(free_bytes),
                 static_cast<unsigned long long>(need));
    }
}

bool AudioRecorder::OpenFile(Channel& ch, const std::string& filename) {
    if (!Mount()) {
        return false;
    }
    const std::string path = std::string(kMountPoint) + "/" + filename;
    ch.file = fopen(path.c_str(), "wb");
    if (ch.file == nullptr) {
        ESP_LOGE(kTag, "Failed to open %s", path.c_str());
        return false;
    }
    ch.bytes_written = 0;
    ch.dropped_blocks.store(0);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ch.last_filepath = path;
    }
    WriteWavHeader(ch, 0);
    fseek(ch.file, 44, SEEK_SET);
    ESP_LOGI(kTag, "Recording -> %s", path.c_str());
    return true;
}

void AudioRecorder::WritePcm(Channel& ch, const std::vector<int16_t>& pcm) {
    if (ch.file == nullptr) {
        return;
    }
    const uint32_t limit = MaxRecordBytes();
    const uint32_t incoming = static_cast<uint32_t>(pcm.size() * sizeof(int16_t));
    uint32_t to_write = incoming;
    if (ch.bytes_written + to_write > limit) {
        to_write = limit > ch.bytes_written ? limit - ch.bytes_written : 0;
        ESP_LOGW(kTag, "Reached %u s limit, truncating",
                 static_cast<unsigned>(CONFIG_AUDIO_LOCAL_RECORD_MAX_SEC));
    }
    if (to_write > 0) {
        const size_t written = fwrite(pcm.data(), 1, to_write, ch.file);
        ch.bytes_written += static_cast<uint32_t>(written);
        if (written < to_write) {
            // 分区写满：收尾保留已录内容，不要留下损坏的 WAV。
            ESP_LOGE(kTag, "Write failed (%u/%u), disk full? closing file",
                     static_cast<unsigned>(written), static_cast<unsigned>(to_write));
            CloseFile(ch);
            return;
        }
    }
    if (ch.bytes_written >= limit) {
        CloseFile(ch);
    }
}

void AudioRecorder::CloseFile(Channel& ch) {
    if (ch.file == nullptr) {
        return;
    }
    WriteWavHeader(ch, ch.bytes_written);
    fflush(ch.file);
    fclose(ch.file);
    ch.file = nullptr;
    ESP_LOGI(kTag, "Saved %s (%u bytes, %u ms, dropped %u blocks)", ch.last_filepath.c_str(),
             static_cast<unsigned>(ch.bytes_written),
             static_cast<unsigned>(ch.bytes_written / (kByteRate / 1000)),
             static_cast<unsigned>(ch.dropped_blocks.load()));
    ch.bytes_written = 0;
    ch.dropped_blocks.store(0);
}

void AudioRecorder::WriteWavHeader(Channel& ch, uint32_t data_bytes) {
    FILE* f = ch.file;
    fseek(f, 0, SEEK_SET);

    fwrite("RIFF", 1, 4, f);
    WriteLe32(f, 36 + data_bytes);
    fwrite("WAVE", 1, 4, f);

    fwrite("fmt ", 1, 4, f);
    WriteLe32(f, 16);
    WriteLe16(f, 1);  // PCM
    WriteLe16(f, kChannels);
    WriteLe32(f, kSampleRate);
    WriteLe32(f, kByteRate);
    WriteLe16(f, static_cast<uint16_t>(kChannels * (kBitsPerSample / 8)));
    WriteLe16(f, kBitsPerSample);

    fwrite("data", 1, 4, f);
    WriteLe32(f, data_bytes);
}

#endif  // CONFIG_AUDIO_LOCAL_RECORD
