// 失真判据数学核心的单测（对应 音响失真-听感描述规范 §4）
//
// 这些判据本项目**曾用手写脚本**做过，并在同一轮里错了三次
//（读错字节宽度 / 混算 L↔R / 非整数周期导致假杂散）。
// 进库 + 进单测，就是为了下次不必重写，也不会再错。

#include "test_framework.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <hrp/analysis.hpp>

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kFs = 48000.0;
constexpr std::size_t kSecond = 48000;  // 1 秒 -> 1 kHz 恰好 1000 周期

[[nodiscard]] std::vector<double> tone(double amp, double f, std::size_t n) {
    std::vector<double> x(n);
    for (std::size_t i = 0; i < n; ++i) {
        x[i] = amp * std::sin(2.0 * kPi * f * static_cast<double>(i) / kFs);
    }
    return x;
}

}  // namespace

HRP_TEST(analysis_goertzel_integer_cycle_is_exact) {
    const std::vector<double> x = tone(0.5, 1000.0, kSecond);
    HRP_CHECK_EQ(hrp::dsp::is_integer_cycle(kSecond, 1000.0, kFs), true);
    const double m = hrp::dsp::goertzel(x.data(), kSecond, 1000.0, kFs);
    // 实数正弦：幅度的一半（正负频率各一半，DFT 固有性质，不是缩放错误）
    std::printf("    [info] 整数周期 1 kHz：Goertzel %.9f（期望 0.250000000）\n", m);
    HRP_CHECK_EQ(std::fabs(m - 0.25) < 1e-9, true);
}

HRP_TEST(analysis_non_integer_cycle_is_rejected) {
    // 65536 点在 48k 下对 1 kHz 是 1365.33 周期 -> 必须被判为非整数周期
    HRP_CHECK_EQ(hrp::dsp::is_integer_cycle(65536, 1000.0, kFs), false);
    // 而且用它读**干净**信号会读出"假杂散"：这正是本轮踩过的坑
    const std::vector<double> x = tone(0.5, 1000.0, 65536);
    const double good = hrp::dsp::goertzel(x.data(), kSecond, 1500.0, kFs);
    const double bad = hrp::dsp::goertzel(x.data(), 65536, 1500.0, kFs);
    std::printf("    [info] 同一干净信号的 1.5 kHz 探针：整数周期 %.3e  非整数周期 %.3e（相差 %.0f 倍）\n",
                good, bad, bad / std::max(good, 1e-30));
    HRP_CHECK_EQ(good < bad * 1e-4, true);
}

HRP_TEST(analysis_spurs_on_clean_tone) {
    const std::vector<double> x = tone(0.5, 1000.0, kSecond);
    const auto r = hrp::dsp::spurs(x.data(), kSecond, kFs, 1000.0, {1500.0, 2500.0, 7300.0});
    std::printf("    [info] 干净正弦：最差杂散 %.1f dBc @ %.0f Hz（整数周期=%d）\n", r.worst_dbc,
                r.worst_freq, r.integer_cycle_ok ? 1 : 0);
    HRP_CHECK_EQ(r.integer_cycle_ok, true);
    // 双精度噪声底：干净到 -200 dBc 以下
    HRP_CHECK_EQ(r.worst_dbc < -200.0, true);
    HRP_CHECK_EQ(r.clean(-200.0), true);
}

HRP_TEST(analysis_spurs_detect_added_tone) {
    std::vector<double> x = tone(0.5, 1000.0, kSecond);
    const double amp = 0.5 * std::pow(10.0, -80.0 / 20.0);
    for (std::size_t i = 0; i < kSecond; ++i) {
        x[i] += amp * std::sin(2.0 * kPi * 7300.0 * static_cast<double>(i) / kFs);
    }
    const auto r = hrp::dsp::spurs(x.data(), kSecond, kFs, 1000.0, {1500.0, 2500.0, 7300.0});
    double at_7300 = 0.0;
    for (const auto& s : r.probes) {
        if (std::fabs(s.freq - 7300.0) < 1.0) {
            at_7300 = s.dbc;
        }
    }
    std::printf("    [info] 注入 -80 dBc @7300 Hz：实测 %.2f dBc（最差 %.1f dBc）\n", at_7300,
                r.worst_dbc);
    HRP_CHECK_EQ(std::fabs(at_7300 + 80.0) < 1.0, true);
}

