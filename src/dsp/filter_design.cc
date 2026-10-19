#include <hrp/filter_design.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace hrp::dsp {

namespace {

// 不依赖 <numbers>（标准库版本差异不值得为此冒险）
constexpr double kPi = 3.14159265358979323846;
// 幅度下限：log(0) 会变成 -inf，破坏后续比较
constexpr double kMagFloor = 1e-300;

[[nodiscard]] double sinc_pi(double x) noexcept {
    // sinc(x) = sin(pi*x)/(pi*x)，x→0 时取 1
    if (std::abs(x) < 1e-12) {
        return 1.0;
    }
    const double px = kPi * x;
    return std::sin(px) / px;
}

}  // namespace

double kaiser_beta(double attenuation_db) noexcept {
    const double a = attenuation_db;
    if (a > 50.0) {
        return 0.1102 * (a - 8.7);
    }
    if (a >= 21.0) {
        return 0.5842 * std::pow(a - 21.0, 0.4) + 0.07886 * (a - 21.0);
    }
    return 0.0;
}

double bessel_i0(double x) noexcept {
    // I0(x) = Σ_{k≥0} ((x/2)^k / k!)^2
    const double y = x * x / 4.0;
    double sum = 1.0;
    double term = 1.0;
    for (int k = 1; k < 256; ++k) {
        const double kd = static_cast<double>(k);
        term *= y / (kd * kd);
        sum += term;
        // 相对判据：大 β 时 sum 很大，用绝对阈值会提前截断
        if (term < sum * 1e-17) {
            break;
        }
    }
    return sum;
}

std::vector<double> kaiser_window(std::size_t taps, double attenuation_db) {
    std::vector<double> w(taps, 1.0);
    if (taps <= 1) {
        return w;
    }
    const double beta = kaiser_beta(attenuation_db);
    const double denom = bessel_i0(beta);
    const double half = static_cast<double>(taps - 1) / 2.0;
    for (std::size_t n = 0; n < taps; ++n) {
        const double r = (static_cast<double>(n) - half) / half;  // -1 .. 1
        double arg = 1.0 - r * r;
        if (arg < 0.0) {
            arg = 0.0;  // 端点处因浮点误差可能略小于 0
        }
        w[n] = bessel_i0(beta * std::sqrt(arg)) / denom;
    }
    return w;
}

std::vector<double> design_lowpass(std::size_t taps, double cutoff, double attenuation_db) {
    std::vector<double> h(taps, 0.0);
    if (taps == 0) {
        return h;
    }
    const std::vector<double> w = kaiser_window(taps, attenuation_db);
    const double half = static_cast<double>(taps - 1) / 2.0;
    for (std::size_t n = 0; n < taps; ++n) {
        const double t = static_cast<double>(n) - half;
        // 理想低通冲激响应：2*fc*sinc(2*fc*t)
        h[n] = 2.0 * cutoff * sinc_pi(2.0 * cutoff * t) * w[n];
    }
    // 直流增益归一化为 1：让 Σh = H(0) = 1，便于级联时不改变电平
    double sum = 0.0;
    for (const double v : h) {
        sum += v;
    }
    if (std::abs(sum) > kMagFloor) {
        const double g = 1.0 / sum;
        for (double& v : h) {
            v *= g;
        }
    }
    return h;
}

std::vector<double> design_for_ratio(std::size_t l, std::size_t m, std::size_t taps_per_phase,
                                     double attenuation_db, double passband_scale) {
    if (l == 0 || m == 0 || taps_per_phase == 0) {
        return {};
    }
    const double in_band = 0.5 / static_cast<double>(l);   // 输入带宽（折算到上采样域）
    const double out_band = 0.5 / static_cast<double>(m);  // 输出奈奎斯特（折算到上采样域）
    const double cutoff = std::min(in_band, out_band) * passband_scale;
    return design_lowpass(l * taps_per_phase, cutoff, attenuation_db);
}

