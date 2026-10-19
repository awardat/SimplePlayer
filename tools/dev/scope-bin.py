#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""scope-bin.py -- 读示波器导出的 .bin（替代厂商的 FileConverter.exe）

## 为什么自己写
厂商工具 `FileConverter.exe` 是 GUI 程序（命令行直接跑会报错），且属**黑盒预编译产物**
（AGENTS §1 原则：不用）。我们只需要**格式**，所以按实测把格式读出来、自己实现转换与测量。

## 格式（实测反推，2026-10-19；样本 = res/waves_test/*.bin，共 16 个文件）

    [0]      u8  版本号 = 4（⇒ V4.0；厂商说明：首字节是版本号，支持 V1.0..V6.0）
    [4]      u32 头长度 = 4096（实测所有文件都是 4096）
    [8]      u32 通道数 = 1
    [24]     f64 0.5           \
    [32]     u32 8             |  一段 ~40 字节的记录，后面按 ~40 字节重复出现
    [40..]   u32 1,1,...       |  （每通道一组：垂直偏移/刻度/开关等，未逐字段确认）
    [64]     f64 2.0           /
    [104]    f64 0.5     [144] f64 0.01    [224] f64 -3.2    [304] f64 -0.0216667
    [412]    f64 时基相关（t_edge 1e-05、t_low 2e-4；与点数成反比）
    [492]    u32 **点数**（实测与 int16 点数逐文件精确相等）
    [616]    u32 16   [620] u32 10   [624..636] u32 7680 ×4
    [3528]   f64 30000

    载荷（从偏移 [4] 起） = 点数 × **无符号 16 位小端、单通道、偏移二进制**（中心 32768 = 0 V）
    实测：低 4 位恒为 0（12 位 ADC 左对齐在 16 位里）；按有符号读会误判成方波（见 read_bin 注释）
    采样率**不在**头里可靠地给出：由"已知音调频率 + 实测周期"自标定（jitter/fit 模式）

⚠ 未确认的部分：头里各字段的**物理含义**（垂直刻度/时基/触发点）尚未逐字段证实。
本脚本**不依赖**它们：采样率由"已知音调频率 + 实测周期"**自标定**（见 jitter 模式）。

## 用法

    python tools/dev/scope-bin.py info  <file.bin>...
    python tools/dev/scope-bin.py csv   <file.bin> <out.csv> [--col time|index]
    python tools/dev/scope-bin.py jitter <file.bin>... [--f0 <hz>] [--thr 0.3]

