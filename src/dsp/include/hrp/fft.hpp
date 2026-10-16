#pragma once

// ============================================================================
// 基-2 FFT（迭代式，double）
// ============================================================================
// 为什么需要它：
//   · **最小相位化**（倒谱法）必须在频域取对数幅度谱 —— 这是本模块的直接动因；
//   · 后续的 overlap-add 卷积、LUFS 响度计（K 加权 + 门限）也都要频域变换。
// 自己写一个经过校验的小实现，避免为几个函数引入外部依赖，
// 也便于把"哪种排序/缩放约定"写死在测试里（外部库的约定差异是常见坑源）。
//
// 约定（务必记住）：
//   · `inverse=false` 正变换，核为 e^{-i2πkn/N}；
//   · `inverse=true`  逆变换，核为 e^{+i2πkn/N}，**并除以 N**（真正的逆）；
//   · 长度必须是 2 的幂；非 2 的幂时本函数**不做任何事**（返回不变），
//     由调用方用 `next_power_of_two` 补齐 —— 静默补零会掩盖调用方的长度错误。

#include <complex>
#include <cstddef>
#include <vector>

namespace hrp::dsp {

[[nodiscard]] bool is_power_of_two(std::size_t n) noexcept;
// 返回 >= n 的最小 2 的幂；n==0 时返回 1
[[nodiscard]] std::size_t next_power_of_two(std::size_t n) noexcept;

// 就地变换。data.size() 必须是 2 的幂且 >= 2，否则保持不变。
void fft(std::vector<std::complex<double>>& data, bool inverse);

// 实序列的单边幅度谱（dB），长度 = M/2+1，M = next_power_of_two(n)。
// 输入零填充到 M。用于快速查看频响；精确单点取值请用 filter_design 的 response_db。`n// **不做归一化**：单位冲激得到全频 0 dB，便于直接把结果当频响读。
[[nodiscard]] std::vector<double> real_spectrum_db(const std::vector<double>& x);

}  // namespace hrp::dsp
