// FFT 测试
//
// 对照物是**朴素 DFT**（独立实现），而不是另一个 FFT —— 否则约定错误会被自洽地掩盖。

#include "test_framework.hpp"

#include <cmath>
#include <complex>
#include <cstddef>
#include <vector>

#include <hrp/fft.hpp>

namespace {

constexpr double kPi = 3.14159265358979323846;

[[nodiscard]] std::vector<std::complex<double>> naive_dft(const std::vector<double>& x) {
    const std::size_t n = x.size();
    std::vector<std::complex<double>> out(n);
    for (std::size_t k = 0; k < n; ++k) {
        std::complex<double> s(0.0, 0.0);
        for (std::size_t i = 0; i < n; ++i) {
            const double ang = -2.0 * kPi * static_cast<double>(k) * static_cast<double>(i) /
                               static_cast<double>(n);
            s += x[i] * std::complex<double>(std::cos(ang), std::sin(ang));
        }
        out[k] = s;
    }
    return out;
}

[[nodiscard]] std::vector<double> pseudo_random(std::size_t n) {
    // 固定序列，避免测试非确定
    std::vector<double> v(n);
    unsigned state = 12345u;
    for (std::size_t i = 0; i < n; ++i) {
        state = state * 1664525u + 1013904223u;
        v[i] = (static_cast<double>(state >> 8) / 8388608.0) - 1.0;
    }
    return v;
}

}  // namespace

HRP_TEST(fft_helpers_power_of_two) {
    HRP_CHECK_EQ(hrp::dsp::is_power_of_two(0), false);
    HRP_CHECK_EQ(hrp::dsp::is_power_of_two(1), true);
    HRP_CHECK_EQ(hrp::dsp::is_power_of_two(2), true);
    HRP_CHECK_EQ(hrp::dsp::is_power_of_two(3), false);
    HRP_CHECK_EQ(hrp::dsp::is_power_of_two(1024), true);
    HRP_CHECK_EQ(hrp::dsp::is_power_of_two(1023), false);
    HRP_CHECK_EQ(hrp::dsp::next_power_of_two(0) == 1, true);
    HRP_CHECK_EQ(hrp::dsp::next_power_of_two(1) == 1, true);
    HRP_CHECK_EQ(hrp::dsp::next_power_of_two(5) == 8, true);
    HRP_CHECK_EQ(hrp::dsp::next_power_of_two(1024) == 1024, true);
    HRP_CHECK_EQ(hrp::dsp::next_power_of_two(1025) == 2048, true);
}

HRP_TEST(fft_matches_naive_dft) {
    const std::vector<double> x = pseudo_random(64);
    const std::vector<std::complex<double>> ref = naive_dft(x);
    std::vector<std::complex<double>> got(64);
    for (std::size_t i = 0; i < 64; ++i) {
        got[i] = {x[i], 0.0};
    }
    hrp::dsp::fft(got, false);
    double worst = 0.0;
    for (std::size_t k = 0; k < 64; ++k) {
        worst = std::max(worst, std::abs(got[k] - ref[k]));
    }
    // 量级约 sqrt(64)*1 = 8，绝对误差 1e-10 相当于相对 1e-11
    HRP_CHECK_EQ(worst < 1e-10, true);
}

HRP_TEST(fft_inverse_roundtrip_and_parseval) {
    const std::vector<double> x = pseudo_random(128);
    std::vector<std::complex<double>> a(128);
    for (std::size_t i = 0; i < 128; ++i) {
        a[i] = {x[i], 0.0};
    }
    hrp::dsp::fft(a, false);

    // Parseval：Σ|x|² = (1/N)Σ|X|²
    double e_time = 0.0;
    for (const double v : x) {
        e_time += v * v;
    }
    double e_freq = 0.0;
    for (const std::complex<double>& c : a) {
        e_freq += std::norm(c);
    }
    HRP_CHECK_EQ(std::abs(e_time - e_freq / 128.0) < 1e-9 * (e_time + 1.0), true);

    hrp::dsp::fft(a, true);
    double worst = 0.0;
    for (std::size_t i = 0; i < 128; ++i) {
        worst = std::max(worst, std::abs(a[i].real() - x[i]));
        worst = std::max(worst, std::abs(a[i].imag()));
    }
    HRP_CHECK_EQ(worst < 1e-12, true);
}

HRP_TEST(fft_leaves_non_power_of_two_untouched) {
    // 长度非法时保持不变（不静默补零），让调用方的错误显形
    std::vector<std::complex<double>> a(6, {1.0, 2.0});
    hrp::dsp::fft(a, false);
    bool unchanged = true;
    for (const std::complex<double>& c : a) {
        if (c != std::complex<double>(1.0, 2.0)) {
            unchanged = false;
        }
    }
    HRP_CHECK_EQ(unchanged, true);
    // 长度 1 也保持不变
    std::vector<std::complex<double>> b(1, {3.0, 4.0});
    hrp::dsp::fft(b, false);
    HRP_CHECK_EQ(b[0] == std::complex<double>(3.0, 4.0), true);
}

HRP_TEST(real_spectrum_impulse_and_sine) {
    // 单位冲激：全频段 0 dB
    std::vector<double> delta(64, 0.0);
    delta[0] = 1.0;
    const std::vector<double> sp = hrp::dsp::real_spectrum_db(delta);
    HRP_CHECK_EQ(sp.size() == 33, true);
    bool flat = true;
    for (const double db : sp) {
        if (std::abs(db) > 1e-12) {
            flat = false;
        }
    }
    HRP_CHECK_EQ(flat, true);

    // 单频正弦（整数 bin k=8）：峰值应出现在 k=8，幅度 0 dB
    const std::size_t n = 64;
    std::vector<double> s(n);
    for (std::size_t i = 0; i < n; ++i) {
        s[i] = std::sin(2.0 * kPi * 8.0 * static_cast<double>(i) / static_cast<double>(n));
    }
    const std::vector<double> sp2 = hrp::dsp::real_spectrum_db(s);
    std::size_t peak = 0;
    for (std::size_t k = 1; k < sp2.size(); ++k) {
        if (sp2[k] > sp2[peak]) {
            peak = k;
        }
    }
    HRP_CHECK_EQ(peak == 8, true);
    // 正弦幅度 1 -> 单边谱峰值约 30.103 dB（幅值 2 的一半）
    HRP_CHECK_EQ(std::abs(sp2[8] - 20.0 * std::log10(32.0)) < 1e-9, true);
}
