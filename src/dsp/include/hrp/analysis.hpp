#pragma once

// ============================================================================
// 失真判据的数学核心（对应 音响失真-听感描述规范 §4）
// ============================================================================
// 为什么要有这个文件：规范 §4 的判据必须是**能被程序算出来的数字**。
// 本项目曾用**手写脚本**做同一件事，并在同一轮里错了三次：
//   · 把 16 位转储按 4 字节/样值读
//   · 把交错立体声的 L↔R 差当成"样值跳变"（差点得出"数据已损坏"的错误结论）
//   · 用非整数周期做单频分析，泄漏把 -150 dBc 的干净信号抬成 -68 dBc 的假杂散
// 所以：判据进库、进单测；工具只做 I/O 与排版。
//
// 规范 §4.1（残余/null）与 §4.2（电平斜率）在此提供计算原语；
// 判读（可闻性、掩蔽余量）属 §4.3，另行实施（hrp-audibility）。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>
#include <vector>

#include <hrp/fft.hpp>

namespace hrp::dsp {

// 本编译环境是严格 ANSI，自带一份 pi（与仓库其它模块一致）。
constexpr double kAnalysisPi = 3.14159265358979323846;

// ---------------------------------------------------------------------------
// §4.1 残余（null test）
// ---------------------------------------------------------------------------

struct Residual {
    std::size_t frames = 0;
    double max_abs = 0.0;    // 残余峰值（满幅比）
    double rms = 0.0;        // 残余 RMS（满幅比）
    std::size_t max_at = 0;  // 残余峰值所在帧
    double ref_rms = 0.0;    // 参考路 RMS（满幅比）

    // 残余相对参考的信噪比（dB）。两条完全相同的通路应为 +inf。
    [[nodiscard]] double null_depth_db() const noexcept {
        if (rms <= 0.0) {
            return 1000.0;  // 数值上完全抵消
        }
        if (ref_rms <= 0.0) {
            return -1000.0;
        }
        return 20.0 * std::log10(ref_rms / rms);
    }
};

// 逐样值相减：a - b。两路长度取较小者。
[[nodiscard]] inline Residual compare(const double* a, const double* b, std::size_t frames) {
    Residual r;
    if (a == nullptr || b == nullptr || frames == 0) {
        return r;
    }
    r.frames = frames;
    double sum_sq = 0.0;
    double ref_sq = 0.0;
    for (std::size_t i = 0; i < frames; ++i) {
        const double d = a[i] - b[i];
        const double ad = std::fabs(d);
        if (ad > r.max_abs) {
            r.max_abs = ad;
            r.max_at = i;
        }
        sum_sq += d * d;
        ref_sq += a[i] * a[i];
    }
    r.rms = std::sqrt(sum_sq / static_cast<double>(frames));
    r.ref_rms = std::sqrt(ref_sq / static_cast<double>(frames));
    return r;
}

// ---------------------------------------------------------------------------
// §4.1 单频幅度（Goertzel）
// ---------------------------------------------------------------------------
//
// ★ 必须整数周期 ★：在 n 个样点内 f 若不是整数周期，泄漏会让结果失去意义
//（本项目实测：同样的干净信号，非整数周期时"杂散"被抬到 -68 dBc）。
// is_integer_cycle() 用来在工具里**提前拒绝**这种测量，而不是给出一个好看但错的数。
[[nodiscard]] inline bool is_integer_cycle(std::size_t n, double freq, double sample_rate,
                                           double tol = 1e-6) {
    if (n == 0 || sample_rate <= 0.0 || freq <= 0.0) {
        return false;
    }
    const double cycles = freq * static_cast<double>(n) / sample_rate;
    return std::fabs(cycles - std::round(cycles)) <= tol;
}

// 返回线性幅度（与输入同单位）。对实数正弦，返回值为其**幅度的一半**
//（正负频率各一半；这是 DFT 的固有性质，不是缩放错误）。
[[nodiscard]] inline double goertzel(const double* x, std::size_t n, double freq,
                                     double sample_rate) {
    if (x == nullptr || n == 0 || sample_rate <= 0.0) {
        return 0.0;
    }
    const double w = 2.0 * kAnalysisPi * freq / sample_rate;
    const double coeff = 2.0 * std::cos(w);
    double s1 = 0.0;
    double s2 = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double s = x[i] + coeff * s1 - s2;
        s2 = s1;
        s1 = s;
    }
    const double p = s1 * s1 + s2 * s2 - coeff * s1 * s2;
    return std::sqrt(std::max(p, 0.0)) / static_cast<double>(n);
}

struct Spur {
    double freq = 0.0;
    double dbc = 0.0;  // 相对基频（dB）
};

