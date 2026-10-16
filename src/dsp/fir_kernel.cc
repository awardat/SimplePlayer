// HRPlayer —— FIR 点积内核实现
//
// 注意：本文件**不能有 include guard**，因为 hwy/foreach_target.h 会把本文件
// 为每个编译目标重新包含一次（这正是"单套源码 + 多目标编译"的机制）。

#include "hrp/fir_kernel.hpp"

#include <cstdlib>

#ifndef HWY_TARGET_INCLUDE
#define HWY_TARGET_INCLUDE "fir_kernel.cc"
#endif

// Highway 头文件在 -Wconversion/-Wpedantic 下会产生噪音，这里局部收敛
#if defined(__GNUC__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wconversion"
#  pragma GCC diagnostic ignored "-Wsign-conversion"
#  pragma GCC diagnostic ignored "-Wpedantic"
#endif
#include "hwy/foreach_target.h"
#include "hwy/highway.h"
#include "hwy/targets.h"
#if defined(__GNUC__)
#  pragma GCC diagnostic pop
#endif

// ---------------------------------------------------------------------
// 每个目标一次：定义实现本体
// ---------------------------------------------------------------------
HWY_BEFORE_NAMESPACE();
namespace hrp {
namespace dsp {
namespace HWY_NAMESPACE {

double FirDot(const double* HWY_RESTRICT coeffs, const double* HWY_RESTRICT input,
              std::size_t n) {
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::ScalableTag<double> d;
    const std::size_t lanes = hn::Lanes(d);

    auto acc = hn::Zero(d);
    std::size_t i = 0;
    for (; i + lanes <= n; i += lanes) {
        acc = hn::MulAdd(hn::LoadU(d, coeffs + i), hn::LoadU(d, input + i), acc);
    }
    double sum = hn::ReduceSum(d, acc);
    for (; i < n; ++i) {  // 尾部：非向量宽整数倍
        sum += coeffs[i] * input[i];
    }
    return sum;
}

void FirBlock(const double* HWY_RESTRICT coeffs, std::size_t taps,
              const double* HWY_RESTRICT input, std::size_t count,
              double* HWY_RESTRICT out) {
    for (std::size_t k = 0; k < count; ++k) {
        out[k] = FirDot(coeffs, input + k, taps);
    }
}

// 让每个目标的实现"自报家门"：Highway 没有公开"当前选中哪个目标"的查询
// （ChosenTarget 只暴露 GetIndex），因此由被派发到的实现返回自身的 HWY_TARGET，
// 这样得到的正是**实际执行的那一档**，不依赖任何内部表顺序。
long long TargetId() { return static_cast<long long>(HWY_TARGET); }

// 一次处理 U 个向量（U×lanes 个输出）：系数每抽头只加载一次，复用到所有输出向量。
//
// **累加器必须是具名局部变量**，不能用 `Vec acc[U]` + 运行期下标循环 ——
// 后者可能被放到栈上，导致每抽头额外的 load/store，实测会让短抽头性能掉一半以上。
HWY_INLINE void BlockPass4(hwy::HWY_NAMESPACE::ScalableTag<double> d,
                           const double* HWY_RESTRICT coeffs, std::size_t taps,
                           const double* HWY_RESTRICT window, std::size_t n,
                           double* HWY_RESTRICT out, std::size_t j_begin, std::size_t j_end) {
    namespace hn = hwy::HWY_NAMESPACE;
    const std::size_t lanes = hn::Lanes(d);
    using V = decltype(hn::Zero(d));

    V a0 = hn::Zero(d);
    V a1 = hn::Zero(d);
    V a2 = hn::Zero(d);
    V a3 = hn::Zero(d);
    for (std::size_t j = j_begin; j < j_end; ++j) {
        const V cv = hn::Set(d, coeffs[taps - 1 - j]);
        const double* p = window + n + j;
        a0 = hn::MulAdd(cv, hn::LoadU(d, p), a0);
        a1 = hn::MulAdd(cv, hn::LoadU(d, p + lanes), a1);
        a2 = hn::MulAdd(cv, hn::LoadU(d, p + 2 * lanes), a2);
        a3 = hn::MulAdd(cv, hn::LoadU(d, p + 3 * lanes), a3);
    }
    hn::StoreU(a0, d, out + n);
    hn::StoreU(a1, d, out + n + lanes);
    hn::StoreU(a2, d, out + n + 2 * lanes);
    hn::StoreU(a3, d, out + n + 3 * lanes);
}

HWY_INLINE void BlockPass2(hwy::HWY_NAMESPACE::ScalableTag<double> d,
                           const double* HWY_RESTRICT coeffs, std::size_t taps,
                           const double* HWY_RESTRICT window, std::size_t n,
                           double* HWY_RESTRICT out, std::size_t j_begin, std::size_t j_end) {
    namespace hn = hwy::HWY_NAMESPACE;
    const std::size_t lanes = hn::Lanes(d);
    using V = decltype(hn::Zero(d));

    V a0 = hn::Zero(d);
    V a1 = hn::Zero(d);
    for (std::size_t j = j_begin; j < j_end; ++j) {
        const V cv = hn::Set(d, coeffs[taps - 1 - j]);
        const double* p = window + n + j;
        a0 = hn::MulAdd(cv, hn::LoadU(d, p), a0);
        a1 = hn::MulAdd(cv, hn::LoadU(d, p + lanes), a1);
    }
    hn::StoreU(a0, d, out + n);
    hn::StoreU(a1, d, out + n + lanes);
}

HWY_INLINE void BlockPass1(hwy::HWY_NAMESPACE::ScalableTag<double> d,
                           const double* HWY_RESTRICT coeffs, std::size_t taps,
                           const double* HWY_RESTRICT window, std::size_t n,
                           double* HWY_RESTRICT out, std::size_t j_begin, std::size_t j_end) {
    namespace hn = hwy::HWY_NAMESPACE;
    using V = decltype(hn::Zero(d));

    V a0 = hn::Zero(d);
    for (std::size_t j = j_begin; j < j_end; ++j) {
        const V cv = hn::Set(d, coeffs[taps - 1 - j]);
        a0 = hn::MulAdd(cv, hn::LoadU(d, window + n + j), a0);
    }
    hn::StoreU(a0, d, out + n);
}

void FirProcessBlockRange(const double* HWY_RESTRICT coeffs, std::size_t taps,
                          const double* HWY_RESTRICT window, std::size_t count,
                          double* HWY_RESTRICT out, std::size_t j_begin, std::size_t j_end) {
    namespace hn = hwy::HWY_NAMESPACE;

    if (j_end <= j_begin) {
        // 空段：写零，保证"部分和求和"语义正确
        for (std::size_t i = 0; i < count; ++i) {
            out[i] = 0.0;
        }
        return;
    }

    const hn::ScalableTag<double> d;
    const std::size_t lanes = hn::Lanes(d);

    std::size_t n = 0;
    for (; n + 4 * lanes <= count; n += 4 * lanes) {
        BlockPass4(d, coeffs, taps, window, n, out, j_begin, j_end);
    }
    for (; n + 2 * lanes <= count; n += 2 * lanes) {
        BlockPass2(d, coeffs, taps, window, n, out, j_begin, j_end);
    }
    for (; n + lanes <= count; n += lanes) {
        BlockPass1(d, coeffs, taps, window, n, out, j_begin, j_end);
    }

    if (n < count) {
        if (count >= lanes) {
            BlockPass1(d, coeffs, taps, window, count - lanes, out, j_begin, j_end);
        } else {
            for (std::size_t i = n; i < count; ++i) {
                double sum = 0.0;
                for (std::size_t j = j_begin; j < j_end; ++j) {
                    sum += coeffs[taps - 1 - j] * window[i + j];
                }
                out[i] = sum;
            }
        }
    }
}

void FirProcessBlock(const double* HWY_RESTRICT coeffs, std::size_t taps,
                     const double* HWY_RESTRICT window, std::size_t count,
                     double* HWY_RESTRICT out) {
    FirProcessBlockRange(coeffs, taps, window, count, out, 0, taps);
}

std::size_t FirBlockOutputsPerPass() {
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::ScalableTag<double> d;
    return 4 * hn::Lanes(d);
}

}  // namespace HWY_NAMESPACE
}  // namespace dsp
}  // namespace hrp
HWY_AFTER_NAMESPACE();

