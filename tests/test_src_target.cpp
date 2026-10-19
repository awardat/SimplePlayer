// SRC 档位与目标格式选择（M3 的 auto）
//
// 这一组判据的重点是 **auto 的两条硬要求**与**不静默降级**：
//   · auto = 在「32 位容器 / ≤384 kHz」内取设备接受的**最高**规格；
//   · 设备没有 32 位容器 ⇒ **明确失败**并说出它到底支持什么（不悄悄换档、不悄悄退容器）。
// 用**合成的能力表**做判据，因此不需要真有一台那样的设备。

#include "test_framework.hpp"

#include <string>
#include <vector>

#include <hrp/src_target.hpp>

using hrp::io::ExclusiveFormat;
using hrp::io::SrcTier;
using hrp::io::SrcTarget;

namespace {

// 造一条能力项
ExclusiveFormat fmt(unsigned rate, unsigned bits, unsigned valid) {
    ExclusiveFormat f;
    f.rate = rate;
    f.channels = 2;
    f.bits = bits;
    f.valid_bits = valid;
    f.is_float = false;
    return f;
}

// 本机实测的那台设备（扬声器端点）：44.1k…384k × {16, 32, 32(v24)}
std::vector<ExclusiveFormat> measured_device() {
    std::vector<ExclusiveFormat> v;
    for (unsigned r : {44100u, 48000u, 88200u, 96000u, 176400u, 192000u, 352800u, 384000u}) {
        v.push_back(fmt(r, 16, 0));
        v.push_back(fmt(r, 32, 0));
        v.push_back(fmt(r, 32, 24));
    }
    return v;
}

}  // namespace

HRP_TEST(src_tier_parsing) {
    SrcTier t = SrcTier::Auto;
    HRP_CHECK_EQ(hrp::io::parse_src_tier("off", &t), true);
    HRP_CHECK_EQ(t == SrcTier::Off, true);
    HRP_CHECK_EQ(hrp::io::parse_src_tier("none", &t), true);
    HRP_CHECK_EQ(t == SrcTier::Off, true);
    HRP_CHECK_EQ(hrp::io::parse_src_tier("2X", &t), true);   // 大小写不敏感
    HRP_CHECK_EQ(t == SrcTier::X2, true);
    HRP_CHECK_EQ(hrp::io::parse_src_tier("8x", &t), true);
    HRP_CHECK_EQ(t == SrcTier::X8, true);
    HRP_CHECK_EQ(hrp::io::parse_src_tier("Auto", &t), true);
    HRP_CHECK_EQ(t == SrcTier::Auto, true);
    HRP_CHECK_EQ(hrp::io::parse_src_tier("bogus", &t), false);   // 非法值必须被拒
}

HRP_TEST(src_off_is_passthrough) {
    const SrcTarget t = hrp::io::choose_src_target(measured_device(), 44100, SrcTier::Off);
    HRP_CHECK_EQ(t.ok, true);
    HRP_CHECK_EQ(t.rate, 44100u);          // 目标 = 源率 ⇒ 真旁通（不升频）
    HRP_CHECK_EQ(t.ratio_l, 1u);
    HRP_CHECK_EQ(t.ratio_m, 1u);
    HRP_CHECK_EQ(t.note.empty(), true);    // 直通没有"代价"要报
}

HRP_TEST(src_auto_picks_highest_32bit_rate_within_cap) {
    // 能力表里额外塞一个 768000（超出"32/384"的上限）⇒ auto **不许**选它
    std::vector<ExclusiveFormat> caps = measured_device();
    caps.push_back(fmt(768000, 32, 0));
    const SrcTarget t = hrp::io::choose_src_target(caps, 44100, SrcTier::Auto, 384000);
    HRP_CHECK_EQ(t.ok, true);
    HRP_CHECK_EQ(t.rate, 384000u);         // 上限内最高
    HRP_CHECK_EQ(t.bits, 32u);
    HRP_CHECK_EQ(t.valid_bits, 32u);       // 同率下优先"32 位有效"
    // 44.1k → 384k = 1280/147（非整数比：这正是 auto 的代价所在）
    HRP_CHECK_EQ(t.ratio_l, 1280u);
    HRP_CHECK_EQ(t.ratio_m, 147u);
    HRP_CHECK_EQ(t.note.empty(), false);   // 必须自报"这是代价最高的一条路"
}

