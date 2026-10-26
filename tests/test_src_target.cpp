// SRC 档位与目标格式选择（M3 的 auto）
//
// 用户口径（2026-10-19，两次，后一次覆盖前一次）：
//   ① auto = 在「32 位容器 / ≤384 kHz」以内取最高规格；
//   ② **auto 如果有可能，优先选整数倍**；
//   ③ **auto 自动降级，并显示降级后的状态**（不再"没有 32 位容器就直接失败"）；
//   ④ **为较老的设备兼容 24 位**。
//
// 这一组判据的重点因此是：整数倍优先、降级必须**自报降级后的状态**、显式档不悄悄换档。
// 用**合成的能力表**做判据，不需要真有一台那样的设备。

#include "test_framework.hpp"

#include <string>
#include <vector>

#include <hrp/src_target.hpp>

using hrp::io::ExclusiveFormat;
using hrp::io::SrcTier;
using hrp::io::SrcTarget;

namespace {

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
    HRP_CHECK_EQ(hrp::io::parse_src_tier("16x", &t), true);   // 16×（本版放出来的开关）
    HRP_CHECK_EQ(t == SrcTier::X16, true);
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
    HRP_CHECK_EQ(t.degraded, false);
    HRP_CHECK_EQ(t.note.empty(), true);    // 直通没有"代价"要报
}

HRP_TEST(src_auto_prefers_integer_multiple) {
    // ★ 用户口径 ②：auto 如果有可能，优先选整数倍 ★
    // 44.1k 源 + 本机设备（上限内既有 352800 又有 384000）⇒ 必须选 **352800（8×）**：
    // 整数比 ⇒ phases = L = 8、精确多相、系数最少；而 384000 是非整数比 1280/147。
    // 这里**显式**给 max_rate=384000（旧口径），验证"给了上限就守上限"。
    std::vector<ExclusiveFormat> caps = measured_device();
    caps.push_back(fmt(768000, 32, 0));   // 超出给定上限 ⇒ 不许选
    const SrcTarget t = hrp::io::choose_src_target(caps, 44100, SrcTier::Auto, 384000);
    HRP_CHECK_EQ(t.ok, true);
    HRP_CHECK_EQ(t.rate, 352800u);                 // ← 不是 384000
    HRP_CHECK_EQ(t.integer_multiple, true);
    HRP_CHECK_EQ(t.ratio_l, 8u);
    HRP_CHECK_EQ(t.ratio_m, 1u);
    HRP_CHECK_EQ(t.bits, 32u);
    HRP_CHECK_EQ(t.valid_bits, 32u);
    HRP_CHECK_EQ(t.note.find("整数倍") != std::string::npos, true);
    // 48k 源：整数倍 8× = 384000 ⇒ 与上限一致，同样走整数倍
    const SrcTarget t48 = hrp::io::choose_src_target(caps, 48000, SrcTier::Auto, 384000);
    HRP_CHECK_EQ(t48.ok, true);
    HRP_CHECK_EQ(t48.rate, 384000u);
    HRP_CHECK_EQ(t48.integer_multiple, true);
    HRP_CHECK_EQ(t48.ratio_l, 8u);
    HRP_CHECK_EQ(t48.ratio_m, 1u);
}

// ★ 新口径（2026-10-25 用户）：去掉 384k 硬上限 ⇒ 设备能到多高就选多高 ★
// 这条用例咬的就是那个旧上限：设备同时支持 352.8k / 384k / 705.6k / 768k 时，
// 44.1k 源必须选 **705600（16×）**（旧代码会停在 352800），48k 源必须选 **768000（16×）**。
HRP_TEST(src_auto_uses_device_max_beyond_384k) {
    std::vector<ExclusiveFormat> caps{fmt(44100, 32, 0),  fmt(48000, 32, 0),
                                      fmt(352800, 32, 0), fmt(384000, 32, 0),
                                      fmt(705600, 32, 0), fmt(768000, 32, 0)};
    const SrcTarget t = hrp::io::choose_src_target(caps, 44100, SrcTier::Auto);   // 默认 = 不设上限
    HRP_CHECK_EQ(t.ok, true);
    HRP_CHECK_EQ(t.rate, 705600u);
    HRP_CHECK_EQ(t.integer_multiple, true);
    HRP_CHECK_EQ(t.ratio_l, 16u);
    HRP_CHECK_EQ(t.ratio_m, 1u);
    HRP_CHECK_EQ(t.note.find("上限不设") != std::string::npos, true);

    const SrcTarget t48 = hrp::io::choose_src_target(caps, 48000, SrcTier::Auto);
    HRP_CHECK_EQ(t48.ok, true);
    HRP_CHECK_EQ(t48.rate, 768000u);
    HRP_CHECK_EQ(t48.ratio_l, 16u);

    // 显式上限仍然有效（0 = 不设；其余照旧）
    const SrcTarget capped = hrp::io::choose_src_target(caps, 44100, SrcTier::Auto, 384000);
    HRP_CHECK_EQ(capped.rate, 352800u);
}

