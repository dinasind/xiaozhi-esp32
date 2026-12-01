# 本地录音（上行 + 下行）

同时录制两个方向，各自独立落成 WAV：

| 方向 | 起点 | 终点 | 文件名前缀 |
|---|---|---|---|
| 上行（用户说话） | 本地 VAD 判出说话开始 | VAD 判出说话结束 | `up_` |
| 下行（服务端回复） | 首帧回复音频即将写入 I2S（即 `FIRST_AUDIO_RX` 之后真正出声） | 录满 3 秒，或播放被换向/打断 | `down_` |

上行数据取自 AFE 处理后的上行 PCM（16 kHz / 16 bit / 单声道），与真正发给服务端的
数据同源；下行取自 Opus 解码并重采样后的播放 PCM，与真正写进 I2S 的数据同源。

文件名里的时间是**与服务端同步后的时间**（`ClockSync` 锚点换算出的 epoch 毫秒，
UTC，带毫秒）。时钟尚未同步时依次退回系统时间、开机单调时钟。

## 打开方式

需要同时满足三件事：Kconfig 打开、分区表里有录音分区、应用侧注入 recorder。

参考变体：`esp32-s31-korvo-1-rec`（见
`main/boards/espressif/esp32-s31-korvo-1/config.json`），已经配好下面全部选项：

```sh
python3 scripts/build.py esp32-s31-korvo-1 --name esp32-s31-korvo-1-rec
```

对应的 sdkconfig 项：

| 配置项 | 默认 | 说明 |
|---|---|---|
| `CONFIG_AUDIO_LOCAL_RECORD` | n | 总开关，依赖 `USE_AUDIO_PROCESSOR` |
| `CONFIG_AUDIO_LOCAL_RECORD_PARTITION` | `wrec` | 录音用的 FAT 分区标签 |
| `CONFIG_AUDIO_LOCAL_RECORD_MAX_SEC` | 30 | 单段最长秒数，超出截断保存 |

分区表：`partitions/v2/16m_wrec.csv`

```text
ota_0    app  ota_0   0x20000    0x3f0000
ota_1    app  ota_1   -          0x3f0000
assets   data spiffs   0x800000   5M
wrec     data fat      0xD00000   3M
```

3MB 分区在 FAT + wear-levelling 之后可用空间约 **2.9MB**，对应：

| 内容 | 大小 |
|---|---|
| 上行 10 秒 | 320KB |
| 上行 30 秒（上限） | 960KB |
| 下行 3 秒 | 96KB |

一轮 6 秒上行 + 3 秒下行约 300KB，能留 8~9 轮记录。

> **换分区表必须整片烧写**。OTA 只更新 app 分区，不会重写分区表；已部署设备要
> 先用 `idf.py erase-flash` 或 `esptool erase_flash` 再烧整个 merge bin。

## 运行时行为

- 文件名 `/rec/up_YYYYmmdd-HHMMSS-mmm.wav` / `/rec/down_YYYYmmdd-HHMMSS-mmm.wav`，
  时间是服务端同步时间（UTC，毫秒精度，因此同一秒内也不会撞名覆盖）；
  完全无法获得时间时退化为 `/rec/up_t<毫秒>.wav`（仍按时间递增排序）。
- 上行：VAD 起音开文件，落音收尾。
- 下行：首帧出声开始，**最多录 3 秒**（`kDownlinkRecordSamples`），到点自动收尾；
  播放被换向/打断时立即收尾。3 秒上限是硬编码的，不跟随 `MAX_SEC`。
- 上行单段达到 `MAX_SEC`（默认 30 秒）自动截断并保存，剩余语音丢弃。
- 每次开始新段落前按**剩余空间**清理，按**文件名里的时间戳**从旧到新删
  （不是整名字典序；`down_` 的 `d` 排在任何 `up_` 之前，按字典序会永远先删下行）。
  需要的空间取「该方向一段完整录音」，并在小分区上退化为分区容量的一半，
  避免阈值不可达导致每段都删光。正在写入的文件不会被删。
