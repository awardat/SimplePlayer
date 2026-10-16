// 任意幅频 FIR 设计（逆 FFT + 窗）的测试
//
// 这条判据回答一个问题：**给你一条任意形状的目标幅频曲线，
// 设计出来的 FIR 到底有多接近它？** 于是判据的形式是：
//   目标曲线 -> design_fir_from_magnitude -> 用 filter_design::response_db 实测
//   -> 与目标逐点比对，报出最大偏差（dB）。
// 它是本项目里"按目标曲线设计"这条路的唯一判据 —— 滤波器菜单（M3）要按规格复刻
// 某类滤波器时，量的就是同一批数（通带偏差、过渡带、群延迟由线性相位结构保证）。
//
// ★ 实测纠正了一个直觉 ★
// 我原以为"曲线越陡越难拟合"。实测（见下面两条用例）显示决定抽头需求的是
// **目标里最低频的那个特征**，而不是陡峭程度：
//   · 中高频特征（≥200 Hz，周期 ≤240 样本）：513 抽头就能做到 0.5 dB 以内；
//   · 含 20 Hz 搁架（周期 2400 样本）：513 抽头偏差仍在 2 dB 以上。
// 原因是物理的：FIR 的时域支撑必须覆盖该特征的周期，与它多陡无关。
// 这条对滤波器菜单有直接含义：低频段的形状不是靠"加抽头"能便宜解决的，
// 它决定了任何一个滤波器的**最小可用长度**。

#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <vector>

#include <hrp/filter_design.hpp>
#include <hrp/magnitude_curve.hpp>

namespace {

constexpr double kFs = 48000.0;

// 只在某个频段内取样（用于"实用频段内"的偏差，例如 20 Hz~20 kHz）
[[nodiscard]] double max_deviation_band(const std::vector<double>& coeffs,
                                        const hrp::dsp::MagnitudeDbFn& target, double f_lo,
                                        double f_hi, std::size_t probes,
                                        double* at_freq = nullptr) {
    double worst = 0.0;
    double worst_f = 0.0;
    for (std::size_t i = 0; i <= probes; ++i) {
        const double f =
            f_lo + (f_hi - f_lo) * static_cast<double>(i) / static_cast<double>(probes);
        const double dev = std::fabs(hrp::dsp::response_db(coeffs, f) - target(f));
        if (dev > worst) {
            worst = dev;
            worst_f = f;
        }
    }
    if (at_freq != nullptr) {
        *at_freq = worst_f;
    }
    return worst;
}

// 由 (Hz, dB) 点列造一个目标函数（沿用 magnitude_curve 的插值/外推语义）
[[nodiscard]] hrp::dsp::MagnitudeDbFn target_from(const hrp::dsp::MagnitudeCurve& c) {
    return [&c](double f_norm) { return hrp::dsp::curve_gain_db(c, f_norm * kFs); };
}

}  // namespace

HRP_TEST(fir_arbitrary_is_symmetric_and_odd_only) {
    // 奇数抽头（Type I 线性相位）才支持；偶数返回空 —— 不悄悄换成半样本延迟的另一套东西。
    const hrp::dsp::MagnitudeDbFn flat = [](double) { return 0.0; };
    HRP_CHECK_EQ(hrp::dsp::design_fir_from_magnitude(flat, 128).empty(), true);
    HRP_CHECK_EQ(hrp::dsp::design_fir_from_magnitude(flat, 2).empty(), true);
    HRP_CHECK_EQ(hrp::dsp::design_fir_from_magnitude({}, 129).empty(), true);
    const std::vector<double> h = hrp::dsp::design_fir_from_magnitude(flat, 129);
    HRP_CHECK_EQ(h.size() == 129u, true);
    double worst_asym = 0.0;
    for (std::size_t n = 0; n < h.size(); ++n) {
        worst_asym = std::max(worst_asym, std::fabs(h[n] - h[h.size() - 1 - n]));
    }
    // 容差按实测定：实测 4.97e-15（逆 FFT 与加窗的舍入），取 1e-13 留 20 倍余量
    std::printf("    [info] 129 抽头：最大不对称 %.3e\n", worst_asym);
    HRP_CHECK_EQ(worst_asym < 1e-13, true);
}

HRP_TEST(fir_arbitrary_flat_target_is_unit_impulse) {
    // 全 0 dB 目标 -> 单位冲激（延迟 (taps-1)/2）。这是"不做任何事"的对应物：
    // 若这里不是冲激，说明设计器在平坦目标上引入了不该有的东西。
    const hrp::dsp::MagnitudeDbFn flat = [](double) { return 0.0; };
    const std::size_t taps = 65;
    const std::vector<double> h = hrp::dsp::design_fir_from_magnitude(flat, taps);
    const std::size_t center = (taps - 1) / 2;
    double max_off = 0.0;
    for (std::size_t n = 0; n < taps; ++n) {
        if (n != center) {
            max_off = std::max(max_off, std::fabs(h[n]));
        }
    }
    std::printf("    [info] 平坦目标：中心 %.6f、旁瓣最大 %.3e\n", h[center], max_off);
    HRP_CHECK_EQ(std::fabs(h[center] - 1.0) < 1e-12, true);
    HRP_CHECK_EQ(max_off < 1e-12, true);
    HRP_CHECK_EQ(std::fabs(hrp::dsp::response_db(h, 0.0)) < 1e-12, true);
}

