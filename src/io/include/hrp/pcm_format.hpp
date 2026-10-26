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

// ★ 能不能把这个格式**逐位**送进设备（2026-10-26 审核 C3）★
//   存在的理由：量化器（wasapi_pcm.cc 的 write_interleaved）用 `bps = bits/8` 定位每个样本，
//   而各分支实际写入的字节数必须与 bps 一致。历史缺陷：
//     · `bits == 8` ⇒ bps=1 却写 4 字节 ⇒ **堆越界**（每个样本盖掉后面 3 个）；
//     · `bits == 64` ⇒ bps=8 却只写 4 字节 ⇒ 后 4 字节留旧内容；
//     · `is_float` ⇒ 32 位浮点被静默四舍五入成 int32（违反"要么等于源格式，要么明确失败"）。
//   现在这颗函数是**唯一判据**：白名单通过才允许量化，否则调用方必须明确失败。
//   ★ 这是纯函数、平台无关、有单测（tests/test_pcm_format.cpp）⇒ 不会只靠注释活着。
[[nodiscard]] constexpr bool interleave_format_supported(unsigned bits, bool is_float,
                                                         unsigned valid_bits) noexcept {
    if (is_float) { return false; }                       // 不做浮点→整数
    if (bits != 16u && bits != 24u && bits != 32u) { return false; }
    if (bits == 32u && valid_bits != 0u && valid_bits != 24u && valid_bits != 32u) {
        return false;
    }
    if (bits != 32u && valid_bits != 0u && valid_bits != bits) { return false; }
    return true;
}
// ★ DoP 载体必须 ≥24 位有效（2026-10-26 审核 C7）★
//
// DoP 的字是"标记(8 位) + DSD 载荷(16 位)" = **24 位**。若协商结果只有 16 位容器，
// 量化会把标记和载荷一起压坏 —— 设备要么掉出 DoP 锁（出噪声），要么干脆不认。
// 这个判断以前只写在文档和 `evaluate_dsd_carriers()` 里，**播放路径没有执行**。
// 现在做成纯函数：DoP 协商完成后必须过这一关，不过就**明确失败**（绝不静默降位）。
[[nodiscard]] constexpr bool dop_carrier_ok(unsigned bits, unsigned valid_bits,
                                            bool is_float) noexcept {
    if (is_float) { return false; }
    const unsigned eff = (valid_bits == 0u) ? bits : valid_bits;   // 0 = 与容器相同
    return bits >= 24u && eff >= 24u;
}
}  // namespace hrp::io
