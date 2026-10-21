// DoP 打包的判据（M4-U4，Q-4 的"逐位还原"）
//
// 这一层的价值：**它是 M4 里罕见的真位精确环节** —— 不需要设备、不需要听感，
// "打包 → 解包 → 逐字节比对"就能下结论。Q-4 的原文判据正是这一条。
//
// 牙（每条都验过）：
//   · 标记必须**逐帧交替** 0x05/0xFA：篡改一帧的标记 ⇒ 解包必须失败
//   · 位序（D-1）：DSF 的 LSB-first → DoP 的 MSB-first 必须**逐字节反转**；
//     反转两次必须回到原样；**金标准**再钉一个具体字节（0x01 ↔ 0x80）
//   · 帧容量：请求超过输入能给的帧数 ⇒ 返回实际能打的，而不是越界读

#include "test_framework.hpp"

#include <cstdint>
#include <vector>

#include <hrp/dop.hpp>

namespace {
constexpr unsigned kCh = 2;
}  // namespace

HRP_TEST(dop_roundtrip_is_bit_exact) {
    // ★ Q-4：打包 → 解包 ⇒ 必须逐字节等于原始 1 位流 ★
    const std::size_t frames = 64;
    const std::size_t bytes = frames * 2;   // 每帧 2 字节/通道
    std::vector<std::uint8_t> in0(bytes), in1(bytes);
    for (std::size_t i = 0; i < bytes; ++i) {
        in0[i] = static_cast<std::uint8_t>((i * 37u + 11u) & 0xFFu);
        in1[i] = static_cast<std::uint8_t>((i * 91u + 5u) & 0xFFu);
    }
    const std::uint8_t* in[kCh] = {in0.data(), in1.data()};
    std::vector<std::uint8_t> w0(frames * 3), w1(frames * 3);
    std::uint8_t* wo[kCh] = {w0.data(), w1.data()};
    HRP_CHECK_EQ(hrp::io::dop_pack(in, bytes, frames, kCh, wo), frames);

    std::vector<std::uint8_t> out0(bytes), out1(bytes);
    std::uint8_t* oo[kCh] = {out0.data(), out1.data()};
    HRP_CHECK_EQ(hrp::io::dop_unpack(wo, frames, kCh, oo, bytes), true);
    HRP_CHECK_EQ(out0 == in0, true);
    HRP_CHECK_EQ(out1 == in1, true);
}

HRP_TEST(dop_markers_alternate) {
    const std::size_t frames = 8;
    std::vector<std::uint8_t> in0(frames * 2, 0x00), in1(frames * 2, 0x00);
    const std::uint8_t* in[kCh] = {in0.data(), in1.data()};
    std::vector<std::uint8_t> w0(frames * 3), w1(frames * 3);
    std::uint8_t* wo[kCh] = {w0.data(), w1.data()};
    HRP_CHECK_EQ(hrp::io::dop_pack(in, frames * 2, frames, kCh, wo), frames);
    for (std::size_t f = 0; f < frames; ++f) {
        const std::uint8_t want = (f % 2u == 0u) ? hrp::io::kDopMarkerA : hrp::io::kDopMarkerB;
        HRP_CHECK_EQ(w0[f * 3 + 2], want);   // ★ 标记在 24 位字的**高 8 位**（规范）★
        HRP_CHECK_EQ(w1[f * 3 + 2], want);
    }
}

HRP_TEST(dop_rejects_broken_marker) {
    // ★ 牙：把第 2 帧的标记改成和前帧一样（交替断掉）⇒ 解包必须失败 ★
    const std::size_t frames = 4;
    std::vector<std::uint8_t> in0(frames * 2, 0x5A), in1(frames * 2, 0xA5);
    const std::uint8_t* in[kCh] = {in0.data(), in1.data()};
    std::vector<std::uint8_t> w0(frames * 3), w1(frames * 3);
    std::uint8_t* wo[kCh] = {w0.data(), w1.data()};
    HRP_CHECK_EQ(hrp::io::dop_pack(in, frames * 2, frames, kCh, wo), frames);
    w0[1 * 3 + 2] = hrp::io::kDopMarkerA;   // 第 1 帧本来是 0xFA，改成 0x05 ⇒ 交替断掉
    std::vector<std::uint8_t> out0(frames * 2), out1(frames * 2);
    std::uint8_t* oo[kCh] = {out0.data(), out1.data()};
    HRP_CHECK_EQ(hrp::io::dop_unpack(wo, frames, kCh, oo, frames * 2), false);
}

