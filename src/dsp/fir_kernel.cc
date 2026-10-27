// HRPlayer —— FIR 点积内核（**唯一实现**，2026-10-27 清理后）
//
// 历史：这里原本是"Highway 版 + 标量后备"两份，Highway 后端随清理删除（AGENTS 明确不引入）。
// 现在只有这一份标量实现；`Resampler::dot_phase` 直接调用 `fir_dot`，

#include "hrp/fir_kernel.hpp"

#include <algorithm>

namespace hrp::dsp {

double fir_dot_scalar(const double* coeffs, const double* input, std::size_t n) {
    double sum = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        sum += coeffs[i] * input[i];
    }
    return sum;
}

void fir_block_scalar(const double* coeffs, std::size_t taps, const double* input,
                      std::size_t count, double* out) {
    for (std::size_t k = 0; k < count; ++k) {
        out[k] = fir_dot_scalar(coeffs, input + k, taps);
    }
}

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

// 标量后备：派发入口直接调用参考实现
double fir_dot(const double* coeffs, const double* input, std::size_t n) {
    return fir_dot_scalar(coeffs, input, n);
}

void fir_block(const double* coeffs, std::size_t taps, const double* input,
               std::size_t count, double* out) {
    fir_block_scalar(coeffs, taps, input, count, out);
}

void fir_process_block(const double* coeffs, std::size_t taps, const double* window,
                       std::size_t count, double* out) {
    fir_process_block_scalar(coeffs, taps, window, count, out);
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

void fir_process_block_range(const double* coeffs, std::size_t taps, const double* window,
                             std::size_t count, double* out, std::size_t j_begin,
                             std::size_t j_end) {
    fir_process_block_range_scalar(coeffs, taps, window, count, out, j_begin, j_end);
}

std::size_t fir_block_outputs_per_pass() { return 1; }

bool hwy_available() { return false; }

// 目标信息：后备实现只有"标量"一档
HwTargetInfo hwy_chosen_target() {
    HwTargetInfo info;
    info.name = "SCALAR";
    info.bits = 0;
    info.tier = "T0- (标量后备，未启用 Highway)";
    return info;
}

std::vector<std::string> hwy_supported_targets() { return {"SCALAR"}; }
std::vector<std::string> hwy_compiled_targets() { return {"SCALAR"}; }
std::string hwy_baseline_target() { return "SCALAR"; }

bool hwy_cap_targets(const std::string& name) { return name == "SCALAR"; }
void hwy_clear_target_cap() {}

std::string hwy_apply_isa_env() {
    return "未启用 Highway（标量后备），HRP_ISA 无效";
}

}  // namespace hrp::dsp