HRP_TEST(src_auto_prefers_full_32_valid_bits) {
    // 同一个率下同时有 32 与 32(v24) ⇒ 必须取 32（阶梯第 0 级）
    std::vector<ExclusiveFormat> caps{fmt(96000, 32, 24), fmt(96000, 32, 0), fmt(96000, 16, 0)};
    const SrcTarget t = hrp::io::choose_src_target(caps, 48000, SrcTier::Auto);
    HRP_CHECK_EQ(t.ok, true);
    HRP_CHECK_EQ(t.rate, 96000u);
    HRP_CHECK_EQ(t.valid_bits, 32u);
    HRP_CHECK_EQ(t.degraded, false);              // 第 0 级 ⇒ 没有降级
    HRP_CHECK_EQ(t.ratio_l, 2u);
    HRP_CHECK_EQ(t.ratio_m, 1u);
    // 只有 32(v24) ⇒ 走第 1 级：**必须自报降级后的状态**
    std::vector<ExclusiveFormat> caps24{fmt(96000, 32, 24)};
    const SrcTarget t24 = hrp::io::choose_src_target(caps24, 48000, SrcTier::Auto);
    HRP_CHECK_EQ(t24.ok, true);
    HRP_CHECK_EQ(t24.valid_bits, 24u);
    HRP_CHECK_EQ(t24.degraded, true);
    HRP_CHECK_EQ(t24.note.find("24") != std::string::npos, true);
}

HRP_TEST(src_auto_degrades_for_old_devices) {
    // ★ 用户口径 ③④：auto **自动降级并显示降级后的状态**，为较老的设备兼容 24 位 ★
    // （老设备只支持 24 位容器 ⇒ 必须降级、必须报"有效位 24"、**不是**直接失败）
    std::vector<ExclusiveFormat> caps{fmt(96000, 24, 0), fmt(192000, 24, 0)};
    const SrcTarget t = hrp::io::choose_src_target(caps, 48000, SrcTier::Auto);
    HRP_CHECK_EQ(t.ok, true);
    HRP_CHECK_EQ(t.rate, 192000u);                 // 整数倍 4×
    HRP_CHECK_EQ(t.bits, 24u);
    HRP_CHECK_EQ(t.valid_bits, 24u);
    HRP_CHECK_EQ(t.degraded, true);
    HRP_CHECK_EQ(t.note.find("有效位 24") != std::string::npos, true);   // 降级后的状态
    // 只支持 16 位的老设备：也要降级并说明（而不是失败）
    std::vector<ExclusiveFormat> caps16{fmt(88200, 16, 0), fmt(176400, 16, 0)};
    const SrcTarget t16 = hrp::io::choose_src_target(caps16, 44100, SrcTier::Auto);
    HRP_CHECK_EQ(t16.ok, true);
    HRP_CHECK_EQ(t16.rate, 176400u);
    HRP_CHECK_EQ(t16.bits, 16u);
    HRP_CHECK_EQ(t16.degraded, true);
    // 空能力表：**必须失败**（不是崩、也不是默认值）
    const SrcTarget e = hrp::io::choose_src_target({}, 44100, SrcTier::Auto);
    HRP_CHECK_EQ(e.ok, false);
    HRP_CHECK_EQ(e.error.empty(), false);
}

