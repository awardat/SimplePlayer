// SRC 档位与目标格式选择（见头文件的口径说明）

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
        case SrcTier::Auto: return "自动（32/384 内取最高）";
    }
    return "未知";
}

bool parse_src_tier(const std::string& text, SrcTier* out) noexcept {
    std::string s;
    s.reserve(text.size());
    for (const char c : text) { s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c)))); }
    if (s == "off" || s == "none") { *out = SrcTier::Off; return true; }
    if (s == "2x") { *out = SrcTier::X2; return true; }
    if (s == "4x") { *out = SrcTier::X4; return true; }
    if (s == "8x") { *out = SrcTier::X8; return true; }
    if (s == "auto") { *out = SrcTier::Auto; return true; }
    return false;
}

namespace {

// 容器是不是 32 位（"32 位容器"是 auto 的硬要求）
[[nodiscard]] bool is_32_container(const ExclusiveFormat& f) noexcept {
    return !f.is_float && f.bits == 32;
}

// 有效位：0 与 bits 相同 ⇒ 归一化成 bits
[[nodiscard]] unsigned effective_valid(const ExclusiveFormat& f) noexcept {
    return f.valid_bits == 0 ? f.bits : f.valid_bits;
}

// 同率下 32 位容器的偏好：先"32 位有效"，再"32 容器 + 24 有效"
[[nodiscard]] bool better_32(const ExclusiveFormat& a, const ExclusiveFormat& b) noexcept {
    return effective_valid(a) > effective_valid(b);
}

// 在能力表里找 (rate, 32 位容器) 的最佳项；找不到返回 nullptr
[[nodiscard]] const ExclusiveFormat* best_32_at(const std::vector<ExclusiveFormat>& v,
                                                unsigned rate) noexcept {
    const ExclusiveFormat* best = nullptr;
    for (const ExclusiveFormat& f : v) {
        if (f.rate != rate || f.channels != 2 || !is_32_container(f)) { continue; }
        if (best == nullptr || better_32(f, *best)) { best = &f; }
    }
    return best;
}

[[nodiscard]] std::string describe_available(const std::vector<ExclusiveFormat>& v) {
    // 只列 2 声道的最高几项，避免刷屏；重点是让用户知道"设备到底支持什么"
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

// 约分 source:target = L:M
void reduce_ratio(unsigned target, unsigned source, unsigned* l, unsigned* m) noexcept {
    const unsigned g = std::gcd(target, source);
    *l = target / g;
    *m = source / g;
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
        // 直通：目标 = 源率。这里只做自报（真正的容器由既有协商决定）
        r.ok = true;
        r.rate = source_rate;
        r.ratio_l = 1;
        r.ratio_m = 1;
        return r;
    }
    if (tier == SrcTier::Auto) {
        unsigned best_rate = 0;
        const ExclusiveFormat* best = nullptr;
        for (const ExclusiveFormat& f : supported) {
            if (f.channels != 2 || !is_32_container(f) || f.rate == 0 || f.rate > max_rate) { continue; }
            if (f.rate > best_rate || (f.rate == best_rate && best != nullptr && better_32(f, *best))) {
                best_rate = f.rate;
                best = &f;
            }
        }
        if (best == nullptr) {
            char buf[256] = {};
            std::snprintf(buf, sizeof(buf),
                          "auto 要求「32 位容器 + ≤%u Hz」，但该端点在独占模式下没有这样的格式。"
                          "设备实际支持 2 声道格式的采样率：%s。"
                          "（本项目**不静默降级**：请显式指定档位，或换一个支持 32 位容器的端点）",
                          max_rate, describe_available(supported).c_str());
            r.error = buf;
            return r;
        }
        r.ok = true;
        r.rate = best->rate;
        r.bits = best->bits;
        r.valid_bits = effective_valid(*best);
        r.is_float = best->is_float;
        reduce_ratio(r.rate, source_rate, &r.ratio_l, &r.ratio_m);
        // 代价说明：auto 取"最高"，但那不一定是"最省"的路
        char buf[256] = {};
        std::snprintf(buf, sizeof(buf),
                      "auto 取设备接受的最高规格：%u Hz（32 位容器 + %u 位有效）⇒ 比值 %u/%u。"
                      "注意这是**代价最高**的一条路（系数 = phases × taps，非整数比时 phases 会很大）；"
                      "若设备也支持整数倍档（如 44.1k→352.8k 的 8×），那条路的系数少得多",
                      r.rate, r.valid_bits, r.ratio_l, r.ratio_m);
        r.note = buf;
        return r;
    }
    // X2 / X4 / X8
    const unsigned mult = (tier == SrcTier::X2) ? 2u : (tier == SrcTier::X4 ? 4u : 8u);
    const unsigned want = source_rate * mult;
    const ExclusiveFormat* best = best_32_at(supported, want);
    if (best == nullptr) {
        char buf[256] = {};
        std::snprintf(buf, sizeof(buf),
                      "%u× 档要求 %u Hz 的 32 位容器，但该端点在独占模式下不接受它。"
                      "设备实际支持 2 声道格式的采样率：%s。（**不悄悄换档**：请改档位或换端点）",
                      mult, want, describe_available(supported).c_str());
        r.error = buf;
        return r;
    }
    r.ok = true;
    r.rate = best->rate;
    r.bits = best->bits;
    r.valid_bits = effective_valid(*best);
    r.is_float = best->is_float;
    reduce_ratio(r.rate, source_rate, &r.ratio_l, &r.ratio_m);
    if (r.valid_bits != r.bits) {
        char buf[128] = {};
        std::snprintf(buf, sizeof(buf), "容器 %u 位但**有效位只有 %u**（低 %u 位恒 0）—— 与 32 位有效相比会损失动态范围",
                      r.bits, r.valid_bits, r.bits - r.valid_bits);
        r.note = buf;
    }
    return r;
}

}  // namespace hrp::io
