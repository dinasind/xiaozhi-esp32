#!/usr/bin/env python3
"""
从录音中找出「人声终点」和「回答起点」，用于标定端到端语音延迟。

用法:
    python3 voice_latency.py <audio_file> [--json] [--plot]

依赖: ffmpeg（解码任意格式到 16k 单声道 PCM），纯标准库。

原理:
  1. 按 10ms 帧计算 RMS（dBFS）
  2. 双阈值迟滞检测语音段
  3. 段间找最大静音间隙 -> 分隔「用户说话」与「设备回答」
  4. 人声终点 = 间隙前最后一段的终点
     回答起点 = 间隙后第一段的起点

注意:
  手机录音里设备的「说话」和「回答」都在同一轨，靠静音间隙区分。
  如果录音里用户只说了很短一句又很快得到回答，间隙可能不明显，
  此时需要人工指定 --split 时间点。
"""

import json
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile

SAMPLE_RATE = 16000
FRAME_MS = 10
FRAME_SAMPLES = SAMPLE_RATE * FRAME_MS // 1000

# 语音检测阈值（dBFS）。手机录音底噪通常在 -55 ~ -65dB。
SPEECH_HIGH_DB = -35.0   # 超过它才算“确定有声”
SPEECH_LOW_DB = -48.0    # 低于它才可能算静音
MIN_SPEECH_MS = 100      # 一段语音最短时长，滤掉呼吸/咔哒
HANGOVER_MS = 200        # 静音持续多久才判定这段语音结束

# 输出用的「人声终点」允许回溯的最大静音（避免把尾部弱音算进说话）
TAIL_TRIM_MS = 150


def decode_to_pcm(path):
    """用 ffmpeg 解码为 16kHz 单声道 s16le。"""
    if shutil.which("ffmpeg") is None:
        sys.exit("需要 ffmpeg：brew install ffmpeg")
    fd, raw_path = tempfile.mkstemp(suffix=".raw")
    os.close(fd)
    try:
        subprocess.run(
            ["ffmpeg", "-v", "error", "-y", "-i", path,
             "-ac", "1", "-ar", str(SAMPLE_RATE),
             "-f", "s16le", "-acodec", "pcm_s16le", raw_path],
            check=True,
        )
        with open(raw_path, "rb") as f:
            return f.read()
    finally:
        os.unlink(raw_path)


def frame_db(pcm):
    """切 10ms 帧，返回每帧 RMS（dBFS）。"""
    count = len(pcm) // 2 // FRAME_SAMPLES
    out = []
    unpack = struct.unpack
    for i in range(count):
        off = i * FRAME_SAMPLES * 2
        samples = unpack(f"<{FRAME_SAMPLES}h", pcm[off:off + FRAME_SAMPLES * 2])
        energy = sum(s * s for s in samples)
        rms = math.sqrt(energy / FRAME_SAMPLES)
        out.append(-120.0 if rms < 1e-9 else 20.0 * math.log10(rms / 32768.0))
    return out


def detect_segments(db):
    """双阈值迟滞检测，返回 [(start_frame, end_frame), ...]，end 为开区间。"""
    segments = []
    in_speech = False
    start = 0
    silent = 0
    for i, level in enumerate(db):
        if not in_speech:
            if level > SPEECH_HIGH_DB:
                in_speech = True
                start = i
                silent = 0
        else:
            if level < SPEECH_LOW_DB:
                silent += 1
                if silent * FRAME_MS >= HANGOVER_MS:
                    end = i - silent + 1
                    if (end - start) * FRAME_MS >= MIN_SPEECH_MS:
                        segments.append((start, end))
                    in_speech = False
                    silent = 0
            else:
                silent = 0
    if in_speech:
        end = len(db) - silent
        if (end - start) * FRAME_MS >= MIN_SPEECH_MS:
            segments.append((start, end))
    return segments


def trim_tail(db, start, end):
    """把段尾低于 HIGH 阈值的弱音裁掉，得到真正的语音终点。"""
    while end > start and db[end - 1] <= SPEECH_HIGH_DB:
        end -= 1
    return end


def ms(frames):
    return frames * FRAME_MS


