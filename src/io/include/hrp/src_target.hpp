#pragma once

// ============================================================================
// SRC 档位与目标格式选择（M3）
// ============================================================================
// 用户口径（2026-10-19，**两次**，后一次覆盖前一次）：
//   · auto = 在「32 位容器 / ≤384 kHz」以内执行请求到的最高规格；
//   · ★ 补充（同日稍后）★：
//     ① **auto 档如果有可能，优先选整数倍**（整数倍 ⇒ 精确多相、系数少、无插值误差）；
//     ② **auto 档自动降级，并显示降级后的状态**（不再"没有 32 位容器就直接失败"）；
//     ③ **为较老的设备兼容 24 位**（容器阶梯要包含 24 位）。
//   ⇒ 合成后的 auto 规则（按优先级）：
//     ① 整数倍优先：取**最大的** k ∈ {2,4,8,16,32}，使 `源率 × k ≤ max_rate` 且设备在该率上有可用容器；
//     ② 没有整数倍可用 ⇒ 取设备支持的、`≤ max_rate` 且 **≥ 源率** 的最高率（不静默降采样）；
//     ③ 连 ② 都没有（设备支持的率全都低于源率）⇒ 目标 = **源率**（即**真旁通**），并说明原因；
//     ④ 容器在该率上按阶梯取最好的一个，**任何降级都写进 `note`**（不变量 3）。
//
// 为什么单独一个纯函数：这段逻辑决定"升到哪个率、用什么容器"，而它**完全由设备能力表 +
// 源格式 + 档位**决定 —— 做成纯函数就能用**合成的能力表**做单元判据（含"只有 24 位的
// 老设备必须降级并说明"这种牙齿），而不必真的插一台那样的设备。
//
// 与本项目不变量的关系：
//   · 不变量 2（要么等于源格式，要么明确失败）：**显式档**（2×/4×/8×）的**采样率**设备不
//     支持时**失败**（不悄悄换档）；但**容器**可以按阶梯降级 —— 那是 auto 与本函数的职责，
//     且**必须自报**降级到了什么；
//   · 不变量 3（必须自报）：`note` 里必须能看出"选了哪一档、为什么、降级了什么、代价是什么"。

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
    // ★ 16×（2026-10-19 用户口径："技术上做了就放出来"）★
    // 计划 §2.1 的档位表本来就有这一行（705.6k / 768k，`phases = 16`，系数 2,560），
    // 当初标"默认不提供"是因为它超出"最高 384k"的目标；现在**把开关放出来**：
    // 设备支持就升，不支持就按显式档的规矩**明确失败**（不悄悄换档）。
    X16,   // 16×
    Auto,  // 整数倍优先 → 否则最高可用率；容器自动降级（都自报）
};

[[nodiscard]] const char* src_tier_name(SrcTier t) noexcept;
// 接受 "off"/"none"、"2x"、"4x"、"8x"、"16x"、"auto"。大小写不敏感。失败返回 false（调用方报用法错误）。
[[nodiscard]] bool parse_src_tier(const std::string& text, SrcTier* out) noexcept;

// ---- 选择结果 ----
struct SrcTarget {
    bool ok = false;
    SrcTier tier = SrcTier::Off;
    unsigned rate = 0;          // 目标采样率（Off 或"设备不支持更高"时 = 源率）
    unsigned bits = 0;          // **容器**位宽
    unsigned valid_bits = 0;    // 有效位（0 = 与容器相同）
    bool is_float = false;
    unsigned ratio_l = 0;       // 目标 : 源 = L : M（约分后）
    unsigned ratio_m = 0;
    bool integer_multiple = false;  // 目标率是否是源率的整数倍（⇒ 精确多相、系数少）
    bool degraded = false;          // 容器（或规则）是否发生了**降级**
    std::string note;           // 选择/降级/代价说明（自报用；空 = 与请求一致且无特别之处）
    std::string error;          // ok=false 时的原因
};

// 在给定的设备独占能力表里挑 SRC 目标格式。
//   · `supported` 来自 `probe_endpoint_capabilities().exclusive_supported`；
//   · `source_rate` 是**源**采样率；
//   · `max_rate` 是 auto 的额外上限：**0 = 不设上限**（默认）。
//     ★ 2026-10-25 用户口径：去掉原来的 384000 硬上限，改为"设备能力范围内最高" ★
//     原来的 384k 是我们自己的假设（"32 位 / 384k"），不是设备事实：
//     实际可达 705.6k / 768k 的 DAC 被这条假设挡在了外面。
//     现在真正的上限只由 `supported`（设备真的接受的格式）决定。
[[nodiscard]] SrcTarget choose_src_target(const std::vector<ExclusiveFormat>& supported,
                                         unsigned source_rate, SrcTier tier,
                                         unsigned max_rate = 0);

// ★ ASIO 路径：**只支持显式档**（2026-10-19 用户口径）★
//   "之前提到的 ASIO 无法实现 src auto，作为功能保留；ASIO 只用手动，不为这个功能扩大开发。"
// ⇒ 本函数把这条策略收在**一处**（可判据）：
//   · 显式档（2×/4×/8×/16×）：目标率 = 源率 × 倍数，**直接交给驱动**；
//     驱动不接受就在 `start()` 之后**读回**时明确失败（ASIO 没有 WASAPI 那种能力枚举，
//     所以"能不能升"只能在设置之后才知道 —— 这不是我们扩大开发的理由）。
//   · `Off`：返回 false（调用方按"不升频"处理）。
//   · `Auto`：**返回 false** —— 注意这是**本函数**的边界：ASIO 的 auto 由调用方用\n//     "设一次再读回"（`asio::probe_driver_rates`，2026-10-21 已实现）自己算，算完再以显式档传进来。
//     （绝不静默退化成某个显式档）。
// 溢出（源率 × 倍数超过 unsigned）同样返回 false。
[[nodiscard]] bool src_manual_target_rate(unsigned source_rate, SrcTier tier,
                                          unsigned* out_rate) noexcept;

// ★ `--src auto` 的整数倍选择（2026-10-21 抽成纯函数，便于判据）★
// 在**真正可用**的采样率里，按 16× → 8× → 4× → 2× 的顺序取**第一个**整数倍，返回倍数（0 = 一个都没有）。
// 语义要点（与 main 的自报一致）：
//   · 顺序固定为**从大到小**（用户口径：整数倍越大越好，但必须真的可用）；
//   · "可用"由调用方给（WASAPI 用能力枚举；ASIO 用"设一次再读回"的探测 —— 见
//     `asio::probe_driver_rates`，只信 canSampleRate 会选到跑不起来的档，实测过）；
//   · **不静默降级**：返回 0 时调用方必须退到"源率 = 真旁通"并说明，而不是自己挑个别的档。
[[nodiscard]] unsigned auto_integer_multiple(unsigned source_rate,
                                             const std::vector<double>& usable_rates) noexcept;

}  // namespace hrp::io