HRP_TEST(src_auto_never_downsamples) {
    // 设备没有任何高于源率的可用格式 ⇒ 解析为**源率**（上层据此走真旁通），并说明原因
    std::vector<ExclusiveFormat> caps{fmt(96000, 32, 0), fmt(48000, 32, 0)};
    const SrcTarget t = hrp::io::choose_src_target(caps, 96000, SrcTier::Auto, 384000);
    HRP_CHECK_EQ(t.ok, true);
    HRP_CHECK_EQ(t.rate, 96000u);            // == 源率 ⇒ 真旁通（上层判断）
    HRP_CHECK_EQ(t.ratio_l, 1u);
    HRP_CHECK_EQ(t.ratio_m, 1u);
    HRP_CHECK_EQ(t.note.empty(), false);     // 必须说明"没有可用整数倍/更高率"
    // 源率本身都不被支持 ⇒ 明确失败
    std::vector<ExclusiveFormat> caps2{fmt(44100, 32, 0), fmt(48000, 32, 0)};
    const SrcTarget bad = hrp::io::choose_src_target(caps2, 96000, SrcTier::Auto, 384000);
    HRP_CHECK_EQ(bad.ok, false);
    HRP_CHECK_EQ(bad.error.empty(), false);
}

HRP_TEST(src_explicit_tier_requires_device_support) {
    // 显式档：**采样率**设备不支持 ⇒ 失败（不悄悄换档）
    const SrcTarget ok = hrp::io::choose_src_target(measured_device(), 44100, SrcTier::X8);
    HRP_CHECK_EQ(ok.ok, true);
    HRP_CHECK_EQ(ok.rate, 352800u);
    HRP_CHECK_EQ(ok.ratio_l, 8u);
    HRP_CHECK_EQ(ok.ratio_m, 1u);
    std::vector<ExclusiveFormat> caps{fmt(44100, 32, 0), fmt(48000, 32, 0), fmt(384000, 32, 0)};
    const SrcTarget bad = hrp::io::choose_src_target(caps, 44100, SrcTier::X8);
    HRP_CHECK_EQ(bad.ok, false);
    HRP_CHECK_EQ(bad.error.find("352800") != std::string::npos, true);
    HRP_CHECK_EQ(bad.error.find("不悄悄换档") != std::string::npos, true);
}

HRP_TEST(src_explicit_tier_notes_reduced_valid_bits) {
    // 显式档：**容器**可以降级（老设备），但必须自报
    std::vector<ExclusiveFormat> caps{fmt(352800, 32, 24)};
    const SrcTarget t = hrp::io::choose_src_target(caps, 44100, SrcTier::X8);
    HRP_CHECK_EQ(t.ok, true);
    HRP_CHECK_EQ(t.valid_bits, 24u);
    HRP_CHECK_EQ(t.degraded, true);
    HRP_CHECK_EQ(t.note.find("有效位") != std::string::npos, true);
    // 24 位容器的老设备也走显式档（容器降级到 24，仍然播放）
    std::vector<ExclusiveFormat> caps24{fmt(352800, 24, 0)};
    const SrcTarget t24 = hrp::io::choose_src_target(caps24, 44100, SrcTier::X8);
    HRP_CHECK_EQ(t24.ok, true);
    HRP_CHECK_EQ(t24.bits, 24u);
    HRP_CHECK_EQ(t24.degraded, true);
}

HRP_TEST(src_explicit_16x_tier) {
    // ★ 16× 档（2026-10-19 放出来的开关）★ 计划 §2.1 的档位表本来就有这一行
    // （705.6k / 768k、phases = 16、系数 2,560），当初标"默认不提供"；
    // 现在把开关放出来：**设备支持就升，不支持就按显式档的规矩明确失败**（不悄悄换档）。
    std::vector<ExclusiveFormat> caps{fmt(705600, 32, 0), fmt(44100, 32, 0)};
    const SrcTarget t16 = hrp::io::choose_src_target(caps, 44100, SrcTier::X16);
    HRP_CHECK_EQ(t16.ok, true);
    HRP_CHECK_EQ(t16.rate, 705600u);          // 44.1k × 16
    HRP_CHECK_EQ(t16.ratio_l, 16u);
    HRP_CHECK_EQ(t16.ratio_m, 1u);
    HRP_CHECK_EQ(t16.integer_multiple, true);
    HRP_CHECK_EQ(t16.valid_bits, 32u);
    // 本机设备上限是 384k ⇒ 16× 的目标率不被支持 ⇒ **明确失败**（这正是"不悄悄换档"）
    const SrcTarget bad = hrp::io::choose_src_target(measured_device(), 44100, SrcTier::X16);
    HRP_CHECK_EQ(bad.ok, false);
    HRP_CHECK_EQ(bad.error.find("705600") != std::string::npos, true);
    HRP_CHECK_EQ(bad.error.find("不悄悄换档") != std::string::npos, true);
}

