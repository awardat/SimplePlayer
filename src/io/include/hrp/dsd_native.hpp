#pragma once

// ============================================================================
// native DSD 的字节映射（M4-U3 的纯函数部分）
// ============================================================================
// ASIO 的 DSD 载体（计划 §8.3 D-1）：`ASIOSTDSDInt8LSB1` = **32**、`ASIOSTDSDInt8MSB1` = **33**、
// `ASIOSTDSDInt8NER8` = **40**。三种都是"**每字节 8 个 1 位样本**"，区别只在**字节内位序**：
//   · 32 / LSB1：字节的 bit0 是时间上最早的样本  ⇒ **与 DSF 文件里的位序相同** ⇒ 原样送
//   · 33 / MSB1：字节的 bit7 是时间上最早的样本  ⇒ 必须**逐字节反转**（D-1 说的就是这条）
//   · 40 / NER8：语义不属于 LSB1/MSB1 两类 ⇒ **本函数拒绝**（不猜 ✗，明确失败 ✓）
//
// ## 为什么这条必须单独成函数并单测
// 送错位序的后果是：**驱动不报错、欠载计数为 0、听感是噪声**（D-2 同族）⇒ 只能靠判据。
// 判据 = 金标准字节（0x01 ↔ 0x80）+ 环回（映射两次回到原样）+ 类型 40 必须明确失败。
//
// ## 与 DoP 的关系
// DoP 是"折进 24 位 PCM"（见 `dop.hpp`，走现有 PCM 通路）；native 是"直接按 DSD 载体送"。
// 两条路的**上游相同**（都从 DSF 的 LSB-first 字节出发），只是后续封装不同：
//   · DoP   ：LSB-first → 反转成 MSB-first → 每 16 个样本装一个 24 位字（+ 标记）
//   · native：LSB-first → 按载体类型决定要不要反转 → 直接按字节送

#include <cstddef>
#include <cstdint>
#include <string>