- 若录音中途分区写满，立即收尾并保留已录部分（回填 WAV 头），不会留下损坏文件。
- FAT 读写全部在独立低优先级任务 `audio_rec` 里完成，音频任务只做一次内存拷贝入队；
  待写数据（上下行合计）超过约 3 秒 PCM 时丢弃最旧的音频块，不让 Flash 写入阻塞音频路径。
- 语音处理被关闭、通道关闭或状态切到非 listening 时主动收尾，避免半截 WAV。
- 录制失败只打日志，不影响对话链路。

串口可见：

```text
I (1234) AudioRecorder: Mounted wrec at /rec
I (1234) AudioRecorder: Recording -> /rec/up_20261129-021500-123.wav
I (4567) AudioRecorder: Recording -> /rec/down_20261129-021503-456.wav
I (5678) Downlink recording started, limit 3 s
I (9876) AudioRecorder: Saved /rec/up_20261129-021500-123.wav (192044 bytes, 6000 ms, dropped 0 blocks)
I (9876) AudioRecorder: Saved /rec/down_20261129-021503-456.wav (96044 bytes, 3001 ms, dropped 0 blocks)
```

## 导出到主机

先退出 `idf.py monitor` 释放串口，然后：

```sh
python3 scripts/audio_record/extract.py --port /dev/tty.usbserial-14120

# 串口噪声大（出现 Invalid head of packet）时降到 115200
python3 scripts/audio_record/extract.py --port /dev/tty.usbserial-14120 --baud 115200

# 导出后想保留设备端录音
python3 scripts/audio_record/extract.py --port /dev/tty.usbserial-14120 --keep

# 或者用已经读出来的镜像，不碰串口（这种方式不会清理设备）
python3 scripts/audio_record/extract.py --image wrec.bin --out recordings
```

### 导出后自动清空分区

默认行为：**成功导出 WAV 后擦除整个 `wrec` 分区**，设备端不留旧录音。

顺序是「先读 → 解包 → 确认拿到 WAV → 才擦」，所以解析失败或分区为空时不会误删。
擦除用 `esptool erase-region <offset> <size>`，只清录音分区，不碰 app 和 assets。

擦除后分区是全 0xFF，没有 FAT 元数据。设备下次录音时
`format_if_mount_failed = true` 会自动重新格式化，所以**跳过一次录音的第一句会晚
几百毫秒**发起写盘；从第二句起恢复正常。

| 命令 | 设备端录音 |
|---|---|
| `--port ...`（默认） | 导出成功后**擦除** |
| `--port ... --keep` | 保留 |
| `--image ...` | 无法擦除，提示改用 `--port` |

> 擦除会让设备复位一次（esptool 连接时本来就会复位）。
> 若当前正在录音，那一段会丢失，因此导出前请等 `Saved ...` 日志出现。

几点注意：

- macOS 上端口要写 `/dev/tty.usbserial-xxx`（裸 `tty.xxx` 会补成 `/dev/`，但仍建议写全）。
- **读 Flash 会让设备复位**：已保存的 WAV 不受影响，只有正在录的那一段会丢，
  所以导出前先等当前这句说完。
- 波特率默认 460800；`--baud 115200` 最稳但慢（3MB 约 45 秒）。

分区地址和大小从 `build/partition_table/partition-table.bin` 自动读取，不需要手写
offset。依赖：

```sh
pip install -r scripts/audio_record/requirements.txt
```

WAV 文件落在输出目录下以分区卷标命名的子目录里，可直接 `afplay` 播放。

## 实现位置

- `main/audio/audio_recorder.{h,cc}`：双通道 WAV 写入、挂载、旧文件清理
- `main/audio/audio_service.cc`：
  - 上行：VAD 起止触发，`OnOutput` 的上行 PCM 喂 `Feed(kUplink, ...)`
  - 下行：`StartDownlinkRecording()` 在首帧出声时开录，`FeedDownlinkRecording()`
    累计到 3 秒后停录，`ResetDecoder()` 换向时收尾
  - `BuildRecordFileName()`：`ClockSync::ToServerMs()` 换算服务端时间
- `main/application.cc`：把 `AudioRecorder` 注入 `AudioService`
