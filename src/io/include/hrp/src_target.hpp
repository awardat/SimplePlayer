#pragma once

// ============================================================================
// SRC 档位与目标格式选择（M3）
// ============================================================================
// 用户口径（2026-10-19）：**auto = 在「32 位容器 / ≤384 kHz」以内，执行请求到的最高规格。**
//
// 为什么单独一个纯函数：这段逻辑决定"升到哪个率、用什么容器"，而它**完全由设备能力表 +
// 源格式 + 档位**决定 —— 做成纯函数就能用**合成的能力表**做单元判据（含"只支持 16 位的设备
// 必须明确失败"这种牙齿），而不必真的插一台那样的设备。
//
// 与本项目不变量的关系：
//   · 不变量 2（要么等于源格式，要么明确失败）：设备不接受目标格式时**失败**，不悄悄换档、
//     不悄悄退容器；
//   · 不变量 3（必须自报）：`note` 里必须能看出"选了哪一档、为什么、代价是什么"
//     （例：auto 选 384k 时要说清它比 352.8k 贵多少）。

#include <string>
#include <vector>

#include <hrp/wasapi_pcm.hpp>

namespace hrp::io {

// ---- 档位 ----
enum class SrcTier {
    Off,   // 直通（= 源率）；**真旁通**，见 README §0「关闭 = 真旁通」
    X2,    // 2×
    X4,    // 4×
    X8,    // 8×
    Auto,  // 在 32 位容器 / ≤ max_rate 内取设备接受的**最高**规格
};

[[nodiscard]] const char* src_tier_name(SrcTier t) noexcept;
// 接受 "off"/"none"、"2x"、"4x"、"8x"、"auto"。大小写不敏感。失败返回 false（调用方报用法错误）。
[[nodiscard]] bool parse_src_tier(const std::string& text, SrcTier* out) noexcept;

// ---- 选择结果 ----
struct SrcTarget {
    bool ok = false;
    SrcTier tier = SrcTier::Off;
    unsigned rate = 0;          // 目标采样率（Off 时 = 源率）
    unsigned bits = 0;          // **容器**位宽
    unsigned valid_bits = 0;    // 有效位（0 = 与容器相同）
    bool is_float = false;
    unsigned ratio_l = 0;       // 目标 : 源 = L : M（约分后）
    unsigned ratio_m = 0;
    std::string note;           // 选择/代价说明（自报用；空 = 与请求一致且无特别之处）
    std::string error;          // ok=false 时的原因
};

// 在给定的设备独占能力表里挑 SRC 目标格式。
//   · `supported` 来自 `probe_endpoint_capabilities().exclusive_supported`
//     （或 `candidate_pcm_formats()` 的探测结果）；
//   · `source_rate` 是**源**采样率；
//   · `max_rate` 是 auto 的上限（默认 384000，即"32/384"里的 384）。
// 规则：
//   Off  ⇒ rate = source_rate，容器沿用 `source_bits` 对应的能力项（用于自报）；不需要设备支持升频。
//   X2/4/8 ⇒ rate = source_rate × 倍数；设备必须接受该率的 32 位容器（优先 32 有效，其次 32/24有效）；
//             不接受 ⇒ **失败**（不悄悄换档）。
//   Auto ⇒ 在 `rate ≤ max_rate` 且容器为 32 位的项里取**最高 rate**；
//             同 rate 下优先"32 位有效"，其次"32 容器 + 24 有效"；
//             没有任何 32 位容器项 ⇒ **失败**并说明设备实际支持什么。
[[nodiscard]] SrcTarget choose_src_target(const std::vector<ExclusiveFormat>& supported,
                                         unsigned source_rate, SrcTier tier,
                                         unsigned max_rate = 384000);

}  // namespace hrp::io
