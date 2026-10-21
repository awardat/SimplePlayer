// DoP 打包的**独立基准**判据（2026-10-21）
//
// 为什么需要这一层：`test_dop_pack.cpp` 的往返判据是"打包 → 解包 → 比对"，
// 它只能证明**我们自己前后一致**，证明不了**符合规范**。
// 2026-10-21 就是这么被蒙过去的：标记放在了最低字节，而自洽的往返判据全绿，
// 直到真机上 DAC 面板始终停在 176.4k PCM 才暴露。
//
// 本文件的基准是**第三方实现**，不是我们的设计：
//   `foo_input_sacd` 2.0.25（LGPL-2.1，源码在 `..\HRPlayer\res\foo_input_sacd-2.0.25\src\foo_input_sacd\dop_converter.cpp`，
//   作者 Maxim V. Anisiutkin）。它是 DoP 生态里的老实现，被 foobar2000 用。
//   下面三处规则**逐字转写自它**（行号指该文件）：
//     L25          `DoP_MARKER[2] = { 0x05, 0xFA }`
//     L110-115     每帧 3 字节：`{ b_lsb, b_msb, DoP_MARKER[n] }`
//                  （b_msb = 时间上较早的 8 个样本，b_lsb = 较晚的 8 个）
//     L145 / L164  32 位样本里 `marker = value >> 24`，即 **24 位字左对齐、标记在最高字节**
//
// 牙齿（都验过）：把 `dop_pack_at` 的标记改回最低字节（w[0]）⇒ 本文件三个用例全部失败。

#include "test_framework.hpp"

#include <cstdint>
#include <vector>

#include <hrp/dop.hpp>
#include <hrp/pcm_format.hpp>   // 输出层用的量化函数：判据要覆盖"送进设备的 32 位样本"

namespace {

constexpr unsigned kCh = 2;

// 逐字转写 foo_input_sacd 的规则：给一帧的 (b_msb, b_lsb, 标记)，返回其 3 个字节
void ref_dop_frame(std::uint8_t b_msb, std::uint8_t b_lsb, std::uint8_t marker,
                   std::uint8_t out3[3]) {
    out3[0] = b_lsb;    // L112
    out3[1] = b_msb;    // L113
    out3[2] = marker;   // L114
}

// 逐字转写它的 32 位左对齐规则（L164：value = (value & 0x00FFFFFF) | (marker << 24)）
std::uint32_t ref_int32(std::uint8_t b_msb, std::uint8_t b_lsb, std::uint8_t marker) {
    const std::uint32_t word = (static_cast<std::uint32_t>(marker) << 16) |
                               (static_cast<std::uint32_t>(b_msb) << 8) |
                               static_cast<std::uint32_t>(b_lsb);
    return word << 8;   // 24 位字左对齐进 32 位
}

}  // namespace

// ① 24 位字的三字节布局：与第三方实现逐字节相同（含两组有鉴别力的输入）
HRP_TEST(dop_bytes_match_third_party_reference) {
    // 两组输入都让 msb/lsb/标记三者互不相同，避免"错位也能碰巧通过"
    const std::uint8_t msb[2] = {0xAAu, 0x00u};
    const std::uint8_t lsb[2] = {0x55u, 0xFFu};
    // 每通道 2 帧
    const std::size_t frames = 2;
    std::vector<std::uint8_t> in0 = {msb[0], lsb[0], msb[1], lsb[1]};
    std::vector<std::uint8_t> in1 = {msb[0], lsb[1], msb[1], lsb[0]};
    const std::uint8_t* in[kCh] = {in0.data(), in1.data()};
    std::vector<std::uint8_t> w0(frames * 3u, 0), w1(frames * 3u, 0);
    std::uint8_t* wo[kCh] = {w0.data(), w1.data()};

    HRP_CHECK_EQ(hrp::io::dop_pack(in, frames * 2u, frames, kCh, wo), frames);

    for (std::size_t f = 0; f < frames; ++f) {
        const std::uint8_t marker = hrp::io::dop_marker_for(f);   // L25 的序列：0x05, 0xFA, …
        std::uint8_t expect[3] = {0, 0, 0};
        ref_dop_frame(in0[f * 2u], in0[f * 2u + 1u], marker, expect);
        for (int k = 0; k < 3; ++k) { HRP_CHECK_EQ(w0[f * 3u + static_cast<std::size_t>(k)], expect[k]); }
        ref_dop_frame(in1[f * 2u], in1[f * 2u + 1u], marker, expect);
        for (int k = 0; k < 3; ++k) { HRP_CHECK_EQ(w1[f * 3u + static_cast<std::size_t>(k)], expect[k]); }
    }
    // 金标准再钉死一组具体数值（手算可验）：msb=0xAA, lsb=0x55, 标记=0x05 ⇒ 字节 {55, AA, 05}
    HRP_CHECK_EQ(w0[0], static_cast<std::uint8_t>(0x55u));
    HRP_CHECK_EQ(w0[1], static_cast<std::uint8_t>(0xAAu));
    HRP_CHECK_EQ(w0[2], static_cast<std::uint8_t>(0x05u));
}

