#pragma once

// ============================================================================
// DoP（DSD over PCM）打包 —— M4 的 U4：把 1 位流塞进 24 位 PCM 帧
// ============================================================================
// ## 为什么先做这一层（不需要设备）
// 计划 §8.3 D-4② 的结论：**DoP 走的是现有 PCM 通路**，难点在"打包与标记"，不在协商。
// 而打包是**纯数字运算** ⇒ 可以先用"打包 → 解包 → 逐位比对"这个**真位精确**判据钉死，
// 再谈送进设备。Q-4 的判据原文就是"解出我们自己输出的 DoP 流 ⇒ 应能逐位还原成原始 DSD"。
//
// ## DoP 的帧格式（DoP 规范，1.0）
//   · 载体是 **24 位 PCM**；每个 24 位字 = **16 位 DSD 数据（高位）** + **8 位标记（低 8 位）**
//   · 标记**逐帧交替** `0x05` / `0xFA` —— 接收方靠这个交替序列锁定"这是 DoP，不是普通 PCM"
//     （交替一旦断掉，接收方就会把它当 PCM 播 ⇒ 听感是噪声；这就是 D-4② 说的"标记位是难点"）
//   · DoP64 的载体率 = 2.8224 MHz / 16 = **176.4 kHz** ✓（与计划 §8.6.9 的"中间率 = DSD率/16"同一条）
//
// ## 位序（D-1 的现场）
//   · **DSF 文件是 LSB-first**（每个字节的 bit0 是时间上最早的样本）
//   · **DoP 的 16 位载荷是 MSB-first**（载荷的最高位是时间上最早的样本）
//   ⇒ 从 DSF 到 DoP **必须逐字节反转**，否则整条流的时间顺序被打乱、而且**不报错**
//     ⇒ 本头文件提供 `dsf_reverse_bits()`，并且判据里专门有一条"反转两次回到原样"+"不反转必须对不上"。
//
// ## 判据（tests/test_dop_pack.cpp，有牙）
//   · 打包→解包 → **逐字节等于输入**（Q-4 的"逐位还原"）
//   · 标记必须**逐帧交替** 0x05/0xFA（解析时校验，断掉就报错）
//   · 牙：把标记写成固定 0x05 ⇒ 校验必须失败；把位序反转漏掉 ⇒ 还原必须对不上

#include <cstddef>
#include <cstdint>

namespace hrp::io {

// DoP 的 8 位标记（交替）
inline constexpr std::uint8_t kDopMarkerA = 0x05;
inline constexpr std::uint8_t kDopMarkerB = 0xFA;

// 每个 DoP 帧携带的 1 位样本数
inline constexpr std::size_t kDopBitsPerFrame = 16;

// 帧 index 的标记：偶数帧 A、奇数帧 B（规范要求的交替）
[[nodiscard]] inline std::uint8_t dop_marker_for(std::size_t frame_index) noexcept {
    return (frame_index % 2u == 0u) ? kDopMarkerA : kDopMarkerB;
}

// DSF 的 LSB-first → DoP 的 MSB-first：逐字节反转（D-1）
inline void dsf_reverse_bits(std::uint8_t* data, std::size_t bytes) noexcept {
    for (std::size_t i = 0; i < bytes; ++i) {
        const std::uint8_t v = data[i];
        data[i] = static_cast<std::uint8_t>(((v & 0x01u) << 7) | ((v & 0x02u) << 5) |
                                            ((v & 0x04u) << 3) | ((v & 0x08u) << 1) |
                                            ((v & 0x10u) >> 1) | ((v & 0x20u) >> 3) |
                                            ((v & 0x40u) >> 5) | ((v & 0x80u) >> 7));
    }
}

// 打包：输入 = 每通道的 1 位流（**MSB-first，时间顺序**：第 0 个样本在 bit7），
//       每帧消耗 2 字节/通道（16 个 1 位样本）；输出 = 每通道的 24 位字（低 8 位是标记）。
// words24 的布局：每通道连续，每帧 3 字节（小端 24 位：低位在前）。
// 返回实际打包的帧数（= min(请求帧数, 输入够的帧数)）。
//
// ★ `first_frame`：这条流的**全局帧序号**（2026-10-21 加）★
//   标记必须**整条流连续交替**（0x05/0xFA/0x05…）。若每次调用都从 0 起算，
//   只要某次打包的帧数是**奇数**，下一次就会连着出现两个 0x05 ⇒ 接收端失去锁 ⇒ 噪声。
//   调用方把自己的累计帧数传进来即可（盘上/预填/收尾排空共用同一个相位）。
[[nodiscard]] inline std::size_t dop_pack_at(const std::uint8_t* const* bits_in,
                                             std::size_t bytes_per_channel_per_channel,
                                             std::size_t frames, unsigned channels,
                                             std::uint8_t* const* words24_out,
                                             std::size_t first_frame) noexcept {
    const std::size_t can = bytes_per_channel_per_channel / 2u;
    const std::size_t n = (frames < can) ? frames : can;
    for (std::size_t f = 0; f < n; ++f) {
        const std::uint8_t marker = dop_marker_for(first_frame + f);
        for (unsigned c = 0; c < channels; ++c) {
            const std::uint8_t hi = bits_in[c][f * 2u];       // 时间上较早的 8 个样本
            const std::uint8_t lo = bits_in[c][f * 2u + 1u];  // 较晚的 8 个
            // 24 位字 = [hi lo] << 8 | marker ⇒ 写小端 3 字节
            std::uint8_t* w = words24_out[c] + f * 3u;
            w[0] = marker;     // 低 8 位
            w[1] = lo;         // 中间 8 位
            w[2] = hi;         // 高 8 位（时间上最早的样本在这一字节的 bit7）
        }
    }
    return n;
}

[[nodiscard]] inline std::size_t dop_pack(const std::uint8_t* const* bits_in,
                                          std::size_t bytes_per_channel_per_channel,
                                          std::size_t frames, unsigned channels,
                                          std::uint8_t* const* words24_out) noexcept {
    return dop_pack_at(bits_in, bytes_per_channel_per_channel, frames, channels, words24_out, 0);
}

// 解包（Q-4 的判据用）：校验标记交替，并把 16 位载荷还原成 MSB-first 的 1 位流。
// 返回 false = 标记序列不对（不是合法的 DoP 流）或参数非法。
[[nodiscard]] inline bool dop_unpack(const std::uint8_t* const* words24, std::size_t frames,
                                     unsigned channels, std::uint8_t* const* bits_out,
                                     std::size_t bytes_per_channel_out) noexcept {
    if (bytes_per_channel_out < frames * 2u) { return false; }
    for (std::size_t f = 0; f < frames; ++f) {
        const std::uint8_t want = dop_marker_for(f);
        for (unsigned c = 0; c < channels; ++c) {
            const std::uint8_t* w = words24[c] + f * 3u;
            if (w[0] != want) { return false; }   // 标记断了 ⇒ 不是 DoP
            bits_out[c][f * 2u] = w[2];
            bits_out[c][f * 2u + 1u] = w[1];
        }
    }
    return true;
}

}  // namespace hrp::io