HRP_TEST(dop_bit_order_reversal_golden) {
    // ★ D-1 的现场：DSF 是 LSB-first、DoP 载荷是 MSB-first ★
    std::uint8_t b = 0x01;   // 只有 bit0 置位（DSF 里 = 时间上最早的样本为 1）
    hrp::io::dsf_reverse_bits(&b, 1);
    HRP_CHECK_EQ(b, static_cast<std::uint8_t>(0x80));   // 反转后变成 MSB ⇒ 时间顺序正确 ✓
    std::uint8_t c = 0x80;
    hrp::io::dsf_reverse_bits(&c, 1);
    HRP_CHECK_EQ(c, static_cast<std::uint8_t>(0x01));
    std::uint8_t d = 0xB4;   // 反转两次回到原样
    hrp::io::dsf_reverse_bits(&d, 1);
    hrp::io::dsf_reverse_bits(&d, 1);
    HRP_CHECK_EQ(d, static_cast<std::uint8_t>(0xB4));

    // 金标准：输入 {0xAB, 0xCD} ⇒ 24 位字 = marker<<16 | 0xAB<<8 | 0xCD ⇒ 小端字节 [0xCD, 0xAB, marker]
    std::vector<std::uint8_t> in0(2), in1(2);
    in0[0] = 0xAB; in0[1] = 0xCD;
    in1[0] = 0x00; in1[1] = 0x00;
    const std::uint8_t* in[kCh] = {in0.data(), in1.data()};
    std::vector<std::uint8_t> w0(3), w1(3);
    std::uint8_t* wo[kCh] = {w0.data(), w1.data()};
    HRP_CHECK_EQ(hrp::io::dop_pack(in, 2, 1, kCh, wo), static_cast<std::size_t>(1));
    HRP_CHECK_EQ(w0[2], hrp::io::kDopMarkerA);          // ★ 标记在最高字节（规范：8 most significant bits）★
    HRP_CHECK_EQ(w0[1], static_cast<std::uint8_t>(0xAB));   // 中字节 = 较早的 8 个（最早的在 bit15）
    HRP_CHECK_EQ(w0[0], static_cast<std::uint8_t>(0xCD));   // 低字节 = 较晚的 8 个
}

HRP_TEST(dop_pack_clamps_to_available_bytes) {
    // 请求 100 帧、但只有 10 帧的输入 ⇒ 返回 10（不越界读）
    std::vector<std::uint8_t> in0(20, 0x11), in1(20, 0x22);
    const std::uint8_t* in[kCh] = {in0.data(), in1.data()};
    std::vector<std::uint8_t> w0(100 * 3), w1(100 * 3);
    std::uint8_t* wo[kCh] = {w0.data(), w1.data()};
    HRP_CHECK_EQ(hrp::io::dop_pack(in, 20, 100, kCh, wo), static_cast<std::size_t>(10));
}

// ★ 相位不重置（2026-10-21 加，真机诊断的直接产物）★
// 场景：预填空帧 → 数据块 → 收尾排空，三段各自打包。如果每段都从 frame 0 起算标记，
// 只要某一段的帧数是**奇数**，下一段就会连着出现两个 0x05 ⇒ 接收端失去 DoP 锁。
// 真机症状（TOPPING / MUSILAND 都出现过）：听感是"混着调制噪声的白噪声"。
// 牙：把 first_frame 固定成 0（= 回到旧行为）⇒ 本用例必须失败。
HRP_TEST(dop_marker_phase_survives_odd_chunk_boundaries) {
    const std::size_t frames_a = 3;   // ★ 奇数：旧行为下相位在这里就断了
    const std::size_t frames_b = 4;
    const std::size_t bytes_a = frames_a * 2;
    const std::size_t bytes_b = frames_b * 2;
    std::vector<std::uint8_t> in0(bytes_a + bytes_b, 0xFF);
    std::vector<std::uint8_t> in1(bytes_a + bytes_b, 0xFF);
    const std::uint8_t* ins_a[kCh] = {in0.data(), in1.data()};
    const std::uint8_t* ins_b[kCh] = {in0.data() + bytes_a, in1.data() + bytes_a};
    std::vector<std::uint8_t> w0_a(frames_a * 3u, 0), w1_a(frames_a * 3u, 0);
    std::vector<std::uint8_t> w0_b(frames_b * 3u, 0), w1_b(frames_b * 3u, 0);
    std::uint8_t* out_a[kCh] = {w0_a.data(), w1_a.data()};
    std::uint8_t* out_b[kCh] = {w0_b.data(), w1_b.data()};

    const std::size_t na = hrp::io::dop_pack_at(ins_a, bytes_a, frames_a, kCh, out_a, 0);
    const std::size_t nb = hrp::io::dop_pack_at(ins_b, bytes_b, frames_b, kCh, out_b, na);
    HRP_CHECK(na == frames_a);
    HRP_CHECK(nb == frames_b);
    // 两段拼起来的标记序列必须是 05 FA 05 FA 05 FA 05（连续交替，不重置）
    for (std::size_t i = 0; i < frames_a + frames_b; ++i) {
        std::uint8_t m = 0;
        if (i < frames_a) {
            m = w0_a[i * 3u + 2u];
        } else {
            m = w0_b[(i - frames_a) * 3u + 2u];
        }
        const std::uint8_t want = (i % 2u == 0u) ? 0x05u : 0xFAu;
        HRP_CHECK(m == want);
    }
    // 反证：第二段若从 0 起算（旧行为），第 4 帧（i=3，应为 0xFA）会变成 0x05
    std::vector<std::uint8_t> w0_c(frames_b * 3u, 0), w1_c(frames_b * 3u, 0);
    std::uint8_t* out_c[kCh] = {w0_c.data(), w1_c.data()};
    (void)hrp::io::dop_pack_at(ins_b, bytes_b, frames_b, kCh, out_c, 0);
    HRP_CHECK(w0_c[2] == 0x05u);   // 从 0 起算 ⇒ 第一帧又是 0x05（与上一段末尾的 0x05 撞车）
}
