"""造一个"超过 2 GB"的稀疏 WAV，用于验证 64 位文件定位（B3 的判据夹具）。

为什么需要它：Windows 上 `long` 是 32 位，`std::fseek`/`std::ftell` 对 >2 GB 的文件会回绕或返回 -1
而**不报错**。这类缺陷的形状很隐蔽：`WavReader::open()` 与帧数都正常，**只有往深处跳**
（`seek_frame`）时才失败。所以必须有一个 >2 GB 的真实文件来测。

稀疏：用 seek + 写 1 字节把文件"拉长"到目标长度，中间不写数据 —— NTFS 上几乎不占磁盘。

用法：
    python tools/dev/make_big_wav.py [输出路径] [data字节数] [文件总长]
默认：big2g.wav 2_300_000_000 2_500_000_000（16 位 / 2ch / 48k ⇒ 575,000,000 帧）
"""
import os
import struct
import sys


def main() -> int:
    path = sys.argv[1] if len(sys.argv) > 1 else "big2g.wav"
    data_size = int(sys.argv[2]) if len(sys.argv) > 2 else 2_300_000_000
    total = int(sys.argv[3]) if len(sys.argv) > 3 else 2_500_000_000
    if total <= data_size:
        print("文件总长必须大于 data 块长度", file=sys.stderr)
        return 2

    header = b"RIFF" + struct.pack("<I", total - 8) + b"WAVE"
    fmt = b"fmt " + struct.pack("<I", 16) + struct.pack("<HHIIHH", 1, 2, 48000, 48000 * 4, 4, 16)
    data = b"data" + struct.pack("<I", data_size)

    with open(path, "wb") as f:
        f.write(header + fmt + data)
        f.seek(total - 1)
        f.write(b"\0")

    print(f"已写 {path}")
    print(f"  逻辑长度 : {os.path.getsize(path):,} 字节")
    print(f"  data 声明: {data_size:,} 字节 ⇒ {data_size // 4:,} 帧（16 位 / 2ch）")
    print("  期望：探针 open 成功、frame_count 等于上面的帧数、seek_frame(frame_count-10) 成功")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