// ---------------------------------------------------------------------
// 唯一一次：导出派发入口、标量参考与目标信息
// ---------------------------------------------------------------------
#if HWY_ONCE

namespace hrp::dsp {

HWY_EXPORT(FirDot);
HWY_EXPORT(FirBlock);
HWY_EXPORT(TargetId);
HWY_EXPORT(FirProcessBlock);
HWY_EXPORT(FirProcessBlockRange);
HWY_EXPORT(FirBlockOutputsPerPass);

double fir_dot(const double* coeffs, const double* input, std::size_t n) {
    return HWY_DYNAMIC_DISPATCH(FirDot)(coeffs, input, n);
}

void fir_block(const double* coeffs, std::size_t taps, const double* input,
               std::size_t count, double* out) {
    HWY_DYNAMIC_DISPATCH(FirBlock)(coeffs, taps, input, count, out);
}

void fir_process_block(const double* coeffs, std::size_t taps, const double* window,
                       std::size_t count, double* out) {
    HWY_DYNAMIC_DISPATCH(FirProcessBlock)(coeffs, taps, window, count, out);
}

void fir_process_block_range(const double* coeffs, std::size_t taps, const double* window,
                             std::size_t count, double* out, std::size_t j_begin,
                             std::size_t j_end) {
    HWY_DYNAMIC_DISPATCH(FirProcessBlockRange)(coeffs, taps, window, count, out, j_begin, j_end);
}

void fir_process_block_range_scalar(const double* coeffs, std::size_t taps,
                                    const double* window, std::size_t count, double* out,
                                    std::size_t j_begin, std::size_t j_end) {
    for (std::size_t n = 0; n < count; ++n) {
        double sum = 0.0;
        for (std::size_t j = j_begin; j < j_end; ++j) {
            sum += coeffs[taps - 1 - j] * window[n + j];
        }
        out[n] = sum;
    }
}

std::size_t fir_block_outputs_per_pass() {
    return HWY_DYNAMIC_DISPATCH(FirBlockOutputsPerPass)();
}

bool hwy_available() { return true; }

// 标量参考：与分块内核**同一累加顺序**，便于逐值对照
void fir_process_block_scalar(const double* coeffs, std::size_t taps,
                              const double* window, std::size_t count, double* out) {
    for (std::size_t n = 0; n < count; ++n) {
        double sum = 0.0;
        for (std::size_t j = 0; j < taps; ++j) {
            sum += coeffs[taps - 1 - j] * window[n + j];
        }
        out[n] = sum;
    }
}

// ---- 标量参考 --------------------------------------------------------
double fir_dot_scalar(const double* coeffs, const double* input, std::size_t n) {
    double sum = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        sum += coeffs[i] * input[i];
    }
    return sum;
}