struct SpurReport {
    double fundamental = 0.0;  // 基频线性幅度（实数正弦的一半）
    bool integer_cycle_ok = false;
    std::vector<Spur> harmonics;  // 2f0, 3f0, ...
    std::vector<Spur> probes;     // 指定的非谐波频率
    // ★ 初值必须是"负无穷"而不是 0 ★：杂散都是负 dBc，用 0 做初值会让
    //    "取最大"永远不成立 -> 恒报最差杂散 0 dBc（一个恒定且错误的结论）。
    double worst_dbc = -1000.0;   // 最差杂散（含谐波与探针）
    double worst_freq = 0.0;

    [[nodiscard]] bool clean(double threshold_dbc) const noexcept {
        return integer_cycle_ok && worst_dbc <= threshold_dbc;
    }
};

// 单音杂散分析：谐波 + 指定非谐波探针。
// 任一个频率不是整数周期，integer_cycle_ok 即为 false —— 调用方应据此**拒绝**结论。
[[nodiscard]] inline SpurReport spurs(const double* x, std::size_t n, double sample_rate, double f0,
                                      const std::vector<double>& probe_freqs,
                                      unsigned harmonic_count = 6) {
    SpurReport r;
    if (x == nullptr || n == 0 || f0 <= 0.0 || sample_rate <= 0.0) {
        return r;
    }
    r.fundamental = goertzel(x, n, f0, sample_rate);
    if (r.fundamental <= 0.0) {
        return r;
    }
    r.integer_cycle_ok = is_integer_cycle(n, f0, sample_rate);
    auto record = [&](std::vector<Spur>& into, double f) {
        r.integer_cycle_ok = r.integer_cycle_ok && is_integer_cycle(n, f, sample_rate);
        const double m = goertzel(x, n, f, sample_rate);
        const double dbc = 20.0 * std::log10(std::max(m, 1e-30) / r.fundamental);
        into.push_back(Spur{f, dbc});
        if (dbc > r.worst_dbc) {
            r.worst_dbc = dbc;
            r.worst_freq = f;
        }
    };
    for (unsigned k = 2; k <= harmonic_count + 1; ++k) {
        const double f = f0 * static_cast<double>(k);
        if (f >= sample_rate * 0.5) {
            break;
        }
        record(r.harmonics, f);
    }
    for (const double f : probe_freqs) {
        if (f <= 0.0 || f >= sample_rate * 0.5) {
            continue;
        }
        record(r.probes, f);
    }
    return r;
}

// ---------------------------------------------------------------------------
// §4.1 频谱峰（残余的"形状"，用于分类残余类型）
// ---------------------------------------------------------------------------

struct Peak {
    double freq = 0.0;
    double dbfs = 0.0;
};

// Hann 窗 + FFT，返回最大的 count 个峰（不含直流）。
// 注意：加窗会引入自身的裙边，所以"峰"用于**看形状/找位置**，
// 定量判据请用整数周期的 goertzel()。
[[nodiscard]] inline std::vector<Peak> top_peaks(const std::vector<double>& x, double sample_rate,
                                                 std::size_t count = 8) {
    std::vector<Peak> out;
    if (x.size() < 16 || sample_rate <= 0.0) {
        return out;
    }
    // ★ hrp::dsp::fft 是基-2 FFT：长度必须是 2 的幂 ★
    // 不处理会得到看似合理、实际完全错误的峰值（实测 48000 点时报 23988 Hz）。
    std::size_t n = 1;
    while (n * 2 <= x.size()) {
        n *= 2;
    }
    std::vector<std::complex<double>> buf(n);
    double win_sum = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double w = 0.5 - 0.5 * std::cos(2.0 * kAnalysisPi * static_cast<double>(i) /
                                              static_cast<double>(n - 1));
        win_sum += w;
        buf[i] = std::complex<double>(x[i] * w, 0.0);
    }
    hrp::dsp::fft(buf, false);
    const std::size_t half = n / 2;
    std::vector<Peak> all;
    all.reserve(half);
    for (std::size_t k = 1; k < half; ++k) {
        // 归一化：实数正弦 -> 幅度
        const double mag = 2.0 * std::abs(buf[k]) / std::max(win_sum, 1e-30);
        all.push_back(Peak{static_cast<double>(k) * sample_rate / static_cast<double>(n),
                           20.0 * std::log10(std::max(mag, 1e-30))});
    }
    std::partial_sort(all.begin(),
                      all.begin() + static_cast<std::ptrdiff_t>(std::min(count, all.size())),
                      all.end(), [](const Peak& p, const Peak& q) { return p.dbfs > q.dbfs; });
    if (all.size() > count) {
        all.resize(count);
    }
    return all;
}

