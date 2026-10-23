// DSD 载体判定的判据（M4-U2，Q-1 的可判据部分）
//
// 口径（写死在 wasapi_pcm.hpp，这里逐条钉住）：
//   DoP64 **载体**可用 ⇔ 端点接受 **176.4k、≥24 有效位、≥2 声道**（必要条件，不充分）
//   DoP128 同理 ⇔ 352.8k
//   native DSD 在 WASAPI 上无标准容器 ⇒ 恒 false
//
// 牙在哪：
//   · **176.4k 但只有 16 位** ⇒ 必须判"不可用"（若实现只看采样率，这条会错）
//   · **32 位容器 + 24 位有效** ⇒ 必须判"可用"（若实现只看容器或只看 valid_bits 之一，会错）
//   · 未探测的端点 ⇒ 必须报"未知"，不能报"不可用"或"可用"

#include "test_framework.hpp"

#include <hrp/wasapi_pcm.hpp>

namespace {
using hrp::io::DsdCarrierSupport;
using hrp::io::EndpointCapabilities;
using hrp::io::ExclusiveFormat;

EndpointCapabilities make_caps(bool probed, std::vector<ExclusiveFormat> fmts) {
    EndpointCapabilities c;
    c.device_id = "fixture";
    c.probed = probed;
    c.exclusive_supported = std::move(fmts);
    return c;
}
ExclusiveFormat fmt(unsigned rate, unsigned bits, unsigned valid, bool is_float = false) {
    ExclusiveFormat f;
    f.rate = rate;
    f.channels = 2;
    f.bits = bits;
    f.valid_bits = valid;
    f.is_float = is_float;
    return f;
}
}  // namespace

HRP_TEST(dsd_carriers_dop64_needs_176k24) {
    const auto caps = make_caps(true, {fmt(44100, 16, 0), fmt(176400, 24, 0), fmt(352800, 32, 24)});
    const DsdCarrierSupport s = hrp::io::evaluate_dsd_carriers(caps);
    HRP_CHECK_EQ(s.dop64, true);
    HRP_CHECK_EQ(s.dop128, true);      // 32 容器 / 24 有效 ⇒ 也算可用 ✓
    HRP_CHECK_EQ(s.native, false);     // WASAPI 恒 false
    HRP_CHECK_EQ(s.note.empty(), false);
}

HRP_TEST(dsd_carriers_rejects_low_bit_depth_despite_rate) {
    // 176.4k 但**容器只有 16 位** ⇒ 不可用
    {
        const auto caps = make_caps(true, {fmt(176400, 16, 0)});
        const DsdCarrierSupport s = hrp::io::evaluate_dsd_carriers(caps);
        HRP_CHECK_EQ(s.dop64, false);
        HRP_CHECK_EQ(s.dop128, false);
    }
    // ★ 真正的牙：**32 位容器 + 只有 16 位有效** ⇒ 也必须判不可用 ★
    //   （只看容器位宽的实现会放行 —— 这正是本判据要抓的错）
    {
        const auto caps = make_caps(true, {fmt(176400, 32, 16)});
        const DsdCarrierSupport s = hrp::io::evaluate_dsd_carriers(caps);
        HRP_CHECK_EQ(s.dop64, false);
    }
    // 对照：32 容器 + 24 有效 ⇒ 可用
    {
        const auto caps = make_caps(true, {fmt(176400, 32, 24)});
        const DsdCarrierSupport s = hrp::io::evaluate_dsd_carriers(caps);
        HRP_CHECK_EQ(s.dop64, true);
    }
}

HRP_TEST(dsd_carriers_none_when_only_96k) {
    const auto caps = make_caps(true, {fmt(44100, 16, 0), fmt(96000, 24, 0)});
    const DsdCarrierSupport s = hrp::io::evaluate_dsd_carriers(caps);
    HRP_CHECK_EQ(s.dop64, false);
    HRP_CHECK_EQ(s.dop128, false);
    HRP_CHECK_EQ(s.note.find("DoP 载体不可用") != std::string::npos, true);   // 2026-10-23 措辞更正：说"载体"而不是承诺"设备会解码"
}

HRP_TEST(dsd_carriers_unprobed_is_unknown_not_false_alarm) {
    // 未探测 ⇒ 必须报"未知"（note 里说清楚），而不是让调用方以为"设备不支持"
    const auto caps = make_caps(false, {});
    const DsdCarrierSupport s = hrp::io::evaluate_dsd_carriers(caps);
    HRP_CHECK_EQ(s.dop64, false);
    HRP_CHECK_EQ(s.note.find("未知") != std::string::npos, true);
}

HRP_TEST(dsd_carriers_ignores_float_formats) {
    // 浮点格式不是 DoP 载体 ⇒ 即使 176.4k/32 浮点也不能算 DoP64 可用
    const auto caps = make_caps(true, {fmt(176400, 32, 0, true)});
    const DsdCarrierSupport s = hrp::io::evaluate_dsd_carriers(caps);
    HRP_CHECK_EQ(s.dop64, false);
}