HRP_TEST(src_auto_prefers_full_32_valid_bits) {
    // 同一个率下同时有 32 与 32(v24) ⇒ 必须取 32
    std::vector<ExclusiveFormat> caps{fmt(96000, 32, 24), fmt(96000, 32, 0), fmt(96000, 16, 0)};
    const SrcTarget t = hrp::io::choose_src_target(caps, 48000, SrcTier::Auto);
    HRP_CHECK_EQ(t.ok, true);
    HRP_CHECK_EQ(t.rate, 96000u);
    HRP_CHECK_EQ(t.valid_bits, 32u);
    HRP_CHECK_EQ(t.ratio_l, 2u);
    HRP_CHECK_EQ(t.ratio_m, 1u);
    // 只有 32(v24) 时退到 24 位有效，且**必须自报**
    std::vector<ExclusiveFormat> caps24{fmt(96000, 32, 24)};
    const SrcTarget t24 = hrp::io::choose_src_target(caps24, 48000, SrcTier::Auto);
    HRP_CHECK_EQ(t24.ok, true);
    HRP_CHECK_EQ(t24.valid_bits, 24u);
}

HRP_TEST(src_auto_fails_loudly_without_32bit_container) {
    // ★ 有牙 ★：设备只支持 16 位容器 ⇒ auto 必须**明确失败**，且说清"要求什么、实际支持什么"
    std::vector<ExclusiveFormat> caps{fmt(44100, 16, 0), fmt(48000, 16, 0), fmt(96000, 16, 0)};
    const SrcTarget t = hrp::io::choose_src_target(caps, 44100, SrcTier::Auto);
    HRP_CHECK_EQ(t.ok, false);
    HRP_CHECK_EQ(t.error.empty(), false);
    HRP_CHECK_EQ(t.error.find("32 位容器") != std::string::npos, true);
    HRP_CHECK_EQ(t.error.find("44100") != std::string::npos, true);   // 报出实际支持什么
    HRP_CHECK_EQ(t.error.find("不静默降级") != std::string::npos, true);
    // 空能力表同样必须失败（不是崩、也不是默认值）
    const SrcTarget e = hrp::io::choose_src_target({}, 44100, SrcTier::Auto);
    HRP_CHECK_EQ(e.ok, false);
    HRP_CHECK_EQ(e.error.empty(), false);
}

HRP_TEST(src_explicit_tier_requires_device_support) {
    // 8× 在 44.1k 上 = 352.8k：设备支持 ⇒ 通过
    const SrcTarget ok = hrp::io::choose_src_target(measured_device(), 44100, SrcTier::X8);
    HRP_CHECK_EQ(ok.ok, true);
    HRP_CHECK_EQ(ok.rate, 352800u);
    HRP_CHECK_EQ(ok.ratio_l, 8u);
    HRP_CHECK_EQ(ok.ratio_m, 1u);
    // 设备**没有** 352800 ⇒ 必须失败，且不许悄悄换到别的档
    std::vector<ExclusiveFormat> caps{fmt(44100, 32, 0), fmt(48000, 32, 0), fmt(384000, 32, 0)};
    const SrcTarget bad = hrp::io::choose_src_target(caps, 44100, SrcTier::X8);
    HRP_CHECK_EQ(bad.ok, false);
    HRP_CHECK_EQ(bad.error.find("352800") != std::string::npos, true);
    HRP_CHECK_EQ(bad.error.find("不悄悄换档") != std::string::npos, true);
}

HRP_TEST(src_explicit_tier_notes_reduced_valid_bits) {
    // 只有 32 容器 + 24 有效 ⇒ 通过，但 note 必须点出"有效位只有 24"
    std::vector<ExclusiveFormat> caps{fmt(352800, 32, 24)};
    const SrcTarget t = hrp::io::choose_src_target(caps, 44100, SrcTier::X8);
    HRP_CHECK_EQ(t.ok, true);
    HRP_CHECK_EQ(t.valid_bits, 24u);
    HRP_CHECK_EQ(t.note.find("有效位") != std::string::npos, true);
}
