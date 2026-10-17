#include <hrp/filter_design.hpp>

#include <algorithm>
#include <cmath>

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

}  // namespace hrp::dsp
