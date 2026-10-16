#pragma once

// ============================================================================
// PCM 样本量化：double -> 设备整数样本
// ============================================================================
// 为什么单独抽出来：这条规则**曾经咬过人**，而当时它在 `write_interleaved`
// 内部（io 层的文件级函数），测试**够不着** —— 只能靠实机听感发现。
// 原注释记着那次事故：
//   "24 位有效 / 32 位容器：必须按标准**左对齐**，低 8 位为 0。
//    直接写满 32 位不符合 wValidBitsPerSample 的约定；驱动若严格按有效位解释，
//    那些位就成了噪声 —— 听感像失真，而且流层指标（时长/欠载/单位/无削波）全都正常，抓不到。"
// 抽成纯函数之后，这条约定就能被单测钉住（tests/test_pcm_format.cpp）。
//
// 规则（与解码端一致，因而**可逆**）：
//   v = llround(clamp(x, −1, 1) · 2^(eff−1))，再钳到 [−2^(eff−1), 2^(eff−1)−1]
//   其中 eff = (valid_bits == 0 或 >= bits) ? bits : valid_bits
//   eff < bits 时再**左对齐**（左移 bits−eff 位），低 (bits−eff) 位保持 0。
//
// 返回值是**容器宽度**里的整数值（-1.0 映射到 −2^(eff−1) 左对齐后的值），
// 调用方按容器宽度写内存（2/3/4 字节，小端）。

#include <cmath>
#include <cstdint>

namespace hrp::io {

[[nodiscard]] inline std::int64_t quantize_sample(double x, unsigned bits,
                                                  unsigned valid_bits = 0) noexcept {
    if (bits == 0 || bits > 32) {
        return 0;  // 非法宽度：返回 0（静音）而不是让移位未定义
    }
    const double c = (x < -1.0) ? -1.0 : ((x > 1.0) ? 1.0 : x);
    const unsigned eff = (valid_bits == 0u || valid_bits >= bits) ? bits : valid_bits;
    const std::int64_t half = static_cast<std::int64_t>(1) << (eff - 1u);  // 2^(eff-1)
    std::int64_t v = static_cast<std::int64_t>(std::llround(c * static_cast<double>(half)));
    if (v < -half) {
        v = -half;
    } else if (v > half - 1) {
        v = half - 1;
    }
    if (eff < bits) {
        v <<= (bits - eff);  // 左对齐：低 (bits-eff) 位为 0
    }
    return v;
}

// 反量化（把设备整数还原成 [-1,1) 的 double）。用于自检与测量：
// 它与 quantize_sample 构成"可逆缩放"这一条约定。
[[nodiscard]] inline double dequantize_sample(std::int64_t v, unsigned bits,
                                              unsigned valid_bits = 0) noexcept {
    if (bits == 0 || bits > 32) {
        return 0.0;
    }
    const unsigned eff = (valid_bits == 0u || valid_bits >= bits) ? bits : valid_bits;
    if (eff < bits) {
        v >>= (bits - eff);  // 去掉左对齐的填充位
    }
    const std::int64_t half = static_cast<std::int64_t>(1) << (eff - 1u);
    return static_cast<double>(v) / static_cast<double>(half);
}

// 一个 LSB 对应的幅度（用于把"量化噪声底"换算成 dB）
[[nodiscard]] inline double lsb_amplitude(unsigned bits, unsigned valid_bits = 0) noexcept {
    if (bits == 0 || bits > 32) {
        return 0.0;
    }
    const unsigned eff = (valid_bits == 0u || valid_bits >= bits) ? bits : valid_bits;
    return 1.0 / static_cast<double>(static_cast<std::int64_t>(1) << (eff - 1u));
}

}  // namespace hrp::io