double response_db(const std::vector<double>& coeffs, double freq_normalized) noexcept {
    const double w = 2.0 * kPi * freq_normalized;
    double re = 0.0;
    double im = 0.0;
    for (std::size_t n = 0; n < coeffs.size(); ++n) {
        const double phase = w * static_cast<double>(n);
        re += coeffs[n] * std::cos(phase);
        im -= coeffs[n] * std::sin(phase);
    }
    const double mag = std::sqrt(re * re + im * im);
    return 20.0 * std::log10(mag > kMagFloor ? mag : kMagFloor);
}

PolyphaseFilter PolyphaseFilter::from_prototype(const std::vector<double>& prototype,
                                               std::size_t phases) {
    PolyphaseFilter out;
    if (phases == 0 || prototype.empty() || prototype.size() % phases != 0) {
        return out;  // 空对象：phases()==0，调用方据 empty() 判断
    }
    out.phases_ = phases;
    out.taps_per_phase_ = prototype.size() / phases;
    out.prototype_length_ = prototype.size();
    out.data_.assign(prototype.size(), 0.0);
    // 重排成"每相连续"：data[p*tpp + k] = prototype[k*phases + p]
    for (std::size_t p = 0; p < phases; ++p) {
        for (std::size_t k = 0; k < out.taps_per_phase_; ++k) {
            out.data_[p * out.taps_per_phase_ + k] = prototype[k * phases + p];
        }
    }
    return out;
}

const double* PolyphaseFilter::phase(std::size_t p) const noexcept {
    if (p >= phases_) {
        return nullptr;
    }
    return data_.data() + p * taps_per_phase_;
}

std::vector<double> PolyphaseFilter::to_prototype() const {
    std::vector<double> out(prototype_length_, 0.0);
    for (std::size_t p = 0; p < phases_; ++p) {
        for (std::size_t k = 0; k < taps_per_phase_; ++k) {
            out[k * phases_ + p] = data_[p * taps_per_phase_ + k];
        }
    }
    return out;
}


// ---------------------------------------------------------------------------
// 设计验收（B4）
// ---------------------------------------------------------------------------
namespace {
// 把 double 拼成"未满足"原因里的可读项
void append_reason(std::string* out, const std::string& item) {
    if (!out->empty()) { *out += "；"; }
    *out += item;
}

std::string fmt_db(double v) {
    char buf[64] = {};
    std::snprintf(buf, sizeof(buf), "%.2f dB", v);
    return buf;
}
}  // namespace

