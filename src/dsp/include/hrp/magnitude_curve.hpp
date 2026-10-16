#pragma once

// ============================================================================
// 幅频曲线：频率 -> 增益 的**点列** + 求值（对数频率轴插值 / 范围外策略）
// ============================================================================
// 在本项目里的角色**只有这一个**：
//   给 `design_fir_from_magnitude()`（filter_design.hpp）提供**目标函数** ——
//   即判据 tests/test_fir_design_arbitrary.cpp 那条链：
//   "目标曲线 -> 设计 FIR -> 用 response_db 实测 -> 与目标逐点比对最大偏差（dB）"。
//
// ★ 它不是 EQ ★
//   本项目不做 EQ（定位见 README：把文件里的样值逐位送进设备 + 只做升频滤波器）。
//   上一方案里这个文件叫 `eq_curve.hpp`，除下面保留的两件事之外还带着一整条
//   **EQ 导入线**：AutoEq GraphicEQ 解析、REW 测量导入、绝对 SPL 判定与换算、
//   preamp 建议、曲线最大/最小增益。
//   那些**没有跟着搬过来**，理由有两条，都不是"不好用"：
//     1. 它们不属于这条线（没有 EQ 阶段，解析出来的曲线无处可去）；
//     2. 搬过来的种子里**没有任何判据覆盖它们**（旧仓库的 `tests/test_eq_curve.cpp`
//        刻意没搬）—— 按本项目的方法论，"没有判据的代码"等于"会悄悄腐烂的代码"。
//   将来若真要做"按测量曲线校正"，请从旧仓库取回那份 `eq_curve.hpp` 并**连带它的判据**，
//   而不是让这条导入线在这里重新长回来。
//
// 【决策一】插值：**在对数频率轴上线性插值 dB**
//   即 gain(f) = g1 + (g2-g1)·(ln f − ln f1)/(ln f2 − ln f1)。
//   为什么不是线性频率轴：
//     · 听感分辨率在频率上是**对数**的（倍频程才是等距的感知单位）；
//     · 实际曲线的采样点也是对数分布（典型覆盖 20 Hz~20 kHz，即 3 个十倍频程；
//       若按线性频率轴插值，99.9% 的插值区间都挤在 10 kHz 以上，
//       而低频段 20→40 Hz 这一整个倍频程只剩一个点的宽度）。
//   换个说法：这条选择决定了"设计出来的 FIR 在低频端是不是可信的"。
//
// 【决策二】测量范围外的外推：**三种策略，默认 HoldLast，并且必须自报用了哪个**
//   曲线只覆盖测量/定义范围，范围外没有依据，怎么做都是**假设**。本项目的做法是：
//   把假设摆到台面上、可配置、并如实报告（自报不变量：静默是缺陷），而不是悄悄选一个。
//     · HoldLast（默认）：范围外保持端点的值（常数值外推）。最小干预、无台阶。
//     · RollOffOneOctave：在端点外侧**一个倍频程**内，按对数频率线性过渡到 0 dB。
//       避免在超声段（或极低频）继续施加 boost/cut，而渐变又避免了台阶。
//     · Zero：范围外直接 0 dB。把"范围外不校正"这个假设**显式**表达出来；
//       代价是在端点处形成一个拐折（值连续、斜率不连续）。
//   ★ 调用方拿到策略后应当把它报出来，而不是让用户从行为去反推。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace hrp::dsp {

struct MagnitudePoint {
    double freq = 1000.0;
    double gain_db = 0.0;
};

// 点列按频率**升序**（调用方负责排好；本文件不做解析，也不再代管排序/去重）
struct MagnitudeCurve {
    std::vector<MagnitudePoint> points;

    [[nodiscard]] bool empty() const noexcept { return points.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return points.size(); }
};

enum class CurveExtrapolation {
    HoldLast,          // 默认：范围外保持末点（最小干预、无台阶）
    RollOffOneOctave,  // 末点外侧一个倍频程内线性过渡到 0 dB
    Zero,              // 范围外直接 0 dB（显式假设，但有拐折）
};