namespace hrp::io {

enum class NativeDsdOrder {
    LsbFirst,   // ASIO 32：与 DSF 相同，原样送
    MsbFirst,   // ASIO 33：逐字节反转
    Unsupported // ASIO 40 / 未知：明确失败
};

// ASIO 采样类型（数值）→ native 字节序。数值约定见计划 §8.3 D-1。
[[nodiscard]] inline NativeDsdOrder native_dsd_order_for(long asio_sample_type) noexcept {
    switch (asio_sample_type) {
        case 32: return NativeDsdOrder::LsbFirst;    // ASIOSTDSDInt8LSB1
        case 33: return NativeDsdOrder::MsbFirst;    // ASIOSTDSDInt8MSB1
        default: return NativeDsdOrder::Unsupported; // 含 40（NER8）与一切非 DSD 类型
    }
}

[[nodiscard]] inline const char* native_dsd_order_name(NativeDsdOrder o) noexcept {
    switch (o) {
        case NativeDsdOrder::LsbFirst: return "LSB-first（ASIOSTDSDInt8LSB1 = 32）";
        case NativeDsdOrder::MsbFirst: return "MSB-first（ASIOSTDSDInt8MSB1 = 33，需逐字节反转）";
        default: return "不支持（含 ASIOSTDSDInt8NER8 = 40：语义不属于 LSB1/MSB1 ⇒ 明确拒绝）";
    }
}

// 把 DSF 的字节映射成 native DSD 载体字节。
//   src/dst 可以是同一块内存（原地映射 ✓）；bytes 是**每通道**的字节数。
// 返回 false = 该类型不支持（dst 不动）。
[[nodiscard]] inline bool native_dsd_map(long asio_sample_type, const std::uint8_t* src,
                                         std::uint8_t* dst, std::size_t bytes) noexcept {
    if (src == nullptr || dst == nullptr) { return false; }
    switch (native_dsd_order_for(asio_sample_type)) {
        case NativeDsdOrder::LsbFirst:
            if (dst != src) {
                for (std::size_t i = 0; i < bytes; ++i) { dst[i] = src[i]; }
            }
            return true;
        case NativeDsdOrder::MsbFirst:
            for (std::size_t i = 0; i < bytes; ++i) {
                const std::uint8_t v = src[i];
                dst[i] = static_cast<std::uint8_t>(((v & 0x01u) << 7) | ((v & 0x02u) << 5) |
                                                   ((v & 0x04u) << 3) | ((v & 0x08u) << 1) |
                                                   ((v & 0x10u) >> 1) | ((v & 0x20u) >> 3) |
                                                   ((v & 0x40u) >> 5) | ((v & 0x80u) >> 7));
            }
            return true;
        default:
            return false;   // 明确失败，不猜
    }
}

// ★ 一次 pull 之后，把 DSF 字节变成"驱动要的字节"（2026-10-26 审核 C2）★
//
// 为什么必须在**库层**做：驱动采样类型（32/33/40）要等 `start()` 之后才读得到，
//   而播放器在 pull 里已经把那块字节交出去了。以前两个播放器都在入口**无条件反转**
//   （"类型 33"是写死的）：
//     · 本机（MUSILAND）确实返回 33 ⇒ 恰好正确，所以一直没暴露；
//     · 若设备返回 **32**（LSB-first，与 DSF 相同）⇒ 被多反转一次 ⇒ 位序镜像的 DSD，
//       驱动不报错、欠载为 0，听感是**噪声**；
//     · 若返回 **40**（NER8）⇒ `is_dsd` 为真，被当成 DSD 收下，然后按 33 反转 ⇒ 同样错。
//   规则只写在这一处，播放器不再自己动手（`tests/test_dsd_native.cpp` 钉住三种类型）。
//
// `dst` = 每通道指针；`bytes` = **每通道**字节数（就是 pull 的返回值 got）。
// 返回 false ⇒ 该类型不支持，调用方必须**明确失败**（不许把未映射的字节交给设备）。
[[nodiscard]] inline bool dsd_native_ready(long asio_sample_type, std::uint8_t* const* dst,
                                           unsigned channels, std::size_t bytes) noexcept {
    if (dst == nullptr || channels == 0) { return false; }
    if (native_dsd_order_for(asio_sample_type) == NativeDsdOrder::Unsupported) { return false; }
    for (unsigned c = 0; c < channels; ++c) {
        if (dst[c] == nullptr) { return false; }
        // 原地映射（32 = 原样、33 = 逐字节反转）
        if (!native_dsd_map(asio_sample_type, dst[c], dst[c], bytes)) { return false; }
    }
    return true;
}
// ---- D-2 的独立判据：`bufferSize` 的单位是"DSD 样本"还是"字节" ----
//
// 旧仓库的教训：这个错误**不会表现为欠载**（欠载计数永远是 0），听感却是明显失真 ✗。
// 判据：用驱动的样本时钟（ASIOGetSamplePosition 的 samplePosition）÷ 我们写入的**帧数**
//   · ≈ 1  ⇒ 单位一致 ✓
//   · ≈ 8  ⇒ 我们只写了 1/8（把"DSD 样本"当成了"字节"）✗
[[nodiscard]] inline double driver_vs_written_ratio(std::uint64_t driver_samples,
                                                    std::uint64_t written_frames) noexcept {
    if (written_frames == 0) { return 0.0; }
    return static_cast<double>(driver_samples) / static_cast<double>(written_frames);
}

// 判定口径（写死在这里，避免每个调用方各写一套）
[[nodiscard]] inline const char* judge_buffer_unit(double ratio) noexcept {
    if (ratio > 0.75 && ratio < 1.25) { return "一致（驱动样本 ≈ 写入帧数）"; }
    if (ratio > 6.0 && ratio < 10.0) { return "★ 差 8 倍：把 DSD 样本当成了字节 ✗"; }
    if (ratio <= 0.0) { return "无法判定（写入 0 帧）"; }
    return "比例既不是 1 也不是 8 ⇒ 需要人工看";
}

}  // namespace hrp::io
