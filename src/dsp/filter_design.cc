#include <hrp/filter_design.hpp>

#include <hrp/fft.hpp>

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

std::vector<double> minimum_phase(const std::vector<double>& coeffs) {
    const std::size_t n = coeffs.size();
    if (n < 3) {
        return coeffs;
    }
    // 补零到 2n 以上：倒谱法要求频域取样足够密，否则折叠段会混叠
    const std::size_t m = next_power_of_two(4 * n);  // 取样更密：折叠段混叠更小
    std::vector<std::complex<double>> a(m, {0.0, 0.0});
    double peak = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        a[i] = {coeffs[i], 0.0};
        peak = std::max(peak, std::abs(coeffs[i]));
    }
    if (!(peak > 1e-300)) {
        return coeffs;  // 全零输入：无定义，原样返回
    }
    fft(a, false);
    // 幅度下限取峰值的 1e-30（约 -600 dB）：只影响真正的零点，
    // 不会抬升实际阻带（实际设计做到 -200 dB 已属极端）。
    const double floor_mag = peak * 1e-30;
    std::vector<std::complex<double>> c(m);
    for (std::size_t k = 0; k < m; ++k) {
        const double mag = std::abs(a[k]);
        c[k] = {std::log(mag > floor_mag ? mag : floor_mag), 0.0};
    }
    fft(c, true);  // -> 实倒谱（虚部约为 0）

    // 折叠：c_min[0]=c[0]；1..M/2-1 加倍；M/2 保留；其余置零
    std::vector<std::complex<double>> cm(m, {0.0, 0.0});
    cm[0] = {c[0].real(), 0.0};
    for (std::size_t k = 1; k < m / 2; ++k) {
        cm[k] = {2.0 * c[k].real(), 0.0};
    }
    cm[m / 2] = {c[m / 2].real(), 0.0};

    fft(cm, false);  // -> 最小相位对数谱
    for (std::complex<double>& v : cm) {
        v = std::exp(v);
    }
    fft(cm, true);  // -> 最小相位冲激响应（前 n 个样本即因果部分）

    std::vector<double> out(n, 0.0);
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = cm[i].real();
    }
    // 直流增益对齐：截断会损失一点能量，按总和对齐保证电平不变
    double s0 = 0.0;
    double s1 = 0.0;
    for (const double v : coeffs) {
        s0 += v;
    }
    for (const double v : out) {
        s1 += v;
    }
    if (std::abs(s1) > 1e-300) {
        const double g = s0 / s1;
        for (double& v : out) {
            v *= g;
        }
    }
    return out;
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

std::vector<double> design_fir_from_magnitude(const MagnitudeDbFn& magnitude_db, std::size_t taps,
                                              double window_attenuation_db) {
    // 只支持奇数抽头：Type I 线性相位（(taps-1)/2 为整数群延迟）。
    // 偶数抽头会得到半样本延迟（Type II），那是另一套相位项 —— 宁可不做，也不悄悄换个东西。
    if (taps < 3 || (taps % 2) == 0 || !magnitude_db) {
        return {};
    }
    // 频域采样长度取 >= 4*taps：让冲激响应的时域支撑远小于窗口长度，
    // 于是"取前 taps 点"不会切掉有效能量（也避免循环卷积的环绕）。
    const std::size_t m = next_power_of_two(std::max<std::size_t>(4u * taps, 64u));
    const double delay = static_cast<double>(taps - 1) / 2.0;  // 整数
    std::vector<std::complex<double>> x(m);
    for (std::size_t k = 0; k < m; ++k) {
        // |H(-f)| = |H(f)|：k > m/2 时取镜像，得到实系数
        const std::size_t kk = (k <= m / 2) ? k : (m - k);
        const double f = static_cast<double>(kk) / static_cast<double>(m);  // 0..0.5
        const double mag = std::pow(10.0, magnitude_db(f) / 20.0);
        // 线性相位：延迟 (taps-1)/2 个样本
        const double phase =
            -2.0 * kPi * static_cast<double>(k) * delay / static_cast<double>(m);
        x[k] = std::complex<double>(mag * std::cos(phase), mag * std::sin(phase));
    }
    fft(x, true);  // 逆变换（内部除以 m）
    const std::vector<double> w = (window_attenuation_db > 0.0)
                                      ? kaiser_window(taps, window_attenuation_db)
                                      : std::vector<double>(taps, 1.0);
    std::vector<double> h(taps, 0.0);
    for (std::size_t n = 0; n < taps; ++n) {
        h[n] = x[n].real() * w[n];
    }
    // 按目标在直流处的值对齐（见头文件的两条约定之一）
    double sum = 0.0;
    for (const double v : h) {
        sum += v;
    }
    const double want = std::pow(10.0, magnitude_db(0.0) / 20.0);
    if (std::abs(sum) > 1e-30) {
        const double g = want / sum;
        for (double& v : h) {
            v *= g;
        }
    }
    return h;
}

}  // namespace hrp::dsp