void fir_block_scalar(const double* coeffs, std::size_t taps,
                      const double* input, std::size_t count, double* out) {
    for (std::size_t k = 0; k < count; ++k) {
        out[k] = fir_dot_scalar(coeffs, input + k, taps);
    }
}

// ---- 目标信息 --------------------------------------------------------
namespace {

std::string tier_of(const std::string& name) {
    // 与 §11.2 的档位对齐
    if (name.rfind("AVX3", 0) == 0) {
        return "T3 (AVX-512)";
    }
    if (name == "AVX2") {
        return "T2 (AVX2 + FMA)";
    }
    if (name == "SSE4" || name == "SSSE3") {
        return "T1 (SSE4.2/SSSE3)";
    }
    if (name == "SSE2") {
        return "T0 (SSE2 保底)";
    }
    if (name == "SCALAR" || name == "EMU128") {
        return "T0- (标量/EMU128 参考)";
    }
    return "其他";
}

std::string name_of(long long bits) {
    const char* n = hwy::TargetName(static_cast<int64_t>(bits));
    return n != nullptr ? std::string(n) : std::string("未知");
}

// Highway 的目标集合是位掩码，逐位展开
std::vector<std::string> names_of_mask(long long mask) {
    std::vector<std::string> out;
    for (long long t = mask; t != 0; t &= (t - 1)) {
        out.push_back(name_of(t & (~t + 1)));
    }
    return out;
}

}  // namespace