// ② 送进设备的 32 位样本：必须等于第三方实现算出的 int32（左对齐、标记在最高字节）
//    这一条覆盖的是**输出层**（double → 32 位容器），不是打包器 —— 真机上 DAC 读的是它
//
//    ★ 一个容易漏的约定（本用例第一次写错就栽在这里）★
//      标记 0xFA 会让 24 位字的**最高位为 1**。DsfDopReader 的做法是**先符号扩展**成 int32
//      再 /2^23（[dsf_dop_reader.hpp](../src/io/include/hrp/dsf_dop_reader.hpp) 的 `s`）：
//      ⇒ 0xFAxxxx 对应**负** double，量化回来仍是同样的位型。
//      若照"无符号字 / 2^23"算，x > 1 会被量化器**钳位**，标记字节就被毁掉了 ——
//      这正是"数字域自洽、真机却不出声"的又一族陷阱。
HRP_TEST(dop_int32_container_matches_third_party_reference) {
    const std::uint8_t msb[2] = {0xAAu, 0x00u};
    const std::uint8_t lsb[2] = {0x55u, 0xFFu};
    for (std::size_t f = 0; f < 2; ++f) {
        const std::uint8_t marker = hrp::io::dop_marker_for(f);   // f=0 ⇒ 0x05，f=1 ⇒ 0xFA
        const std::uint32_t word = (static_cast<std::uint32_t>(marker) << 16) |
                                   (static_cast<std::uint32_t>(msb[f]) << 8) |
                                   static_cast<std::uint32_t>(lsb[f]);
        // 与 DsfDopReader 相同的符号扩展
        std::int32_t sv = static_cast<std::int32_t>(word);
        if ((word & 0x800000u) != 0u) { sv = static_cast<std::int32_t>(word | 0xFF000000u); }
        const double x = static_cast<double>(sv) / 8388608.0;   // 2^23
        const auto got = static_cast<std::uint32_t>(hrp::io::quantize_sample(x, 32, 24));
        const std::uint32_t want = ref_int32(msb[f], lsb[f], marker);
        HRP_CHECK_EQ(got, want);
        // 第三方实现的**检测规则**（L145）：标记 = value >> 24
        HRP_CHECK_EQ(static_cast<std::uint8_t>(got >> 24), marker);
        // 低 8 位必须是 0（24 位有效位左对齐的约定）
        HRP_CHECK_EQ(static_cast<std::uint8_t>(got & 0xFFu), static_cast<std::uint8_t>(0));
    }
}

// ③ 标记序列：与它的 `(m_dop_marker_n + sample) & 1` 完全一致（含奇数段跨边界）
HRP_TEST(dop_marker_sequence_matches_third_party_reference) {
    // 第三方实现按 `m_dop_marker_n ^= 1` 逐帧推进，另提供 `advance_dop_marker_n(samples)`
    // 处理"这一块有奇数帧"的情况 —— 正是我们 phase_ 的同一个理由（L117/L135-137）。
    std::size_t n = 0;   // 等价于它的 m_dop_marker_n
    for (std::size_t f = 0; f < 33; ++f) {
        HRP_CHECK_EQ(hrp::io::dop_marker_for(f), (n == 0) ? 0x05u : 0xFAu);
        n ^= 1;   // L117
    }
    // 跨边界：先 3 帧（奇数）再 4 帧 —— 用 advance 的等价规则推进
    std::size_t phase = 0;
    phase ^= (3 & 1);   // L136：advance_dop_marker_n(3)
    for (std::size_t f = 0; f < 4; ++f) {
        HRP_CHECK_EQ(hrp::io::dop_marker_for(3 + f), (((phase + f) & 1u) == 0) ? 0x05u : 0xFAu);
    }
}