def analyze(path, split_ms=None):
    pcm = decode_to_pcm(path)
    db = frame_db(pcm)
    segments = detect_segments(db)

    result = {
        "file": path,
        "duration_ms": ms(len(db)),
        "thresholds": {
            "high_dbfs": SPEECH_HIGH_DB,
            "low_dbfs": SPEECH_LOW_DB,
            "hangover_ms": HANGOVER_MS,
        },
        "segments": [
            {"start_ms": ms(s), "end_ms": ms(e), "duration_ms": ms(e - s),
             "peak_dbfs": round(max(db[s:e]), 1)}
            for s, e in segments
        ],
    }

    if not segments:
        result["error"] = "未检测到语音段"
        return result

    if split_ms is not None:
        before = [s for s in segments if ms(s[1]) <= split_ms]
        after = [s for s in segments if ms(s[0]) >= split_ms]
        if not before or not after:
            result["error"] = f"--split {split_ms}ms 附近找不到分隔的两段"
            return result
        user_seg, answer_seg = before[-1], after[0]
        result["split_source"] = "manual"
    else:
        # 自动：用户说话通常是录音里能量最高的一段（离手机最近）。
        # 回答起点取其后第一个独立语音段。
        user_idx = max(range(len(segments)),
                       key=lambda i: max(db[segments[i][0]:segments[i][1]]))
        if user_idx + 1 >= len(segments):
            result["error"] = "最响的语音段之后没有回答段，请用 --split 指定分界点"
            return result
        user_seg = segments[user_idx]
        answer_seg = segments[user_idx + 1]
        result["split_source"] = "auto(loudest)"
        result["user_segment_index"] = user_idx

    user_end_frame = trim_tail(db, *user_seg)
    answer_start_frame = answer_seg[0]

    result.update({
        "user_speech_end_ms": ms(user_end_frame),
        "user_speech_end_raw_ms": ms(user_seg[1]),
        "answer_start_ms": ms(answer_start_frame),
        "physical_e2e_ms": ms(answer_start_frame) - ms(user_end_frame),
    })
    return result


def plot(db, result):
    """打印 200ms 分辨率的波形概览。"""
    step = 20  # 200ms
    print("\n波形概览 (每格 200ms, '|' 标记关键点):")
    marks = {}
    if "user_speech_end_ms" in result:
        marks[result["user_speech_end_ms"] // 10] = "U"
    if "answer_start_ms" in result:
        marks[result["answer_start_ms"] // 10] = "A"
    for i in range(0, len(db), step):
        level = max(db[i:i + step])
        bar = "#" * max(0, int((level + 70) / 2))
        tag = ""
        for m in range(i, min(i + step, len(db))):
            if m in marks:
                tag = f" <{marks[m]}"
        print(f"{i*0.01:>6.2f}s {level:>7.1f} {bar}{tag}")


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if not args:
        sys.exit(__doc__)
    path = args[0]
    split_ms = None
    if "--split" in sys.argv:
        split_ms = int(sys.argv[sys.argv.index("--split") + 1])

    result = analyze(path, split_ms)

    if "--json" in sys.argv:
        print(json.dumps(result, ensure_ascii=False, indent=2))
        return

    if "error" in result:
        print(f"错误: {result['error']}")
        print("提示: 用 --plot 查看波形，再用 --split <ms> 手动指定分界点")
        return

    print(f"文件: {result['file']}")
    print(f"总时长: {result['duration_ms']} ms")
    print(f"阈值: 高 {SPEECH_HIGH_DB}dB / 低 {SPEECH_LOW_DB}dB / 迟滞 {HANGOVER_MS}ms")
    print(f"检测到 {len(result['segments'])} 段:")
    for i, s in enumerate(result["segments"]):
        flag = ""
        if s["end_ms"] == result.get("user_speech_end_ms"):
            flag = "  ← 用户说话终点"
        elif s["start_ms"] == result.get("answer_start_ms"):
            flag = "  ← 回答起点"
        print(f"  [{i}] {s['start_ms']:>6} → {s['end_ms']:>6} ms "
              f"({s['duration_ms']:>5} ms){flag}")
    print()
    print(f"人声终点:    {result['user_speech_end_ms']:>6} ms"
          f"  (原始 {result['user_speech_end_raw_ms']} ms，已裁尾部弱音)")
    print(f"回答起点:    {result['answer_start_ms']:>6} ms")
    print(f"→ 物理端到端: {result['physical_e2e_ms']:>6} ms  "
          f"({result['physical_e2e_ms']/1000:.3f} s)")

    if "--plot" in sys.argv:
        pcm_segments = detect_segments(frame_db(decode_to_pcm(path)))
        plot(frame_db(decode_to_pcm(path)), result)


if __name__ == "__main__":
    main()