HwTargetInfo hwy_chosen_target() {
    // 由**被派发到的实现**回答，因此这是实际执行的目标
    const long long bits = HWY_DYNAMIC_DISPATCH(TargetId)();
    HwTargetInfo info;
    info.bits = bits;
    info.name = name_of(bits);
    info.tier = tier_of(info.name);
    return info;
}

std::vector<std::string> hwy_supported_targets() {
    return names_of_mask(static_cast<long long>(hwy::SupportedTargets()));
}

std::vector<std::string> hwy_compiled_targets() {
    return names_of_mask(static_cast<long long>(HWY_TARGETS));
}

std::string hwy_baseline_target() {
    // HWY_BASELINE_TARGETS 是掩码（本机为 SSE2|EMU128），需逐位展开而不是当单目标
    const std::vector<std::string> names =
        names_of_mask(static_cast<long long>(HWY_BASELINE_TARGETS));
    std::string out;
    for (const std::string& n : names) {
        if (!out.empty()) {
            out += ' ';
        }
        out += n;
    }
    return out;
}

// ---- 运行期档位限制 --------------------------------------------------
namespace {

// 按名字在给定掩码里找目标位
long long bit_in_mask(const std::string& name, long long mask) {
    for (long long t = mask; t != 0; t &= (t - 1)) {
        const long long bit = t & (~t + 1);
        if (name_of(bit) == name) {
            return bit;
        }
    }
    return 0;
}

std::string joined(const std::vector<std::string>& names) {
    std::string s;
    for (const std::string& n : names) {
        if (!s.empty()) {
            s += '/';
        }
        s += n;
    }
    return s;
}

}  // namespace

bool hwy_cap_targets(const std::string& name) {
    // 只接受**本 CPU 支持且本二进制已编译**的目标：
    // 把档位限制到一个没编进来的目标（例如默认构建下的 SCALAR）没有意义 ——
    // 派发只会落到更低的已编译目标上，静默"成功"会误导调用者。
    const long long supported = static_cast<long long>(hwy::SupportedTargets());
    const long long compiled = static_cast<long long>(HWY_TARGETS);
    const long long usable = supported & compiled;

    const long long target_bit = bit_in_mask(name, usable);
    if (target_bit == 0) {
        return false;  // 名字未知、本 CPU 不支持，或本二进制未编译该目标
    }

    // Highway 的目标位序：**位越小 = 越强**（EMU128/SCALAR 在高端作兜底）。
    // 因此"限制到某档" = 禁用所有比它更强的目标。
    long long disable = 0;
    for (long long t = supported; t != 0; t &= (t - 1)) {
        const long long bit = t & (~t + 1);
        if (bit < target_bit) {
            disable |= bit;
        }
    }
    hwy::DisableTargets(disable);
    return true;
}

void hwy_clear_target_cap() {
    // 掩码取反为全 1 → 恢复按 CPU 能力选择；DisableTargets 内部会 DeInit 选中目标
    hwy::DisableTargets(0);
}

std::string hwy_apply_isa_env() {
    const char* raw = std::getenv("HRP_ISA");
    if (raw == nullptr || raw[0] == '\0') {
        return {};
    }
    const std::string name(raw);
    if (hwy_cap_targets(name)) {
        return "HRP_ISA=" + name + " → 已把派发限制到该档或更低";
    }
    return "HRP_ISA=" + name + " → 已忽略：该目标未知、本 CPU 不支持，或本二进制未编译。" +
           "可用（支持∩已编译）：" + joined(hwy_supported_targets()) + "；已编译：" +
           joined(hwy_compiled_targets());
}

}  // namespace hrp::dsp

#endif  // HWY_ONCE