HRP_TEST(analysis_compare_null_and_known_gain) {
    std::vector<double> a = tone(0.5, 1000.0, 4096);
    std::vector<double> b = a;
    auto r = hrp::dsp::compare(a.data(), b.data(), a.size());
    HRP_CHECK_EQ(r.max_abs == 0.0, true);
    HRP_CHECK_EQ(r.null_depth_db() > 900.0, true);

    // 已知 -6 dB：残余峰值应精确等于 0.5·(1 − 10^(−6/20))
    const double g = std::pow(10.0, -6.0 / 20.0);
    for (double& v : b) {
        v *= g;
    }
    r = hrp::dsp::compare(a.data(), b.data(), a.size());
    const double expect = 0.5 * (1.0 - g);
    std::printf("    [info] -6 dB 对照：残余峰值 %.6f（期望 %.6f）null 深度 %.2f dB\n", r.max_abs,
                expect, r.null_depth_db());
    HRP_CHECK_EQ(std::fabs(r.max_abs - expect) < 1e-6, true);
}

HRP_TEST(analysis_top_peaks_finds_tone) {
    // 峰值用 2 的幂长度（FFT 约束）。此时 1 kHz 不是整数周期，
    // Hann 会把能量摊到相邻 bin，峰值读数会偏低约 0.5 dB —— 容差据此放宽。
    const std::vector<double> x = tone(0.5, 1000.0, 32768);
    const auto peaks = hrp::dsp::top_peaks(x, kFs, 3);
    HRP_CHECK_EQ(peaks.empty(), false);
    std::printf("    [info] 最强峰：%.1f Hz %.2f dBFS（期望 1000 Hz / -6.02 dBFS）\n", peaks[0].freq,
                peaks[0].dbfs);
    HRP_CHECK_EQ(std::fabs(peaks[0].freq - 1000.0) < 8.0, true);
    HRP_CHECK_EQ(std::fabs(peaks[0].dbfs + 6.02) < 1.5, true);
}

HRP_TEST(analysis_absolute_threshold_known_value) {
    // Terhardt 近似式在 1 kHz 处应给出约 3.4 dB SPL（自由场听阈的常识值）。
    // 这是一个"已知值"检查：公式抄错时它会立刻失败。
    const double t1k = hrp::dsp::absolute_threshold_spl(1000.0);
    const double t3k = hrp::dsp::absolute_threshold_spl(3000.0);
    std::printf("    [info] 绝对听阈：1 kHz %.2f dB SPL，3 kHz %.2f dB SPL\n", t1k, t3k);
    HRP_CHECK_EQ(std::fabs(t1k - 3.4) < 0.3, true);
    // 3–4 kHz 是听阈最低处（等响曲线），必须低于 1 kHz
    HRP_CHECK_EQ(t3k < t1k, true);
    // 低频听阈应当显著更高
    HRP_CHECK_EQ(hrp::dsp::absolute_threshold_spl(50.0) > 30.0, true);
}

HRP_TEST(analysis_audibility_verdicts) {
    // 参考信号：1 kHz 满幅附近的音；残余：比它低 X dB 的同频信号。
    // 判据：残余远低于掩蔽阈 -> 不可闻；高于阈 -> 明显。
    const std::vector<double> sig = tone(0.5, 1000.0, kSecond);
    auto make_residual = [&](double db) {
        std::vector<double> r(kSecond);
        const double a = 0.5 * std::pow(10.0, db / 20.0);
        for (std::size_t i = 0; i < kSecond; ++i) {
            r[i] = a * std::sin(2.0 * kPi * 1000.0 * static_cast<double>(i) / kFs);
        }
        return r;
    };
    const auto quiet = hrp::dsp::audibility(sig, make_residual(-120.0), kFs);
    const auto loud = hrp::dsp::audibility(sig, make_residual(-3.0), kFs);
    std::printf("    [info] 残余 -120 dB：最差带 %.0f Hz 余量 %.1f dB -> %s\n", quiet.worst_center_hz,
                quiet.worst_margin_db, quiet.verdict);
    std::printf("    [info] 残余   -3 dB：最差带 %.0f Hz 余量 %.1f dB -> %s\n", loud.worst_center_hz,
                loud.worst_margin_db, loud.verdict);
    // 低于掩蔽阈：余量必须为负（被掩蔽）；高于：为正（可闻）
    HRP_CHECK_EQ(quiet.worst_margin_db < -6.0, true);
    HRP_CHECK_EQ(loud.worst_margin_db > 0.0, true);
    // 最容易被听到的带应当落在信号所在频段（1 kHz 附近，1/3 倍频带中心）
    HRP_CHECK_EQ(quiet.worst_center_hz > 700.0 && quiet.worst_center_hz < 1400.0, true);
    // 方向性检查必须用**静音参考**：有信号时阈值由"信号 − 掩蔽偏移"主导，
    // 改 SPL 假设不会有任何影响（那是模型的正确行为，不是缺陷）。
    // 静音时阈值完全由绝对听阈决定，方向是：**声压级越高 -> 同一数字残余越响 -> 余量越大**。
    const std::vector<double> silence(kSecond, 0.0);
    hrp::dsp::AudibilityConfig low_spl;
    low_spl.spl_at_full_scale = 60.0;
    const auto sil_ref = hrp::dsp::audibility(silence, make_residual(-120.0), kFs);
    const auto sil_low = hrp::dsp::audibility(silence, make_residual(-120.0), kFs, low_spl);
    std::printf("    [info] 静音参考下的同一残余：90 dB SPL 余量 %.1f dB，60 dB SPL 余量 %.1f dB\n",
                sil_ref.worst_margin_db, sil_low.worst_margin_db);
    HRP_CHECK_EQ(sil_ref.worst_margin_db > sil_low.worst_margin_db, true);
}