// ---------------------------------------------------------------------------
// §4.3 可闻性（掩蔽余量）—— 把"能否听出"变成数字
// ---------------------------------------------------------------------------
//
// ★ 这是**简化模型**，不是 PEAQ ★
// 规范 §4.3 要求给"相对掩蔽阈的 dB 余量"而不是 THD%；§6.2 又要求阈值类数值
// **必须本机标定**。所以这里：
//   · 绝对听阈用 Terhardt 近似式（quiet 条件）
//   · 掩蔽用"同临界带内信号电平减一个偏移"的简化模型（不做完整扩展函数卷积）
//   · 全部参数可由调用方覆盖；默认值只是起点，不是结论
// 用法：拿 null 的残余 + 参考信号，问"最容易被听到的那一带还剩多少余量"。

struct BandMargin {
    double center_hz = 0.0;
    double signal_db = 0.0;     // 该带信号电平（dBFS）
    double residual_db = 0.0;   // 该带残余电平（dBFS）
    double threshold_db = 0.0;  // 该带掩蔽阈（dBFS）
    double margin_db = 0.0;     // 残余 − 阈；< 0 = 被掩蔽
};

struct AudibilityConfig {
    double spl_at_full_scale = 90.0;  // 0 dBFS 对应的声压级（dB SPL）
    double masking_offset_db = 12.0;  // 同带内信号高出残余多少才算被掩蔽
};

struct AudibilityReport {
    std::vector<BandMargin> bands;
    double worst_margin_db = -1000.0;  // 最大余量 = 最容易被听到的那一带
    double worst_center_hz = 0.0;
    const char* verdict = "";
};

// Terhardt 绝对听阈近似式（dB SPL）
[[nodiscard]] inline double absolute_threshold_spl(double freq_hz) {
    const double x = std::max(freq_hz, 20.0) / 1000.0;
    return 3.64 * std::pow(x, -0.8) - 6.5 * std::exp(-0.6 * (x - 3.3) * (x - 3.3)) +
           1.0e-3 * x * x * x * x;
}

// 1/3 倍频带中心频率（25 Hz .. 20 kHz）
[[nodiscard]] inline std::vector<double> third_octave_centers() {
    std::vector<double> out;
    for (int n = -40; n <= 17; ++n) {
        const double f = 1000.0 * std::pow(2.0, static_cast<double>(n) / 3.0);
        if (f >= 25.0 && f <= 20000.0) {
            out.push_back(f);
        }
    }
    return out;
}

// 把信号按 1/3 倍频带汇总成电平（dBFS）。长度取不超过输入的 2 的幂（基-2 FFT 约束）。
[[nodiscard]] inline std::vector<double> band_levels(const std::vector<double>& x, double rate,
                                                     const std::vector<double>& centers) {
    std::vector<double> out(centers.size(), -1000.0);
    if (x.size() < 64 || rate <= 0.0 || centers.empty()) {
        return out;
    }
    std::size_t n = 1;
    while (n * 2 <= x.size()) {
        n *= 2;
    }
    std::vector<std::complex<double>> buf(n);
    double win_sum = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double w = 0.5 - 0.5 * std::cos(2.0 * kAnalysisPi * static_cast<double>(i) /
                                              static_cast<double>(n - 1));
        win_sum += w;
        buf[i] = std::complex<double>(x[i] * w, 0.0);
    }
    hrp::dsp::fft(buf, false);
    std::vector<double> power(centers.size(), 0.0);
    for (std::size_t k = 1; k < n / 2; ++k) {
        const double f = static_cast<double>(k) * rate / static_cast<double>(n);
        std::size_t best = 0;
        double best_d = 1e30;
        for (std::size_t b = 0; b < centers.size(); ++b) {
            const double d = std::fabs(std::log(f / centers[b]));
            if (d < best_d) {
                best_d = d;
                best = b;
            }
        }
        const double mag = 2.0 * std::abs(buf[k]) / std::max(win_sum, 1e-30);
        power[best] += mag * mag;
    }
    for (std::size_t b = 0; b < centers.size(); ++b) {
        out[b] = 10.0 * std::log10(std::max(power[b], 1e-30));
    }
    return out;
}

