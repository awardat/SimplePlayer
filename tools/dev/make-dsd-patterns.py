#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成"已知模式"的 DSD64 素材（.dsf），给 M4 的模拟域替身判据用。

出处：docs/计划.md §8.4-补 ③（Q-2 的"已知模式替身"）。

为什么需要它：
  DSD 没有位精确等价物 ⇒ 模拟域只能靠"**可预测的波形**"判定。这里生成三个小模式，
  每个都有**唯一可预测的模拟结果**（见下表）。如果驱动/DAC 把 DSD 当 PCM 播（最常见的失败 ✗），
  结果会是宽带噪声 ⇒ 判据必然失败 ✓。

三个模式（DSD64 = 2,822,400 bit/s，因此 64 个 1 位样本 = 1 个 44.1 kHz 周期）：
  1) silence   ：时间序列 0110 1001 循环（即 DSD 规范里的 0x69 静音图样）
                 ⇒ 模拟输出应是**一条直流**（无音调）
  2) square    ：每 64 个样本里前 32 个 =1、后 32 个 =0
                 ⇒ 模拟输出应是 **44.1 kHz 方波**
  3) pulse     ：每 64 个样本里只有第 1 个 =1
                 ⇒ 模拟输出应是 **44.1 kHz 脉冲列**（含直流分量）

格式与位序（这一条的坑，计划 §8.3 D-1）：
  · DSF 是 **按块交错**：每通道 4096 字节一块，`ch0 块 → ch1 块 → …`（不是逐样本交错）
  · DSF 的 1 位样本是 **LSB first**：一个字节的 **bit0 是时间上最早的样本**
  ⇒ 本脚本按**时间顺序**构造比特，再按 LSB-first 打包 ⇒ 生成后**立刻反解一遍自验** ✓

用法：
  python tools/dev/make-dsd-patterns.py [--seconds 10] [--out res/waves/dsd]

输出：每个模式一个 .dsf（2 声道、DSD64），文件名 dsd64_<pattern>.dsf。
`res/` 已被 .gitignore 覆盖 ⇒ 不会入库 ✓。
"""

from __future__ import annotations

import argparse
import os
import struct
import sys

DSD_RATE = 2_822_400        # DSD64（44.1k 族）
BLOCK = 4096                # 每通道块大小（DSF 规范）
CHANNELS = 2
PERIOD = 64                 # 64 个 1 位样本 = 1 个 44.1 kHz 周期


def pattern_bits(name: str, n_samples: int) -> list[int]:
    """按**时间顺序**产生 n_samples 个 1 位样本（0/1）。"""
    if name == "silence":
        seq = [0, 1, 1, 0, 1, 0, 0, 1]          # 0x69 的 MSB-first 读法 = 时间顺序
        return [seq[i % 8] for i in range(n_samples)]
    if name == "square":
        return [1 if (i % PERIOD) < (PERIOD // 2) else 0 for i in range(n_samples)]
    if name == "pulse":
        return [1 if (i % PERIOD) == 0 else 0 for i in range(n_samples)]
    raise ValueError(name)


def pack_lsb_first(bits: list[int]) -> bytes:
    """把时间顺序的比特按 **LSB first** 打包（DSF 的约定：字节的 bit0 是最早的样本）。"""
    out = bytearray((len(bits) + 7) // 8)
    for i, b in enumerate(bits):
        if b:
            out[i // 8] |= 1 << (i % 8)       # bit0 = 最早的样本 ✓
    return bytes(out)


def build_dsf(ch_data: list[bytes], samples_per_channel: int) -> bytes:
    """按 DSF 规范打包：DSD 块(28) + fmt 块(52) + data 块，数据**按块交错**。"""
    ch = len(ch_data)
    assert all(len(d) == samples_per_channel // 8 for d in ch_data)
    payload = bytearray()
    n_blocks = samples_per_channel // (BLOCK * 8)
    for b in range(n_blocks):
        for c in range(ch):
            payload += ch_data[c][b * BLOCK:(b + 1) * BLOCK]
    head = bytearray()
    head += b"DSD "
    head += struct.pack("<Q", 28)
    head += struct.pack("<Q", 28 + 52 + 12 + len(payload))
    head += struct.pack("<Q", 0)                      # 无元数据
    head += b"fmt "
    head += struct.pack("<Q", 52)
    head += struct.pack("<I", 1)                      # 版本
    head += struct.pack("<I", 0)                      # 格式 ID
    head += struct.pack("<I", ch)                     # 通道类型（2 = stereo）
    head += struct.pack("<I", ch)
    head += struct.pack("<I", DSD_RATE)
    head += struct.pack("<I", 1)                      # 每样本 1 位
    head += struct.pack("<Q", samples_per_channel)
    head += struct.pack("<I", BLOCK)
    head += struct.pack("<I", 0)                      # 保留
    head += b"data"
    head += struct.pack("<Q", 12 + len(payload))
    return bytes(head) + bytes(payload)


def verify(path: str, expect_first: list[int], samples_per_channel: int) -> bool:
    """反解自验：几何 + **时间顺序的前 16 个样本**（专抓 LSB-first 写反 ✗）。"""
    d = open(path, "rb").read()
    assert d[:4] == b"DSD ", "magic"
    # fmt 块从偏移 28 开始；块内字段偏移（**含 12 字节块头**）：
    #   +12 版本 +16 格式ID +20 通道类型 +24 通道数 +28 采样率 +32 每样本位数
    #   +36 每通道样本数(u64) +44 块大小 +48 保留
    FMT = 28
    rate = struct.unpack_from("<I", d, FMT + 28)[0]
    ch = struct.unpack_from("<I", d, FMT + 24)[0]
    bits = struct.unpack_from("<I", d, FMT + 32)[0]
    samples = struct.unpack_from("<Q", d, FMT + 36)[0]
    block = struct.unpack_from("<I", d, FMT + 44)[0]
    payload_off = 28 + 52 + 12
    ok = (rate == DSD_RATE and ch == CHANNELS and bits == 1 and samples == samples_per_channel
          and block == BLOCK)
    # 取 ch0 第一块的字节，按 LSB-first 展开成时间顺序
    raw = d[payload_off:payload_off + 16]
    got = [(raw[i // 8] >> (i % 8)) & 1 for i in range(16)]
    ok = ok and (got == expect_first[:16])
    print(f"   几何: rate={rate} ch={ch} bits={bits} samples={samples} block={block} "
          f"{'✓' if ok else '✗'}")
    print(f"   前 16 个样本(时间序): {''.join(map(str, got))}  期望 {''.join(map(str, expect_first[:16]))}")
    return ok


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--seconds", type=float, default=10.0)
    ap.add_argument("--out", default=os.path.join("res", "waves", "dsd"))
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)
    # 取整到整块（DSF 按块存；不足一块也没问题，但整块最干净）
    samples = int(args.seconds * DSD_RATE)
    samples -= samples % (BLOCK * 8)
    print(f"  DSD64 素材：{samples:,} 样本/通道（{samples / DSD_RATE:.2f} 秒），"
          f"{samples // 8:,} 字节/通道")
    all_ok = True
    for name in ("silence", "square", "pulse"):
        bits = pattern_bits(name, samples)
        data = pack_lsb_first(bits)
        path = os.path.join(args.out, f"dsd64_{name}.dsf")
        with open(path, "wb") as f:
            f.write(build_dsf([data, data], samples))
        print(f"  {name:8s} → {path}  ({os.path.getsize(path):,} 字节)")
        all_ok = verify(path, bits, samples) and all_ok
    print("  自验：" + ("全部通过 ✓" if all_ok else "★ 有失败 ✗"))
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
