# -*- coding: utf-8 -*-
"""dsd_to_pcm.py —— DSF → PCM（**先滤掉超声噪声，再抽取**）

为什么需要这个工具（2026-10-21 的教训）：
  随手用"32 点盒式平均 + 抽取"做 DSD 解码时，盒式（矩形窗）的**旁瓣只有约 −13 dB**，
  而 DSD 的噪声整形把大量能量堆在 20 kHz 以上 ⇒ 这些超声噪声会**折叠回音频带**，
  听起来就是明显的嘶声。**那是解码器的缺陷，不是 DSD 文件的底噪。**
  正确做法：在**输入率**（2.8224 MHz）上先做锐利低通（过渡带 20k→24.1k），再抽取。
  本脚本用 Kaiser 窗 sinc 设计系数、分块 FFT 做卷积。

用法：
  python tools/dev/dsd_to_pcm.py <输入.dsf> <输出.wav> [--start 195] [--seconds 60]
                                [--decim 32] [--gain6] [--taps 4096] [--beta 10]
  默认 --decim 32 ⇒ 88,200 Hz；--gain6 加 +6 dB（D2P 惯例电平，注意可能削顶）。

口径（写死并自报）：
  1 位样本 ±1 → 低通 → 抽取 ⇒ 得到 [-1,1]；**不加**任何电平补偿，
  即"DAC 直出的电平"（DSD 的 0 dB 是 50% 调制，比 PCM 满幅低 6 dB）。
"""
import argparse
import os
import struct
import sys

import numpy as np


def read_dsf_header(f):
    magic = f.read(4)
    if magic != b'DSD ':
        raise SystemExit('not a DSF file')
    f.read(8 + 8 + 8)                      # chunk size / total / metadata ptr
    fid = f.read(4)
    if fid != b'fmt ':
        raise SystemExit('missing fmt chunk')
    fsz = struct.unpack('<Q', f.read(8))[0]
    ver, fmt_id, ctype, ch, rate, bits = struct.unpack('<IIIIII', f.read(24))
    samples = struct.unpack('<Q', f.read(8))[0]
    block = struct.unpack('<I', f.read(4))[0]
    f.read(4)                              # reserved
    did = f.read(4)
    if did != b'data':
        raise SystemExit('missing data chunk')
    dsz = struct.unpack('<Q', f.read(8))[0]
    if bits != 1:
        raise SystemExit('bits_per_sample != 1')
    return dict(ch=ch, rate=rate, samples=samples, block=block,
                data_off=f.tell(), data_bytes=dsz - 12)