// 残余相对掩蔽阈的余量。signal 为参考信号（如源），residual 为 null 残余。
[[nodiscard]] inline AudibilityReport audibility(const std::vector<double>& signal,
                                                 const std::vector<double>& residual, double rate,
                                                 const AudibilityConfig& cfg = {}) {
    AudibilityReport r;
    const std::vector<double> centers = third_octave_centers();
    const std::vector<double> sig = band_levels(signal, rate, centers);
    const std::vector<double> res = band_levels(residual, rate, centers);
    for (std::size_t b = 0; b < centers.size(); ++b) {
        BandMargin m;
        m.center_hz = centers[b];
        m.signal_db = sig[b];
        m.residual_db = res[b];
        const double abs_th = absolute_threshold_spl(centers[b]) - cfg.spl_at_full_scale;
        m.threshold_db = std::max(abs_th, m.signal_db - cfg.masking_offset_db);
        m.margin_db = m.residual_db - m.threshold_db;
        if (m.margin_db > r.worst_margin_db) {
            r.worst_margin_db = m.margin_db;
            r.worst_center_hz = m.center_hz;
        }
        r.bands.push_back(m);
    }
    r.verdict = (r.worst_margin_db <= -6.0)    ? "不可闻（余量 <= -6 dB）"
                : (r.worst_margin_db <= 0.0)   ? "边缘（余量 -6..0 dB）"
                                               : "明显（余量 > 0 dB）";
    return r;
}

// ---------------------------------------------------------------------------
// §7 常见误判的**结构性防线**：格式不匹配
// ---------------------------------------------------------------------------
//
// 本项目曾用错位宽读转储（16 位当 32 位）并**基于它做了分析**：
// 那次的现象是"能量跑到 2 倍频率上"。如果当时有下面这两条检查，当场就会暴露。
// 教训：判据工具必须能**拒绝可疑输入**，而不是忠实地分析垃圾。

struct FormatCheck {
    bool length_divisible = false;  // 文件长度是否为"帧长"的整数倍
    std::size_t frames = 0;
    double seconds = 0.0;
    // 其它常见位宽下的解释（用于暴露"位宽选错"这种歧义：(位数, 帧数)）
    std::vector<std::pair<unsigned, std::size_t>> alternatives;
};

[[nodiscard]] inline FormatCheck check_format(std::size_t file_bytes, unsigned bits,
                                              unsigned channels, double rate) {
    FormatCheck c;
    if (bits == 0 || channels == 0) {
        return c;
    }
    const std::size_t frame_bytes = static_cast<std::size_t>(bits / 8u) * channels;
    if (frame_bytes == 0) {
        return c;
    }
    c.length_divisible = (file_bytes % frame_bytes) == 0;
    c.frames = file_bytes / frame_bytes;
    c.seconds = (rate > 0.0) ? static_cast<double>(c.frames) / rate : 0.0;
    for (const unsigned alt : {16u, 24u, 32u}) {
        if (alt == bits) {
            continue;
        }
        const std::size_t fb = static_cast<std::size_t>(alt / 8u) * channels;
        if (fb == 0 || (file_bytes % fb) != 0) {
            continue;
        }
        c.alternatives.emplace_back(alt, file_bytes / fb);
    }
    return c;
}

// "位宽/声道数疑似选错"的判据：指定频率处没有明显能量，但 2f 或 f/2 处有。
// 位宽错位时字节会重新拼接，频谱上最常见的后果就是这种"倍频/半频"搬移。
struct WidthHint {
    bool suspicious = false;
    double found_hz = 0.0;
    double fundamental_dbc = 0.0;  // 指定频率相对最强处的 dB
    double found_dbc = 0.0;
};

[[nodiscard]] inline WidthHint hint_wrong_width(const double* x, std::size_t n, double rate,
                                                double f0) {
    WidthHint h;
    if (x == nullptr || n == 0 || f0 <= 0.0 || rate <= 0.0) {
        return h;
    }
    const double at_f0 = goertzel(x, n, f0, rate);
    const double at_2f = (2.0 * f0 < rate * 0.5) ? goertzel(x, n, 2.0 * f0, rate) : 0.0;
    const double at_half = (f0 * 0.5 > 0.0) ? goertzel(x, n, f0 * 0.5, rate) : 0.0;
    const double peak = std::max(std::max(at_f0, at_2f), std::max(at_half, 1e-300));
    h.fundamental_dbc = 20.0 * std::log10(std::max(at_f0, 1e-300) / peak);
    const double d2 = 20.0 * std::log10(std::max(at_2f, 1e-300) / peak);
    const double dh = 20.0 * std::log10(std::max(at_half, 1e-300) / peak);
    if (h.fundamental_dbc < -20.0 && std::max(d2, dh) > -1.0) {
        h.suspicious = true;
        if (d2 >= dh) {
            h.found_hz = 2.0 * f0;
            h.found_dbc = d2;
        } else {
            h.found_hz = f0 * 0.5;
            h.found_dbc = dh;
        }
    }
    return h;
}

}  // namespace hrp::dsp