[[nodiscard]] inline const char* curve_extrapolation_name(CurveExtrapolation e) noexcept {
    switch (e) {
        case CurveExtrapolation::HoldLast:
            return "保持末点";
        case CurveExtrapolation::RollOffOneOctave:
            return "一个倍频程内回落到 0 dB";
        case CurveExtrapolation::Zero:
            return "范围外为 0 dB";
    }
    return "?";
}

// 曲线在某个频率处的增益（dB）。
// 插值在**对数频率轴**上线性；范围外按 ex 策略（见文件头【决策二】）。
[[nodiscard]] inline double curve_gain_db(const MagnitudeCurve& c, double freq,
                                          CurveExtrapolation ex =
                                              CurveExtrapolation::HoldLast) {
    if (c.points.empty()) {
        return 0.0;
    }
    if (c.points.size() == 1) {
        return c.points.front().gain_db;  // 单点无法定义形状：按常数处理
    }
    if (!std::isfinite(freq)) {
        return 0.0;
    }
    const MagnitudePoint& first = c.points.front();
    const MagnitudePoint& last = c.points.back();
    // 0 Hz（以及任何"低于首点"的非正频率）：**外推策略同样适用**。
    // 0 Hz 在对数轴上没有意义，但"它低于首点"这件事有意义，而三种策略都能回答它
    // （HoldLast 给首点值、Zero 给 0、RollOff 在 0 Hz 处早已落到 0）。
    // ★ 这条对 FIR 设计路径很关键 ★：设计器按"目标在直流处的值"对齐增益
    // （filter_design.hpp 的约定 1），如果这里对 0 Hz 特殊返回 0，
    // 低频段就会整体错位一个常数 —— 那是最容易被忽略的"差一个常数"。
    if (freq <= 0.0) {
        return (ex == CurveExtrapolation::HoldLast) ? first.gain_db : 0.0;
    }
    // 末点外侧一个倍频程的线性过渡（用于 RollOffOneOctave）
    auto rolloff = [&](double g, double f_edge, double f) {
        const double octave = (f < f_edge) ? f_edge * 0.5 : f_edge * 2.0;
        const double lf = std::log(f);
        const double le = std::log(f_edge);
        const double lo = std::log(octave);
        if ((f < f_edge && f <= octave) || (f > f_edge && f >= octave)) {
            return 0.0;
        }
        const double t = (lf - lo) / (le - lo);  // 0 在倍频程外端、1 在末点
        return g * t;
    };
    // ★ 端点本身必须**始终**等于端点值 ★：外推只作用于**严格外侧**。
    // 上一版写成 `freq <= first.freq` 就走外推，于是 Zero 策略在端点处返回 0 ——
    // 那会让响应在最末一个数据点上突然塌掉（值不连续），而"数据点处必须精确等于该点"
    // 是插值的基本契约。（旧仓库的判据正是靠这条抓住它的，本仓库沿用同一语义。）
    if (freq < first.freq) {
        switch (ex) {
            case CurveExtrapolation::HoldLast:
                return first.gain_db;
            case CurveExtrapolation::Zero:
                return 0.0;
            case CurveExtrapolation::RollOffOneOctave:
                return rolloff(first.gain_db, first.freq, freq);
        }
    }
    if (freq > last.freq) {
        switch (ex) {
            case CurveExtrapolation::HoldLast:
                return last.gain_db;
            case CurveExtrapolation::Zero:
                return 0.0;
            case CurveExtrapolation::RollOffOneOctave:
                return rolloff(last.gain_db, last.freq, freq);
        }
    }
    // 区间内：对数频率轴线性插值
    for (std::size_t i = 1; i < c.points.size(); ++i) {
        const MagnitudePoint& a = c.points[i - 1];
        const MagnitudePoint& b = c.points[i];
        if (freq >= a.freq && freq <= b.freq) {
            if (b.freq == a.freq) {
                return b.gain_db;  // 同频率点：取后者（防御；调用方本应去重）
            }
            const double t =
                (std::log(freq) - std::log(a.freq)) / (std::log(b.freq) - std::log(a.freq));
            return a.gain_db + (b.gain_db - a.gain_db) * t;
        }
    }
    return last.gain_db;  // 理论上不可达
}

}  // namespace hrp::dsp
