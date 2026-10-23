// "DSD 载体" 自报的判据（2026-10-23 用户实测后加）。
//
// 为什么要有这一条：`--list` 曾把 FiiO Q series（**没有 DSD 能力**的卡）报成
// "DoP64 可用 / DoP128 可用"。根因是我们把**必要条件**（端点有 176.4k/24 容器）
// 说成了结论（设备会解码 DoP）。从 WASAPI 端点能力**无法**知道 DAC 是否认 DoP ——
// 那是固件的事。所以自报只能说"**载体**可用（必要不充分）"。
//
// 这条用例咬的就是这个措辞与语义：再有人把它改回"可用"，用例必须失败。
#include <hrp/wasapi_pcm.hpp>

#include <string>
#include <vector>

#include "test_framework.hpp"

namespace io = hrp::io;

namespace {

io::ExclusiveFormat fmt(unsigned rate, unsigned bits, unsigned valid) {
    io::ExclusiveFormat f{};
    f.rate = rate;
    f.channels = 2;
    f.bits = bits;
    f.valid_bits = valid;
    f.is_float = false;
    return f;
}

}  // namespace

// ① 有 176.4k/24 与 352.8k/24 载体 ⇒ 可以说"载体可用"，但**必须**带上"必要不充分"的限定
HRP_TEST(dsd_carrier_note_is_necessary_not_sufficient) {
    io::EndpointCapabilities caps{};
    caps.probed = true;
    caps.exclusive_supported = {fmt(176400, 24, 0), fmt(352800, 24, 0)};
    const io::DsdCarrierSupport s = io::evaluate_dsd_carriers(caps);
    HRP_CHECK(s.dop64);
    HRP_CHECK(s.dop128);
    HRP_CHECK(!s.native);                       // WASAPI 无标准容器，永远不猜支持
    HRP_CHECK(s.note.find("载体") != std::string::npos);
    HRP_CHECK(s.note.find("必要不充分") != std::string::npos);
    // 关键：不许出现"承诺设备会解码"的说法
    HRP_CHECK(s.note.find("DoP64 可用") == std::string::npos);
    HRP_CHECK(s.note.find("设备是否解码 DoP") != std::string::npos);
}

// ② 连 176.4k/24 都没有 ⇒ 明确说"载体不可用"（连必要条件都不满足）
HRP_TEST(dsd_carrier_missing_container) {
    io::EndpointCapabilities caps{};
    caps.probed = true;
    caps.exclusive_supported = {fmt(48000, 24, 0), fmt(96000, 32, 24)};
    const io::DsdCarrierSupport s = io::evaluate_dsd_carriers(caps);
    HRP_CHECK(!s.dop64);
    HRP_CHECK(!s.dop128);
    HRP_CHECK(!s.native);
    HRP_CHECK(s.note.find("载体不可用") != std::string::npos);
}

// ③ 只有 16 位容器不算（DoP 要 24 位字）—— 这是"必要条件"的边界
HRP_TEST(dsd_carrier_requires_24bit_container) {
    io::EndpointCapabilities caps{};
    caps.probed = true;
    caps.exclusive_supported = {fmt(176400, 16, 0), fmt(352800, 16, 0)};
    const io::DsdCarrierSupport s = io::evaluate_dsd_carriers(caps);
    HRP_CHECK(!s.dop64);
    HRP_CHECK(!s.dop128);
}

// ④ 探测失败（没 probed）⇒ 说"未知"，不是"可用"也不是"不可用"
HRP_TEST(dsd_carrier_unknown_when_not_probed) {
    io::EndpointCapabilities caps{};
    caps.probed = false;
    const io::DsdCarrierSupport s = io::evaluate_dsd_carriers(caps);
    HRP_CHECK(!s.native);
    HRP_CHECK(s.note.find("未知") != std::string::npos);
}