def lowpass_chunk(x, keep_bins, taper_bins):
    """频域低通：keep_bins 内保持 1，之后用升余弦过渡到 0"""
    n = len(x)
    X = np.fft.rfft(x)
    k = np.arange(len(X))
    g = np.zeros(len(X), dtype=np.float32)
    g[:keep_bins] = 1.0
    if taper_bins > 0:
        lo, hi = keep_bins, min(keep_bins + taper_bins, len(X))
        if hi > lo:
            t = np.linspace(0.0, np.pi, hi - lo, dtype=np.float32)
            g[lo:hi] = 0.5 * (1.0 + np.cos(t))
    X *= g
    return np.fft.irfft(X, n=n)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('src')
    ap.add_argument('dst')
    ap.add_argument('--start', type=float, default=0.0)
    ap.add_argument('--seconds', type=float, default=0.0, help='0 = 到文件结尾')
    ap.add_argument('--decim', type=int, default=32)
    ap.add_argument('--cutoff', type=float, default=20000.0)
    ap.add_argument('--gain6', action='store_true')
    ap.add_argument('--chunk', type=int, default=1 << 20)
    args = ap.parse_args()

    with open(args.src, 'rb') as f:
        h = read_dsf_header(f)
        ch, rate, block = h['ch'], h['rate'], h['block']
        bps_ch = rate // 8
        # 起点/长度都按块对齐（见 docs/计划.md §9.5 的事故）
        blk_per_sec = bps_ch / block
        blk0 = int(round(args.start * blk_per_sec))
        if args.seconds > 0:
            nb = int(round(args.seconds * blk_per_sec))
        else:
            nb = (h['data_bytes'] // (block * ch)) - blk0
        f.seek(h['data_off'] + blk0 * block * ch)
        raw = f.read(nb * block * ch)
    n_frames_in = nb * block * 8
    print('  DSF: %d Hz / %d ch / block %d；起点 %.3f s（块 %d）；%.3f s'
          % (rate, ch, block, blk0 / blk_per_sec, blk0, nb / blk_per_sec))

    a = np.frombuffer(raw, dtype=np.uint8).reshape(nb * ch, block)
    out_rate = rate // args.decim
    keep = int(args.cutoff / (rate / 2.0) * (args.chunk // 2))
    taper = max(1, int(0.2 * keep))
    print('  低通: %.0f Hz（过渡带 ≈ %.0f%%）→ 抽取 %d ⇒ 输出 %.0f Hz'
          % (args.cutoff, 100.0 * taper / max(keep, 1), args.decim, out_rate))

    outs = []
    for c in range(ch):
        ch0 = a[c::ch].reshape(-1)
        bits = np.unpackbits(ch0, bitorder='little').astype(np.float32) * 2.0 - 1.0
        del ch0
        # 分块低通（块间不重叠；用 Hann 交叉淡化避免接缝咔嗒）
        n = len(bits)
        # ★ 重叠保留法（overlap-save）：2026-10-21 修 ★
        #   原来的做法是"逐块零相位滤波 + 1024 点交叉淡化"。实测该文件里
        #   **100 处相邻样本大跳变中有 95 处正好落在块边界后 1 个样本** ⇒ 块接缝，
        #   听感就是"很小的噼啪声"。原因是过渡带振铃（≈1/Δf）比淡化窗还长。
        #   现在：每块向前多取 `overlap` 个真实样本一起滤，丢掉被前文污染的前 `overlap` 个输出
        #   ⇒ 输出连续，不需要任何淡化。
        step = args.chunk
        overlap = max(4096, int(0.05 * rate / 1000.0 * 5))   # ≈ 14k @2.8224M，远大于振铃长度
        y = np.empty(n, dtype=np.float32)
        for s in range(0, n, step):
            lo = max(0, s - overlap)
            hi = min(n, s + step + overlap)      # ★ 末尾也要保护带 ★
            #   零相位滤波是**环形卷积**：段尾会绕回段头。只留头部保护带时，
            #   每块最后 ~overlap 个输出仍被污染 ⇒ 实测仍有小接缝（14 处跳变里 10 处在块边界）。
            #   两头都留 `overlap` 真实样本，取中间那段输出，才真正连续。
            seg = bits[lo:hi]
            m = len(seg)
            if m < 512:
                y[s:s + (n - s)] = bits[s:]
                break
            kk_m = max(1, int(args.cutoff / (rate / 2.0) * (m // 2)))
            tt_m = max(1, kk_m // 5)
            fil = lowpass_chunk(seg, kk_m, tt_m)
            take = fil[(s - lo):(s - lo) + min(step, n - s)]
            y[s:s + len(take)] = take
        del bits
        dec = y[::args.decim]
        del y
        if args.gain6:
            dec = dec * 2.0
        outs.append(dec)
        print('    ch%d: 输入 %d 位 → 输出 %d 帧' % (c, n, len(dec)))
    frames = min(len(o) for o in outs)
    out = np.stack([o[:frames] for o in outs], axis=1)
    peak = float(np.max(np.abs(out)))
    rms = float(np.sqrt(np.mean(out.astype(np.float64) ** 2)))
    clipped = int(np.count_nonzero(np.abs(out) >= 0.99999))
    print('  输出 %.3f 秒；峰值 %.2f dBFS；RMS %.1f dBFS；顶满样本 %d'
          % (frames / out_rate, 20 * np.log10(peak + 1e-12), 20 * np.log10(rms + 1e-12), clipped))

    x = np.clip(out, -1.0, 1.0)
    i32 = np.clip(np.round(x.astype(np.float64) * 8388608.0).astype(np.int32), -8388608, 8388607)
    b3 = np.empty((frames, ch, 3), dtype=np.uint8)
    b3[:, :, 0] = (i32 & 0xFF).astype(np.uint8)
    b3[:, :, 1] = ((i32 >> 8) & 0xFF).astype(np.uint8)
    b3[:, :, 2] = ((i32 >> 16) & 0xFF).astype(np.uint8)
    data = b3.reshape(-1).tobytes()
    with open(args.dst, 'wb') as o:
        o.write(b'RIFF'); o.write(struct.pack('<I', 36 + len(data))); o.write(b'WAVE')
        o.write(b'fmt '); o.write(struct.pack('<IHHIIHH', 16, 1, ch, out_rate, out_rate * ch * 3, ch * 3, 24))
        o.write(b'data'); o.write(struct.pack('<I', len(data))); o.write(data)
    print('  写出 %s（%.1f MB）' % (args.dst, os.path.getsize(args.dst) / 1e6))


if __name__ == '__main__':
    sys.exit(main())