HRP_TEST(fir_arbitrary_dc_anchor_follows_target) {
    // 对齐约定：Σh == 10^(目标直流值/20)。目标直流值非 0 时必须跟着走，
    // 否则整条曲线会整体平移一个常数（最难发现的那种错）。
    for (const double dc_db : {-6.0, 0.0, 3.0}) {
        const hrp::dsp::MagnitudeDbFn target = [dc_db](double) { return dc_db; };
        const std::vector<double> h = hrp::dsp::design_fir_from_magnitude(target, 129);
        const double got = hrp::dsp::response_db(h, 0.0);
        std::printf("    [info] 目标直流 %+.1f dB -> 实测 %.9f dB\n", dc_db, got);
        HRP_CHECK_EQ(std::fabs(got - dc_db) < 1e-9, true);
    }
}

HRP_TEST(fir_arbitrary_mid_high_features_converge) {
    // 目标里**最低的特征是 200 Hz**（周期 240 样本）：这类曲线几百抽头就该很准。
    hrp::dsp::MagnitudeCurve c;
    c.points.push_back({20.0, -3.0});
    c.points.push_back({200.0, -3.0});
    c.points.push_back({2000.0, 3.0});
    c.points.push_back({6000.0, 0.0});
    c.points.push_back({20000.0, -2.0});
    const hrp::dsp::MagnitudeDbFn target = target_from(c);
    std::vector<double> devs;
    for (const std::size_t taps : {129u, 257u, 513u, 1025u}) {
        const std::vector<double> h = hrp::dsp::design_fir_from_magnitude(target, taps);
        const double dev = max_deviation_band(h, target, 20.0 / kFs, 20000.0 / kFs, 4000);
        devs.push_back(dev);
        std::printf("    [info] 中高频目标 taps=%4zu：20Hz-20kHz 内最大偏差 %.4f dB\n", taps,
                    dev);
    }
    // 量化"够用"：513 抽头在实用频段内应进入 0.5 dB 以内
    HRP_CHECK_EQ(devs[2] < 0.5, true);
    // 单调性：抽头越多偏差不应变大（能抓住"长度用错"这类实现错误）
    bool monotone = true;
    for (std::size_t i = 1; i < devs.size(); ++i) {
        if (devs[i] > devs[i - 1] + 1e-9) {
            monotone = false;
        }
    }
    HRP_CHECK_EQ(monotone, true);
}

HRP_TEST(fir_arbitrary_low_frequency_feature_needs_length) {
    // ★ 决定抽头需求的是**最低频特征**，不是陡峭程度 ★
    // 这条目标只比上一条多了"20 Hz 处 -8 dB"（周期 2400 样本），
    // 于是在同样的抽头数下偏差大一个数量级。这是物理约束（时域支撑必须覆盖周期），
    // 不是实现缺陷 —— 所以判据是"把这条关系量化出来"，而不是断言它必须很小。
    hrp::dsp::MagnitudeCurve c;
    c.points.push_back({20.0, -8.0});
    c.points.push_back({200.0, 6.0});
    c.points.push_back({2000.0, 0.0});
    c.points.push_back({20000.0, 0.0});
    const hrp::dsp::MagnitudeDbFn target = target_from(c);
    double dev_513 = 0.0;
    double dev_2049 = 0.0;
    for (const std::size_t taps : {513u, 1025u, 2049u, 4097u}) {
        const std::vector<double> h = hrp::dsp::design_fir_from_magnitude(target, taps);
        double at = 0.0;
        const double dev = max_deviation_band(h, target, 20.0 / kFs, 20000.0 / kFs, 4000, &at);
        std::printf("    [info] 含 20Hz 搁架 taps=%4zu：最大偏差 %.4f dB @ %.0f Hz\n", taps,
                    dev, at * kFs);
        if (taps == 513u) {
            dev_513 = dev;
        }
        if (taps == 2049u) {
            dev_2049 = dev;
        }
    }
    // 把"低频难"钉成数字：513 抽头明显不够（>1 dB），2049 抽头才进入可用范围
    HRP_CHECK_EQ(dev_513 > 1.0, true);
    HRP_CHECK_EQ(dev_2049 < dev_513, true);
}

HRP_TEST(fir_arbitrary_window_trades_ripple_for_transition) {
    // 加窗把时域截断的振铃压下去，代价是急剧变化的过渡被加宽。
    // 用一个 30 dB 台阶的目标来对比两种窗：报告数据，并把"矩形窗过冲更大"钉住。
    const hrp::dsp::MagnitudeDbFn step_target = [](double f) {
        return (f < 0.1) ? 0.0 : -30.0;  // 归一化 0.1 处一个 30 dB 的台阶
    };
    const std::size_t taps = 129;
    const std::vector<double> rect = hrp::dsp::design_fir_from_magnitude(step_target, taps, 0.0);
    const std::vector<double> kaiser =
        hrp::dsp::design_fir_from_magnitude(step_target, taps, 60.0);
    double rect_over = 0.0;
    double kaiser_over = 0.0;
    for (std::size_t i = 0; i <= 400; ++i) {
        const double f = 0.1 * static_cast<double>(i) / 400.0;
        rect_over = std::max(rect_over, hrp::dsp::response_db(rect, f));
        kaiser_over = std::max(kaiser_over, hrp::dsp::response_db(kaiser, f));
    }
    std::printf("    [info] 30 dB 台阶、129 抽头：矩形窗通带最大过冲 %+.4f dB；"
                "Kaiser(60dB) %+.4f dB\n",
                rect_over, kaiser_over);
    HRP_CHECK_EQ(rect_over > kaiser_over, true);
    // 两者都必须是线性相位（对称）
    double worst_asym = 0.0;
    for (std::size_t n = 0; n < taps; ++n) {
        worst_asym = std::max(worst_asym, std::fabs(kaiser[n] - kaiser[taps - 1 - n]));
    }
    std::printf("    [info] Kaiser 版最大不对称 %.3e\n", worst_asym);
    HRP_CHECK_EQ(worst_asym < 1e-13, true);
}
