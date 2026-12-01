#!/usr/bin/env python3
"""从设备提取本地录音（wrec FAT 分区）并解包成 WAV。

用法:
    # 1. 直接从串口读取分区（需要先关闭 idf.py monitor）
    python3 scripts/audio_record/extract.py --port /dev/cu.usbmodem14101

    # 2. 已经用 esptool 读好的镜像
    python3 scripts/audio_record/extract.py --image wrec.bin

    # 3. 指定分区名 / 分区表 / 输出目录
    python3 scripts/audio_record/extract.py --port /dev/cu.usbmodem14101 \\
        --partition wrec --out ./recordings

分区地址和大小从 build 目录的 partition-table.bin 读取，默认取
build/partition_table/partition-table.bin，可用 --partition-table 覆盖。

依赖: esptool、pyserial、construct（见 requirements.txt）。
"""

import argparse
import os
import struct
import subprocess
import sys
import tempfile

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
if BASE_DIR not in sys.path:
    sys.path.insert(0, BASE_DIR)

# ESP-IDF 分区表项格式：magic(2) type(1) subtype(1) offset(4) size(4) label(16) flags(4)
PARTITION_ENTRY_SIZE = 32
PARTITION_MAGIC = 0x50AA


def parse_partition_table(path, label):
    """在 partition-table.bin 中查找指定标签的分区，返回 (offset, size)。"""
    with open(path, "rb") as f:
        data = f.read()
    for pos in range(0, len(data) - PARTITION_ENTRY_SIZE + 1, PARTITION_ENTRY_SIZE):
        entry = data[pos:pos + PARTITION_ENTRY_SIZE]
        magic, _type, _subtype, offset, size, raw_label = struct.unpack("<HBBII16s", entry[:28])
        if magic != PARTITION_MAGIC:
            continue
        name = raw_label.split(b"\x00", 1)[0].decode("ascii", "replace")
        if name == label:
            if size == 0:
                raise SystemExit(f"分区 {label} 大小为 0")
            return offset, size
    raise SystemExit(f"未在 {path} 中找到分区 {label}")


def normalize_port(port):
    """macOS 上 esptool 需要完整设备路径，裸名字（tty.xxx）补成 /dev/tty.xxx。"""
    if port.startswith("/"):
        return port
    if port.startswith("tty.") or port.startswith("cu."):
        return "/dev/" + port
    return port


def read_partition_image(port, baud, chip, offset, size, out_path):
    cmd = [
        sys.executable, "-m", "esptool",
        "--chip", chip,
        "-p", port,
        "-b", str(baud),
        "read-flash",
        hex(offset), hex(size), out_path,
    ]
    print(f"[1/2] 读取 Flash: {cmd[-4]} @ {hex(offset)} 长度 {size} 字节 -> {out_path}")
    print(f"      如果出现 'Invalid head of packet' 等串口噪声，降低波特率重试，例如 --baud 460800")
    try:
        subprocess.run(cmd, check=True)
    except subprocess.CalledProcessError as exc:
        # esptool 5.x 仍接受旧名，万一环境里是旧版本则回退。
        if "read-flash" in cmd:
            legacy = list(cmd)
            legacy[legacy.index("read-flash")] = "read_flash"
            print("      read-flash 不可用，回退到 read_flash 重试")
            subprocess.run(legacy, check=True)
        else:
            raise


def erase_partition_region(port, baud, chip, offset, size):
    """清空录音分区：导出成功后擦除整个分区区域。

    只擦不写，分区里的 FAT + 录音文件一并消失。设备下次录音时
    format_if_mount_failed = true 会自动重新格式化，所以不需要在这里
    预生成镜像（而且手写 FAT 镜像容易和 ESP-IDF 的格式化参数不一致）。
    """
    cmd = [
        sys.executable, "-m", "esptool",
        "--chip", chip,
        "-p", port,
        "-b", str(baud),
        "erase-region",
        hex(offset), hex(size),
    ]
    print(f"[3/3] 擦除分区 {hex(offset)}..{hex(offset + size)}（清除设备端录音）")
    try:
        subprocess.run(cmd, check=True)
    except subprocess.CalledProcessError:
        legacy = list(cmd)
        legacy[legacy.index("erase-region")] = "erase_region"
        print("      erase-region 不可用，回退到 erase_region 重试")
        subprocess.run(legacy, check=True)


def extract(image, out_dir):
    import fatfsparse  # 延迟导入，缺少 construct 时给出明确提示

    print(f"[2/3] 解包 FAT+WL 镜像 -> {out_dir}")
    root = fatfsparse.parse_fatfs(image, out_dir, wl_layer="enabled")
    wavs = []
    for dirpath, _dirnames, filenames in os.walk(root):
        for name in filenames:
            if name.lower().endswith(".wav"):
                wavs.append(os.path.join(dirpath, name))
    wavs.sort()
    if not wavs:
        print("未找到 WAV 文件（分区可能为空）。")
        return 1, []
    print(f"提取到 {len(wavs)} 个文件：")
    for wav in wavs:
        print(f"  {os.path.getsize(wav):>8} B  {wav}")
    return 0, wavs


def main():
    parser = argparse.ArgumentParser(description="提取设备本地录音")
    parser.add_argument("--port", help="串口设备，例如 /dev/tty.usbserial-14120")
    parser.add_argument("--image", help="已读取的 wrec 分区镜像，跳过串口读取")
    parser.add_argument("--out", default="recordings", help="WAV 输出目录")
    parser.add_argument("--partition", default="wrec", help="分区标签，默认 wrec")
    parser.add_argument("--partition-table",
                        default=os.path.join("build", "partition_table", "partition-table.bin"),
                        help="分区表二进制，默认 build/partition_table/partition-table.bin")
    parser.add_argument("--chip", default="auto", help="芯片型号，默认 auto")
    parser.add_argument("--baud", type=int, default=460800,
                        help="读取波特率，默认 460800；串口噪声大时用 115200")
    parser.add_argument("--keep", action="store_true",
                        help="导出后保留设备端录音（默认导出成功即擦除分区）")
    args = parser.parse_args()

    os.makedirs(args.out, exist_ok=True)
    image = args.image
    offset = size = 0

    if image is None:
        if not args.port:
            parser.error("需要 --port 或 --image 之一")
        if not os.path.exists(args.partition_table):
            parser.error(f"分区表不存在: {args.partition_table}，先编译或改用 --partition-table")
        offset, size = parse_partition_table(args.partition_table, args.partition)
        print(f"分区 {args.partition}: offset=0x{offset:X} size=0x{size:X} ({size} 字节)")
        print("注意：读取 Flash 会让设备复位，未保存的当前录音段会丢失。")
        tmp = tempfile.NamedTemporaryFile(suffix=".bin", delete=False)
        tmp.close()
        image = tmp.name
        read_partition_image(normalize_port(args.port), args.baud, args.chip, offset, size, image)

    try:
        rc, wavs = extract(image, args.out)
    finally:
        if args.image is None and image:
            os.unlink(image)

    # 只有「确实导出了文件」才清空设备端分区，避免解析失败时误删唯一的数据。
    if rc == 0 and wavs and not args.keep:
        if args.image is not None:
            print("提示：使用 --image 时无法擦除设备，如需清理请改用 --port 重新导出。")
        else:
            erase_partition_region(normalize_port(args.port), args.baud, args.chip, offset, size)
            print("设备端录音已清除。")
    elif args.keep:
        print("已保留设备端录音（--keep）。")

    return rc


if __name__ == "__main__":
    sys.exit(main())