HRP_TEST(src_manual_target_rate_for_asio) {
    // ★ ASIO 只用手动档（2026-10-19 用户口径）★
    // "ASIO 无法实现 src auto，作为功能保留；ASIO 只用手动，不为这个功能扩大开发。"
    unsigned r = 0;
    // 显式档：目标率 = 源率 × 倍数
    HRP_CHECK_EQ(hrp::io::src_manual_target_rate(44100, SrcTier::X2, &r), true);
    HRP_CHECK_EQ(r, 88200u);
    HRP_CHECK_EQ(hrp::io::src_manual_target_rate(48000, SrcTier::X4, &r), true);
    HRP_CHECK_EQ(r, 192000u);
    HRP_CHECK_EQ(hrp::io::src_manual_target_rate(48000, SrcTier::X8, &r), true);
    HRP_CHECK_EQ(r, 384000u);
    HRP_CHECK_EQ(hrp::io::src_manual_target_rate(44100, SrcTier::X16, &r), true);
    HRP_CHECK_EQ(r, 705600u);
    // Off = 不升频；**Auto = ASIO 不支持**（保留项）⇒ 两者都返回 false，调用方据此明确失败
    HRP_CHECK_EQ(hrp::io::src_manual_target_rate(44100, SrcTier::Off, &r), false);
    HRP_CHECK_EQ(hrp::io::src_manual_target_rate(44100, SrcTier::Auto, &r), false);
    // 参数防御：源率为 0 / 空指针 / 溢出
    HRP_CHECK_EQ(hrp::io::src_manual_target_rate(0, SrcTier::X2, &r), false);
    HRP_CHECK_EQ(hrp::io::src_manual_target_rate(44100, SrcTier::X2, nullptr), false);
    HRP_CHECK_EQ(hrp::io::src_manual_target_rate(400000000u, SrcTier::X16, &r), false);  // 溢出
}
// ★ `--src auto` 的整数倍选择（2026-10-21，ASIO 侧 auto 接起来时抽出的纯函数）★
// 顺序固定 16× → 8× → 4× → 2×；只认"**真的可用**"的率。
// 为什么这条要单独测：ASIO 的 `canSampleRate` 会**说谎**（实测 MUSILAND 对 352800 返回 OK，
// 但 set 之后回读是 176400）⇒ 探测改成"设一次再读回"，而"从可用集合里怎么挑"必须与它分开、
// 可单独钉住。牙：把顺序改成 2× 起（或允许非整数倍）⇒ 本用例必须失败。
HRP_TEST(src_auto_integer_multiple_order_and_no_silent_downgrade) {
    using hrp::io::auto_integer_multiple;
    // 典型 44.1k 源，驱动真实可用率（本机 ASIO 探测实测：96000/192000/352800 落不上）
    const std::vector<double> real_asio = {44100.0, 48000.0, 88200.0, 176400.0, 384000.0};
    HRP_CHECK_EQ(auto_integer_multiple(44100, real_asio), 4u);   // 176400（16×/8× 不可用）
    // 8× 可用时优先 8×
    const std::vector<double> up_to_8 = {44100.0, 88200.0, 176400.0, 352800.0};
    HRP_CHECK_EQ(auto_integer_multiple(44100, up_to_8), 8u);
    // 16× 可用时优先 16×
    const std::vector<double> up_to_16 = {44100.0, 352800.0, 705600.0};
    HRP_CHECK_EQ(auto_integer_multiple(44100, up_to_16), 16u);
    // 只有 2× 可用
    HRP_CHECK_EQ(auto_integer_multiple(44100, {44100.0, 88200.0}), 2u);
    // 一个整数倍都没有 ⇒ 0（调用方必须退"源率 = 真旁通"并说明，**不许**自己挑个非整数比）
    HRP_CHECK_EQ(auto_integer_multiple(44100, {44100.0, 48000.0}), 0u);
    // 源率 0 ⇒ 0
    HRP_CHECK_EQ(auto_integer_multiple(0, real_asio), 0u);
}