DesignReport evaluate_design(const std::vector<double>& coeffs, double cutoff,
                             double attenuation_db, double passband_ripple_limit_db) {
    DesignReport r;
    r.passband_ripple_limit_db = passband_ripple_limit_db;
    if (coeffs.empty() || cutoff <= 0.0 || cutoff >= 0.5) {
        r.fail_reason = "系数为空或 cutoff 非法";
        return r;
    }
    const std::size_t n = coeffs.size();

    // 直流增益
    for (const double x : coeffs) { r.dc += x; }

    // 过渡带终点：从 cutoff 起扫到首次低于 -atten
    const double step = 1.0 / (static_cast<double>(n) * 4.0);
    for (double f = cutoff; f < 0.5; f += step) {
        if (response_db(coeffs, f) <= -attenuation_db) {
            r.stop_start = f;
            r.stopband_reached = true;
            break;
        }
    }
    if (r.stopband_reached) { r.transition_width = r.stop_start - cutoff; }

    // ★ 通带验收上界（B4 的核心修正）★
    // Kaiser：Δf ≈ (A − 8) / (2.285 · 2π · N)，cutoff 是过渡带**中心** ⇒ 上界 = cutoff − Δf/2。
    const double d_theory = (attenuation_db - 8.0) / (2.285 * 2.0 * kPi * static_cast<double>(n));
    double pass_edge = cutoff - d_theory / 2.0;
    // 实测到过渡带时用"对称假设"收紧（实测总是比理论可信）
    if (r.stopband_reached) {
        const double symmetric = 2.0 * cutoff - r.stop_start;
        if (symmetric < pass_edge) { pass_edge = symmetric; }
    }
    r.pass_edge = pass_edge;

    // 通带波纹：扫到 pass_edge（**不再是 0.4*cutoff**）
    if (pass_edge > 0.0) {
        const int kSteps = 512;
        for (int i = 0; i <= kSteps; ++i) {
            const double f = pass_edge * static_cast<double>(i) / static_cast<double>(kSteps);
            const double db = response_db(coeffs, f);
            if (std::abs(db) > r.passband_ripple_db) { r.passband_ripple_db = std::abs(db); }
        }
    }

    // 阻带最差点
    const double scan_from = r.stopband_reached ? r.stop_start : (1.5 * cutoff);
    if (scan_from < 0.5) {
        for (double f = scan_from; f <= 0.5; f += (0.5 - scan_from) / 2000.0) {
            const double db = response_db(coeffs, f);
            if (db > r.worst_stop_db) { r.worst_stop_db = db; r.worst_stop_at = f; }
        }
    }

    r.group_delay = static_cast<double>(n - 1) / 2.0;

    // ---- 判定：四项全过才算通过，未过则逐项说明 ----
    std::string why;
    if (std::abs(r.dc - 1.0) >= 1e-9) { append_reason(&why, "直流增益 ≠ 1（" + fmt_db(20.0 * std::log10(std::abs(r.dc))) + "）"); }
    if (pass_edge <= 0.0) {
        append_reason(&why, "过渡带宽度覆盖了整个通带（pass_edge ≤ 0）⇒ 该参数组合无可用通带");
    } else if (r.passband_ripple_db > passband_ripple_limit_db) {
        append_reason(&why, "通带波纹 " + fmt_db(r.passband_ripple_db) + " 超过上限 " +
                                fmt_db(passband_ripple_limit_db) + "（扫描 0.." + [&] {
                                    char b[64] = {};
                                    std::snprintf(b, sizeof(b), "%.4f", pass_edge);
                                    return std::string(b);
                                }() + "）");
    }
    if (!r.stopband_reached) {
        append_reason(&why, "阻带在 0..0.5 内未达到 " + fmt_db(-attenuation_db));
    } else if (r.worst_stop_db > -attenuation_db) {
        append_reason(&why, "阻带最差 " + fmt_db(r.worst_stop_db) + " 高于目标 " + fmt_db(-attenuation_db));
    }
    r.pass = why.empty();
    r.fail_reason = why;
    return r;
}


std::vector<double> inject_passband_dip(const std::vector<double>& coeffs, double depth_db,
                                        double freq_normalized) {
    if (coeffs.empty() || depth_db >= 0.0 || freq_normalized <= 0.0 || freq_normalized >= 0.5) {
        return coeffs;
    }
    const double theta = 2.0 * kPi * freq_normalized;
    const auto depth_of = [theta](double a) {
        const double re = (1.0 - a) * (1.0 - a) * std::cos(theta);
        const double im = (1.0 - a * a) * std::sin(theta);
        const double mag = std::sqrt(re * re + im * im);
        const double dc_gain = 1.0 - 2.0 * a * std::cos(theta) + a * a;
        return 20.0 * std::log10(mag / std::abs(dc_gain));
    };
    double lo = 0.0;
    double hi = 0.999;
    for (int i = 0; i < 60; ++i) {
        const double mid = 0.5 * (lo + hi);
        if (depth_of(mid) > depth_db) { lo = mid; } else { hi = mid; }
    }
    const double a = 0.5 * (lo + hi);
    const double g1 = -2.0 * a * std::cos(theta);
    const double g2 = a * a;
    std::vector<double> out(coeffs.size() + 2, 0.0);
    for (std::size_t i = 0; i < coeffs.size(); ++i) {
        out[i] += coeffs[i];
        out[i + 1] += coeffs[i] * g1;
        out[i + 2] += coeffs[i] * g2;
    }
    double s = 0.0;
    for (const double x : out) { s += x; }
    if (s == 0.0) { return coeffs; }
    for (double& x : out) { x /= s; }
    return out;
}

}  // namespace hrp::dsp
