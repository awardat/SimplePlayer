// 增益级的判据（M6 音量）—— 重点不是"乘以多少"，而是**0 dB 时这一级根本没有被进入**
//
// 为什么单独钉这条：位精确判据**分不出"没做"与"×1.0"**（README §0「关闭 = 真旁通」）。
// 所以这里钉的是 `enabled()` —— 调用方写的是 `if (gain.enabled()) { gain.process(...); }`，
// 那个 if 就是"不进入"。牙：把 `configure()` 改成永远 `enabled_ = true`（即"×1.0"式旁通）⇒ 本文件必须失败。

#include "test_framework.hpp"

#include <cmath>
#include <vector>

#include <hrp/gain_stage.hpp>

using hrp::dsp::ChannelBuffer;
using hrp::dsp::GainStage;

namespace {
ChannelBuffer make_buf(unsigned ch, std::size_t frames, double v) {
    ChannelBuffer b(ch, frames);
    b.set_frames(frames);
    for (unsigned c = 0; c < ch; ++c) {
        for (std::size_t i = 0; i < frames; ++i) { b.channel(c)[i] = v; }
    }
    return b;
}
}  // namespace

// ① 0 dB ⇒ **旁通**：级未被进入（enabled() 为假），代价为 0
HRP_TEST(gain_zero_db_is_true_bypass) {
    GainStage g;
    g.configure(0.0);
    HRP_CHECK_EQ(g.enabled(), false);      // ★ 就是这个断言区分"真旁通"与"×1.0" ★
    HRP_CHECK_EQ(g.bits_lost(), 0.0);
    // 防御性：万一调用方漏了 if，process() 也必须什么都不做（不是乘以 1.0 再回来）
    ChannelBuffer b = make_buf(2, 4, 0.25);
    g.process(b, 4);
    for (unsigned c = 0; c < 2; ++c) {
        for (std::size_t i = 0; i < 4; ++i) { HRP_CHECK_EQ(b.channel(c)[i], 0.25); }
    }
}

// ② -6.02 dB ⇒ 启用，有效位损失 ≈ 1 位，稳态增益 ≈ 0.5
HRP_TEST(gain_minus_6db_halves_and_reports_one_bit) {
    GainStage g;
    g.configure(-6.020600);
    HRP_CHECK_EQ(g.enabled(), true);
    HRP_CHECK(std::fabs(g.bits_lost() - 1.0) < 0.01);
    ChannelBuffer b = make_buf(1, 8, 1.0);
    g.process(b, 8);
    // 块内从 1.0 ramp 到 0.5：最后一个样本应正好 0.5
    HRP_CHECK(std::fabs(b.channel(0)[7] - 0.5) < 1e-6);   // 6.0206 dB 的线性值有 ~5e-10 的舍入
    // 第二块已是稳态：全部 0.5
    ChannelBuffer b2 = make_buf(1, 4, 1.0);
    g.process(b2, 4);
    for (std::size_t i = 0; i < 4; ++i) { HRP_CHECK(std::fabs(b2.channel(0)[i] - 0.5) < 1e-6); }
}

// ③ ramp：块内单调过渡，不出现"第一块就跳到目标"的台阶（zipper noise 纪律）
HRP_TEST(gain_ramps_across_block_without_step) {
    GainStage g;
    g.configure(-12.0);
    const std::size_t n = 64;
    ChannelBuffer b = make_buf(1, n, 1.0);
    g.process(b, n);
    double max_step = 0.0;
    for (std::size_t i = 1; i < n; ++i) {
        const double d = std::fabs(b.channel(0)[i] - b.channel(0)[i - 1]);
        if (d > max_step) { max_step = d; }
    }
    const double total = 1.0 - std::pow(10.0, -12.0 / 20.0);
    // 每步不应超过"总落差/块长"的 1.5 倍（ramp 的必然上限；留一点浮点余量）
    HRP_CHECK(max_step < total / static_cast<double>(n) * 1.5 + 1e-12);
    HRP_CHECK(std::fabs(b.channel(0)[n - 1] - std::pow(10.0, -12.0 / 20.0)) < 1e-9);
}

// ④ 正增益：+6.02 dB ⇒ 稳态 ≈ 2.0（钳位交给量化器，本类不重复做）
HRP_TEST(gain_positive_doubles_and_leaves_clipping_to_quantizer) {
    GainStage g;
    g.configure(6.020600);
    ChannelBuffer b = make_buf(1, 8, 0.4);
    g.process(b, 8);
    ChannelBuffer b2 = make_buf(1, 4, 0.4);
    g.process(b2, 4);
    for (std::size_t i = 0; i < 4; ++i) { HRP_CHECK(std::fabs(b2.channel(0)[i] - 0.8) < 1e-6); }
}