HRP_TEST(analysis_format_check_catches_ambiguity) {
    // 147840 字节：按 32/2 读是 18480 帧，按 16/2 读是 36960 帧 —— 两种都整除，
    // 所以"长度整除"本身不足以保证位宽选对；必须把**其它解释**一并暴露出来。
    const auto c32 = hrp::dsp::check_format(147840, 32, 2, 48000.0);
    std::printf("    [info] 147840 字节按 32/2：可整除=%d 帧=%zu 时长=%.3f s，其它解释 %zu 个\n",
                c32.length_divisible ? 1 : 0, c32.frames, c32.seconds, c32.alternatives.size());
    HRP_CHECK_EQ(c32.length_divisible, true);
    HRP_CHECK_EQ(c32.frames == 18480u, true);
    HRP_CHECK_EQ(c32.alternatives.size() >= 1u, true);
    bool has16 = false;
    for (const auto& alt : c32.alternatives) {
        if (alt.first == 16u && alt.second == 36960u) {
            has16 = true;
        }
    }
    HRP_CHECK_EQ(has16, true);

    // 不整除：必须能识别出来（100 字节不是 8 的整数倍）
    const auto bad = hrp::dsp::check_format(100, 32, 2, 48000.0);
    HRP_CHECK_EQ(bad.length_divisible, false);
}

HRP_TEST(analysis_width_hint_reproduces_the_real_bug) {
    // ★ 忠实复现本项目的真实故障 ★
    // 用一个 1 kHz 的 16 位声道，按 int16 打包，再**当成 int32 读**：
    // 每个 32 位字 = 低 16 位放 s[2i]、高 16 位放 s[2i+1] -> 实际得到的是
    // "隔一个取一个"的序列；按原采样率解释，它的频率会翻倍。
    // 当时的现象正是"能量跑到 2 倍频率上"，而那时没有检查能发现它。
    const std::size_t frames16 = 48000;
    std::vector<std::int16_t> s16(frames16);
    for (std::size_t i = 0; i < frames16; ++i) {
        s16[i] = static_cast<std::int16_t>(
            std::lround(0.5 * 32767.0 * std::sin(2.0 * kPi * 1000.0 * static_cast<double>(i) / kFs)));
    }
    const std::size_t words = frames16 / 2;
    std::vector<double> misread(words);
    for (std::size_t i = 0; i < words; ++i) {
        const std::int32_t w = static_cast<std::int32_t>(static_cast<std::uint16_t>(s16[2 * i])) |
                               (static_cast<std::int32_t>(static_cast<std::uint16_t>(s16[2 * i + 1]))
                                << 16);
        misread[i] = static_cast<double>(w) / 2147483648.0;
    }
    const auto hint = hrp::dsp::hint_wrong_width(misread.data(), misread.size(), kFs, 1000.0);
    std::printf("    [info] 16 位当 32 位读：指定 1000 Hz 处相对最强 %.1f dB；"
                "疑似=%d，找到 %.0f Hz（%.1f dB）\n",
                hint.fundamental_dbc, hint.suspicious ? 1 : 0, hint.found_hz, hint.found_dbc);
    HRP_CHECK_EQ(hint.suspicious, true);
    HRP_CHECK_EQ(std::fabs(hint.found_hz - 2000.0) < 1.0, true);  // 正好翻倍

    // 反例：正常读取（整数周期 1 kHz）不应误报
    const std::vector<double> good = tone(0.5, 1000.0, kSecond);
    const auto ok = hrp::dsp::hint_wrong_width(good.data(), good.size(), kFs, 1000.0);
    HRP_CHECK_EQ(ok.suspicious, false);
    HRP_CHECK_EQ(ok.fundamental_dbc > -1.0, true);
}
