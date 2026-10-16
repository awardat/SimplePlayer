#include <hrp/fft.hpp>

#include <algorithm>
#include <cmath>

namespace hrp::dsp {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kMagFloor = 1e-300;

// 原地位反转置换
void bit_reverse_permute(std::vector<std::complex<double>>& a) {
    const std::size_t n = a.size();
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; (j & bit) != 0; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            std::swap(a[i], a[j]);
        }
    }
}

}  // namespace

bool is_power_of_two(std::size_t n) noexcept { return n != 0 && (n & (n - 1)) == 0; }

std::size_t next_power_of_two(std::size_t n) noexcept {
    std::size_t p = 1;
    while (p < n) {
        p <<= 1;
    }
    return p;
}

void fft(std::vector<std::complex<double>>& data, bool inverse) {
    const std::size_t n = data.size();
    if (n < 2 || !is_power_of_two(n)) {
        return;  // 长度非法：保持不变，让调用方的错误显形而不是被静默补零掩盖
    }
    bit_reverse_permute(data);

    // 蝶形：len 从 2 逐级翻倍到 n
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const double ang = (inverse ? 2.0 : -2.0) * kPi / static_cast<double>(len);
        const std::complex<double> wlen(std::cos(ang), std::sin(ang));
        const std::size_t half = len >> 1;
        for (std::size_t i = 0; i < n; i += len) {
            std::complex<double> w(1.0, 0.0);
            for (std::size_t k = 0; k < half; ++k) {
                const std::complex<double> u = data[i + k];
                const std::complex<double> v = data[i + k + half] * w;
                data[i + k] = u + v;
                data[i + k + half] = u - v;
                w *= wlen;
            }
        }
    }

    if (inverse) {
        const double inv = 1.0 / static_cast<double>(n);
        for (std::complex<double>& c : data) {
            c *= inv;
        }
    }
}

std::vector<double> real_spectrum_db(const std::vector<double>& x) {
    const std::size_t m = next_power_of_two(x.empty() ? 2 : x.size());
    std::vector<std::complex<double>> a(m, {0.0, 0.0});
    for (std::size_t i = 0; i < x.size(); ++i) {
        a[i] = {x[i], 0.0};
    }
    fft(a, false);
    std::vector<double> out(m / 2 + 1);
    for (std::size_t k = 0; k <= m / 2; ++k) {
        const double mag = std::abs(a[k]);
        out[k] = 20.0 * std::log10(mag > kMagFloor ? mag : kMagFloor);
    }
    return out;
}

}  // namespace hrp::dsp