jitter 模式输出：自标定采样率、实测周期、**逐周期抖动**（std / 峰峰）、TIE、平台噪声。
"""
import argparse
import csv
import os
import struct
import sys

import numpy as np

HEADER_SIZE_OFFSET = 4
POINT_COUNT_OFFSET = 492
VERSION_OFFSET = 0


def read_bin(path):
    """返回 (样本 int64 数组, 元信息 dict)。格式见模块开头。"""
    with open(path, "rb") as f:
        raw = f.read()
    version = raw[VERSION_OFFSET]
    header = struct.unpack_from("<I", raw, HEADER_SIZE_OFFSET)[0]
    points = struct.unpack_from("<I", raw, POINT_COUNT_OFFSET)[0]
    if header <= 0 or header > len(raw):
        raise ValueError(f"头长度字段不合理：{header}")
    payload = raw[header:]
    # ★ 样本是**无符号 16 位偏移二进制**（中心 32768 = 0 V）★
    # 实测依据（2026-10-19）：按有符号 int16 读会在值跨越 0x8000 处"翻符号"，
    # 把干净正弦读成假的方波（我据此误判过一次）。判定方法：截图里 500 mV/div、
    # 2.08 Vpp ⇒ 约 ±17,000 码；偏移二进制读数 std≈12,365（±16,300）与之相符，
    # 而有符号读数 std≈21,825（±32,7xx，等于满屏 4 Vpp）与截图不符。
    x = (np.frombuffer(payload, dtype="<u2").astype(np.int64) - 32768)
    if points and len(x) != points:
        raise ValueError(f"点数不符：头里 {points}，实际 int16 个数 {len(x)}")
    meta = {
        "version": version,
        "header": header,
        "points": len(x),
        "channels": struct.unpack_from("<I", raw, 8)[0],
        "bits_field": struct.unpack_from("<I", raw, 32)[0],
        "timebase_field": struct.unpack_from("<d", raw, 412)[0],
        "sample_rate_field": struct.unpack_from("<d", raw, 496)[0],
        "fs": struct.unpack_from("<d", raw, 496)[0],   # ★ 头里的采样率（权威值，实测 2e9 / 1e8）
        "file_bytes": len(raw),
    }
    return x, meta


def schmitt_edges(x, thr_ratio=0.3, rising=True):
    """施密特（滞回）边沿检测 —— 削顶方波经 DAC 后**边沿有振铃**，会多次穿零；
    示波器的硬件触发也是滞回的，所以这里用同样的办法。
    返回过阈值时刻（样本为单位，含线性插值）。"""
    lo, hi = np.percentile(x, 1), np.percentile(x, 99)
    mid = 0.5 * (lo + hi)
    amp = 0.5 * (hi - lo)
    if amp <= 0:
        return np.array([])
    t = mid + (thr_ratio * amp if rising else -thr_ratio * amp)
    armed = x[0] < t if rising else x[0] > t
    out = []
    for i in range(len(x) - 1):
        a, b = x[i], x[i + 1]
        if armed:
            if (rising and b >= t) or ((not rising) and b <= t):
                if b != a:
                    out.append(i + (t - a) / (b - a))
                armed = False
        else:
            # 回到"准备"状态需要穿过中值（滞回）
            if (rising and b < mid) or ((not rising) and b > mid):
                armed = True
    return np.array(out)


def jitter_report(path, f0=None, thr=0.3, fs=None):
    x, meta = read_bin(path)
    if fs is None:
        fs = meta.get("fs") or None          # ★ 优先用头里的采样率（不再靠自标定猜）
    edges = schmitt_edges(x, thr, rising=True)
    r = {"file": os.path.basename(path), "points": meta["points"],
         "min": int(x.min()), "max": int(x.max()), "mean": float(x.mean()), "std": float(x.std())}
    if len(edges) < 3:
        r["error"] = "上升沿太少，无法测量"
        return r
    per = np.diff(edges)
    r["period_samples"] = float(per.mean())
    if fs is None and f0:
        fs = per.mean() * f0                       # 自标定：采样率 = 周期(样本) × 已知音调频率
    if fs is not None and f0:
        r["fs_calibrated"] = fs
        r["fs_calibrated"] = fs
        r["f0_used"] = f0
        r["period_us"] = 1e6 / f0
        r["jitter_std_ns"] = float(per.std() / fs * 1e9)
        r["jitter_pp_ns"] = float((per.max() - per.min()) / fs * 1e9)
        # TIE：每个边沿相对理想栅格的偏差（累计抖动的直接度量）
        ideal = edges[0] + np.arange(len(edges)) * per.mean()
        tie = (edges - ideal) / fs
        r["tie_std_ns"] = float(tie.std() * 1e9)
        r["tie_pp_ns"] = float((tie.max() - tie.min()) * 1e9)
    # 平台噪声：取每周期中部 30% 的样本，看幅度的逐周期变化
    if len(edges) >= 4:
        seg = int(per.mean() * 0.25)
        tops = []
        for e in edges[:-1]:
            i0 = int(e) + seg
            i1 = i0 + seg
            if i1 < len(x):
                tops.append(x[i0:i1].mean())
        if len(tops) > 3:
            r["plateau_std_lsb"] = float(np.std(tops))
            r["plateau_pp_lsb"] = float(np.max(tops) - np.min(tops))
    if "tie_std_ns" in r and len(edges) >= 16:
        ideal = edges[0] + np.arange(len(edges)) * per.mean()
        tie = (edges - ideal) / fs
        sp = np.abs(np.fft.rfft(tie * np.hanning(len(tie))))
        k = int(np.argmax(sp[1:]) + 1)
        r["tie_peak_hz"] = float(k * fs / len(tie))
        r["tie_peak_ratio"] = float(sp[k] / np.sqrt(np.sum(sp ** 2)))
    r["edges"] = len(edges)
    return r


def sine_fit(x, f0_guess, fs_guess=None):
    """在 f0_guess 附近做最小二乘正弦拟合：返回 (A, C, f, 残差RMS, fs)。
    只有 2~3 个周期时，FFT 分辨率不够；拟合能把频率估计到远超 FFT 的精度。"""
    n = len(x)
    idx = np.arange(n, dtype=np.float64)
    # 粗扫频率（相对 f0_guess ±0.5%），再在最优处细化
    best = None
    f = f0_guess
    span = 0.005 * f0_guess
    for _ in range(3):
        for cand in np.linspace(f - span, f + span, 201):
            w = 2 * np.pi * cand
            # 以样本为单位：若 fs 未知，用"每样本相位" = w/fs；这里先用归一化角频率
            pass
        break
    # 用归一化角频率拟合：x[i] ≈ A*sin(w*i + p) + C
    def fit_at(w):
        s = np.sin(w * idx); c = np.cos(w * idx)
        M = np.column_stack([s, c, np.ones(n)])
        coef, *_ = np.linalg.lstsq(M, x, rcond=None)
        res = x - M @ coef
        return float(np.sqrt(np.mean(res ** 2))), coef
    w0 = 2 * np.pi * f0_guess / (fs_guess if fs_guess else 1.0)
    # 粗扫（相对 w0 ±0.5%）
    ws = np.linspace(w0 * 0.995, w0 * 1.005, 401)
    best = min(((fit_at(w)[0], w) for w in ws), key=lambda t: t[0])
    # 细化两轮
    for _ in range(2):
        lo, hi = best[1] * 0.99999, best[1] * 1.00001
        ws = np.linspace(lo, hi, 201)
        best = min(((fit_at(w)[0], w) for w in ws), key=lambda t: t[0])
    rms, coef = fit_at(best[1])
    A = float(np.hypot(coef[0], coef[1]))
    C = float(coef[2])
    f_meas = best[1] / (2 * np.pi) * (fs_guess if fs_guess else 1.0)
    return A, C, f_meas, rms, best[1]


def write_csv(path, out, use_time=False, f0=None, fs=None):
    x, meta = read_bin(path)
    if use_time and fs is None:
        if not f0:
            raise SystemExit("--col time 需要 --fs（示波器屏幕上有）或 --f0 以自标定采样率")
        edges = schmitt_edges(x, 0.3, rising=True)
        if len(edges) < 2:
            raise SystemExit("上升沿太少（单次采集可能只有 2 个周期），无法自标定采样率 —— 请用 --fs")
        fs = np.diff(edges).mean() * f0
    with open(out, "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["index", "value", "time_s"] if use_time else ["index", "value"])
        for i, v in enumerate(x):
            if use_time:
                w.writerow([i, int(v), f"{i / fs:.12g}"])
            else:
                w.writerow([i, int(v)])
    return len(x), fs


def main(argv):
    ap = argparse.ArgumentParser(description="示波器 .bin 读取/转换/抖动测量")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("info")
    p.add_argument("files", nargs="+")

    p = sub.add_parser("csv")
    p.add_argument("bin")
    p.add_argument("out")
    p.add_argument("--col", choices=["index", "time"], default="index")
    p.add_argument("--f0", type=float, default=None)
    p.add_argument("--fs", type=float, default=None, help="采样率（示波器屏幕上就有，如 2e9）")

    p = sub.add_parser("jitter")
    p.add_argument("files", nargs="+")
    p.add_argument("--f0", type=float, default=None)
    p.add_argument("--fs", type=float, default=None)
    p.add_argument("--thr", type=float, default=0.3)

    a = ap.parse_args(argv)

    if a.cmd == "info":
        for f in a.files:
            x, m = read_bin(f)
            print(f"{os.path.basename(f)}: ver={m['version']} 头={m['header']} 点数={m['points']:,} "
                  f"ch={m['channels']} 头[32]={m['bits_field']} 头[412]={m['timebase_field']:.6g} "
                  f"min={x.min()} max={x.max()} mean={x.mean():.1f} std={x.std():.1f}")
        return 0

    if a.cmd == "csv":
        n, fs = write_csv(a.bin, a.out, a.col == "time", a.f0, a.fs)
        extra = f"（自标定 fs≈{fs/1e6:.4f} MSa/s）" if fs else ""
        print(f"已写 {a.out}：{n:,} 行{extra}")
        return 0

    for f in a.files:
        try:
            r = jitter_report(f, a.f0, a.thr, a.fs)
        except Exception as e:            # noqa: BLE001 - 诊断脚本，直接报原因
            print(f"  {os.path.basename(f)}: 读取失败 {e}")
            continue
        if "error" in r:
            print(f"  {r['file']}: {r['error']}")
            continue
        line = (f"  {r['file']:28s} 点数 {r['points']:>10,}  周期 {r['period_samples']:>9.3f} 样本")
        if "fs_calibrated" in r:
            line += (f"  fs≈{r['fs_calibrated']/1e6:>8.4f} MSa/s"
                     f"  抖动std {r['jitter_std_ns']:>8.1f} ns  峰峰 {r['jitter_pp_ns']:>8.1f} ns"
                     f"  TIEstd {r['tie_std_ns']:>8.1f} ns")
        if "plateau_std_lsb" in r:
            line += f"  平台std {r['plateau_std_lsb']:>7.2f} LSB"
        if "tie_peak_hz" in r:
            line += f"  TIE峰 {r['tie_peak_hz']:>8.1f} Hz(占{r['tie_peak_ratio']*100:.0f}%)"
        print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
