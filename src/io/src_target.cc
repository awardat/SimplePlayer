// SRC 档位与目标格式选择（规则见头文件；2026-10-19 按用户口径改过一版）

#include <hrp/src_target.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <numeric>

namespace hrp::io {

const char* src_tier_name(SrcTier t) noexcept {
    switch (t) {
        case SrcTier::Off: return "直通";
        case SrcTier::X2: return "2×";
        case SrcTier::X4: return "4×";
        case SrcTier::X8: return "8×";
        case SrcTier::X16: return "16×";
        case SrcTier::Auto: return "自动（整数倍优先；容器可降级）";
    }
    return "未知";
}

bool parse_src_tier(const std::string& text, SrcTier* out) noexcept {
    std::string s;
    s.reserve(text.size());
    for (const char c : text) {
        s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (s == "off" || s == "none") { *out = SrcTier::Off; return true; }
    if (s == "2x") { *out = SrcTier::X2; return true; }
    if (s == "4x") { *out = SrcTier::X4; return true; }
    if (s == "8x") { *out = SrcTier::X8; return true; }
    if (s == "16x") { *out = SrcTier::X16; return true; }
    if (s == "auto") { *out = SrcTier::Auto; return true; }
    return false;
}

namespace {

[[nodiscard]] unsigned effective_valid(const ExclusiveFormat& f) noexcept {
    return f.valid_bits == 0 ? f.bits : f.valid_bits;
}

// ---- 容器阶梯（越靠前越好）----
// ★ 2026-10-19 用户口径：**为较老的设备兼容 24 位** ⇒ 阶梯必须包含 24 位容器与 16 位。
// 每一级的"损失"写进 note（不变量 3：降级必须自报）。
struct Rung {
    unsigned bits;
    unsigned valid;
    const char* label;
};
constexpr Rung kLadder[] = {
    {32, 32, "32 位容器 + 32 位有效"},
    {32, 24, "32 位容器 + 24 位有效（低 8 位恒 0）"},
    {24, 24, "24 位容器（老设备）"},
    {16, 16, "16 位容器（兼容性最优先）"},
};

// 在给定采样率上按阶梯取最好的容器。返回命中的阶梯下标，-1 = 该率上没有任何可用容器。
[[nodiscard]] int pick_rung_at(const std::vector<ExclusiveFormat>& v, unsigned rate,
                               unsigned* bits, unsigned* valid) noexcept {
    for (std::size_t i = 0; i < sizeof(kLadder) / sizeof(kLadder[0]); ++i) {
        const Rung& r = kLadder[i];
        for (const ExclusiveFormat& f : v) {
            if (f.rate != rate || f.channels != 2 || f.is_float) { continue; }
            if (f.bits != r.bits || effective_valid(f) != r.valid) { continue; }
            *bits = f.bits;
            *valid = effective_valid(f);
            return static_cast<int>(i);
        }
    }
    return -1;
}

// 设备在该率上是否有任何可用容器（用 0 号阶梯探测，仅判断"有没有"）
[[nodiscard]] bool rate_usable(const std::vector<ExclusiveFormat>& v, unsigned rate) noexcept {
    unsigned b = 0, vb = 0;
    return pick_rung_at(v, rate, &b, &vb) >= 0;
}

[[nodiscard]] std::string describe_available(const std::vector<ExclusiveFormat>& v) {
    std::vector<unsigned> rates;
    for (const ExclusiveFormat& f : v) {
        if (f.channels == 2 && std::find(rates.begin(), rates.end(), f.rate) == rates.end()) {
            rates.push_back(f.rate);
        }
    }
    std::sort(rates.begin(), rates.end());
    std::string out;
    char buf[64] = {};
    for (const unsigned r : rates) {
        std::snprintf(buf, sizeof(buf), "%s%u", out.empty() ? "" : "/", r);
        out += buf;
    }
    return out.empty() ? "（无 2 声道独占格式）" : out;
}

void reduce_ratio(unsigned target, unsigned source, unsigned* l, unsigned* m) noexcept {
    const unsigned g = std::gcd(target, source);
    *l = target / g;
    *m = source / g;
}

// 降级说明（阶梯 > 0 时必须有；这是"显示降级后的状态"的落地）
[[nodiscard]] std::string degrade_note(int rung, unsigned bits, unsigned valid) {
    if (rung <= 0) { return {}; }
    char buf[256] = {};
    std::snprintf(buf, sizeof(buf),
                  "容器降级：该采样率上设备不接受 32 位有效，已取「%s」——"
                  "实际可用动态范围由**有效位 %u** 决定（不再是 32 位）",
                  kLadder[rung].label, valid);
    (void)bits;
    return buf;
}

}  // namespace

SrcTarget choose_src_target(const std::vector<ExclusiveFormat>& supported, unsigned source_rate,
                            SrcTier tier, unsigned max_rate) {
    SrcTarget r;
    r.tier = tier;
    if (source_rate == 0) {
        r.error = "源采样率必须为正";
        return r;
    }
    if (tier == SrcTier::Off) {
        r.ok = true;
        r.rate = source_rate;
        r.ratio_l = 1;
        r.ratio_m = 1;
        return r;
    }

    unsigned rate = 0;
    // ★ max_rate == 0 ⇒ 不设额外上限 ★（2026-10-25 用户口径：能力范围内最高）
    const bool unlimited = (max_rate == 0);
    if (tier == SrcTier::Auto) {
        // ① 整数倍优先（用户口径 2026-10-19）：取**最大的** k，使 源率×k ≤ 上限 且设备可用
        for (unsigned k = 32; k >= 2; k /= 2) {
            const unsigned cand = source_rate * k;
            if (!unlimited && cand > max_rate) { continue; }
            if (rate_usable(supported, cand)) {
                rate = cand;
                r.integer_multiple = true;
                break;
            }
        }
        if (rate == 0) {
            // ② 没有整数倍 ⇒ 取设备支持的、上限内且 **≥ 源率** 的最高率（不静默降采样）
            for (const ExclusiveFormat& f : supported) {
                if (f.channels != 2 || f.rate < source_rate) { continue; }
                if (!unlimited && f.rate > max_rate) { continue; }
                if (!rate_usable(supported, f.rate)) { continue; }
                if (f.rate > rate) { rate = f.rate; }
            }
            if (rate != 0) {
                r.degraded = true;
                char buf[256] = {};
                if (unlimited) {
                    std::snprintf(buf, sizeof(buf),
                                  "没有可用的整数倍（源率 %u 的 2/4/8/16/32 倍都不在设备支持内）⇒ "
                                  "取不低于源率的最高可用率 %u（非整数比会让 phases 变大、系数变多）",
                                  source_rate, rate);
                } else {
                    std::snprintf(buf, sizeof(buf),
                                  "没有可用的整数倍（源率 %u 的 2/4/8/16/32 倍都不在设备支持内）⇒ "
                                  "取 ≤%u 且不低于源率的最高可用率 %u（非整数比会让 phases 变大、系数变多）",
                                  source_rate, max_rate, rate);
                }
                r.note = buf;
            }
        }
        if (rate == 0) {
            // ③ 设备支持的率全都低于源率 ⇒ 不做升频：目标 = 源率（真旁通），并说明
            if (rate_usable(supported, source_rate)) {
                r.ok = true;
                r.rate = source_rate;
                r.ratio_l = 1;
                r.ratio_m = 1;
                r.degraded = true;
                char buf[256] = {};
                std::snprintf(buf, sizeof(buf),
                              "设备在独占模式下没有任何高于源率（%u Hz）的可用格式 ⇒ "
                              "auto 解析为**源率**，即**真旁通**（不建滤波器、不卷积、不引入延迟）",
                              source_rate);
                r.note = buf;
                return r;
            }
            char buf[320] = {};
            std::snprintf(buf, sizeof(buf),
                          "auto 找不到可用目标：设备支持的 2 声道采样率是 %s，"
                          "而源率 %u Hz 本身也不在其中。请改档位或换端点",
                          describe_available(supported).c_str(), source_rate);
            r.error = buf;
            return r;
        }
    } else {
        // 显式档：**采样率**必须被支持（不悄悄换档）；**容器**可降级（并自报）
        const unsigned mult = (tier == SrcTier::X2)   ? 2u
                              : (tier == SrcTier::X4) ? 4u
                              : (tier == SrcTier::X8) ? 8u
                                                      : 16u;
        rate = source_rate * mult;
        if (!rate_usable(supported, rate)) {
            char buf[320] = {};
            std::snprintf(buf, sizeof(buf),
                          "%u× 档要求 %u Hz，但该端点在独占模式下不接受它（或该率上没有任何 2 声道 "
                          "PCM 容器）。设备支持的 2 声道采样率：%s。（**不悄悄换档**：请改档位或换端点）",
                          mult, rate, describe_available(supported).c_str());
            r.error = buf;
            return r;
        }
        r.integer_multiple = true;
    }

    unsigned bits = 0, valid = 0;
    const int rung = pick_rung_at(supported, rate, &bits, &valid);
    if (rung < 0) {
        char buf[320] = {};
        std::snprintf(buf, sizeof(buf), "目标率 %u Hz 上没有可用的 2 声道 PCM 容器（设备支持：%s）",
                      rate, describe_available(supported).c_str());
        r.error = buf;
        return r;
    }
    r.ok = true;
    r.rate = rate;
    r.bits = bits;
    r.valid_bits = valid;
    r.is_float = false;
    reduce_ratio(rate, source_rate, &r.ratio_l, &r.ratio_m);

    const std::string dn = degrade_note(rung, bits, valid);
    if (!dn.empty()) {
        r.degraded = true;
        r.note = r.note.empty() ? dn : (r.note + "；" + dn);
    }
    // auto 且走了整数倍：把"为什么这条更省"说清楚（用户口径：优先整数倍）
    if (tier == SrcTier::Auto && r.integer_multiple && r.ratio_m == 1 && r.ratio_l >= 2) {
        char buf[256] = {};
        if (max_rate == 0) {
            std::snprintf(buf, sizeof(buf),
                          "auto 选了整数倍 %u×（%u Hz）⇒ phases = L = %u，精确多相、系数最少；"
                          "上限不设（以设备能力为准）",
                          r.ratio_l, r.rate, r.ratio_l);
        } else {
            std::snprintf(buf, sizeof(buf),
                          "auto 选了整数倍 %u×（%u Hz）⇒ phases = L = %u，精确多相、系数最少；"
                          "若改取上限 %u Hz 会变成非整数比（phases 大得多、系数成倍增加）",
                          r.ratio_l, r.rate, r.ratio_l, max_rate);
        }
        r.note = r.note.empty() ? buf : (r.note + "；" + buf);
    }
    return r;
}

bool src_manual_target_rate(unsigned source_rate, SrcTier tier, unsigned* out_rate) noexcept {
    if (out_rate == nullptr || source_rate == 0) {
        return false;
    }
    unsigned mult = 0;
    switch (tier) {
        case SrcTier::X2: mult = 2; break;
        case SrcTier::X4: mult = 4; break;
        case SrcTier::X8: mult = 8; break;
        case SrcTier::X16: mult = 16; break;
        // Off = 不升频；Auto = **ASIO 不支持**（保留项，不为它扩大开发）⇒ 都返回 false
        case SrcTier::Off:
        case SrcTier::Auto: return false;
    }
    const unsigned long long want =
        static_cast<unsigned long long>(source_rate) * static_cast<unsigned long long>(mult);
    if (want > 0xFFFFFFFFull) {
        return false;
    }
    *out_rate = static_cast<unsigned>(want);
    return true;
}

// ★ `--src auto` 的整数倍选择（纯函数；判据见 tests/test_src_target.cpp）★
// 顺序固定 16× → 8× → 4× → 2×；只认调用方给的"真正可用"的率；都不匹配就返回 0（不静默降级）。
unsigned auto_integer_multiple(unsigned source_rate,
                               const std::vector<double>& usable_rates) noexcept {
    if (source_rate == 0) {
        return 0;
    }
    for (unsigned k = 16; k >= 2; k /= 2) {
        const unsigned long long want =
            static_cast<unsigned long long>(source_rate) * static_cast<unsigned long long>(k);
        if (want > 0xFFFFFFFFull) {
            continue;
        }
        for (const double r : usable_rates) {
            if (static_cast<double>(want) == r) {
                return k;
            }
        }
    }
    return 0;
}

}  // namespace hrp::io
