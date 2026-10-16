// HRPlayer —— FIR 点积内核（§11.2/§11.3 多档 SIMD）
//
// 设计：
//   · 标量参考实现（`*_scalar`）永远可用，作为正确性对照与 T0 语义基准
//   · 派发实现（`fir_dot` / `fir_block`）用 Google Highway 一次编写、多目标编译、
//     运行期按 CPU 能力选最快实现（x86-64 基线 SSE2 → AVX2 → AVX-512）
//   · 所有档位均为 **double** 精度：降级只影响速度，不影响精度（§11.1）
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace hrp::dsp {

// ---------------------------------------------------------------------
// 标量参考
// ---------------------------------------------------------------------
double fir_dot_scalar(const double* coeffs, const double* input, std::size_t n);

void fir_block_scalar(const double* coeffs, std::size_t taps,
                      const double* input, std::size_t count, double* out);

// ---------------------------------------------------------------------
// 动态派发（Highway）
// ---------------------------------------------------------------------
double fir_dot(const double* coeffs, const double* input, std::size_t n);

void fir_block(const double* coeffs, std::size_t taps, const double* input,
               std::size_t count, double* out);

// ---------------------------------------------------------------------
// 多输出分块 FIR —— §11.8 实测指出的**主要优化方向**
//
// 朴素做法（fir_block）每个输出样本都要重读整段系数与输入窗口，实测为
// **加载带宽受限**（SSE2≈AVX2）。分块做法把循环顺序反过来：
//     对每个抽头 j：一次加载系数 c[taps-1-j]，复用到 U×K 个输出
// 于是每个输入元素只被加载一次（而不是每个输出一次）。
//
// 约定：
//   · 系数为**正向**顺序 c[0..taps-1]
//   · window 布局为 [ taps-1 个历史样本 | count 个当前样本 ]
//   · out[n] = Σ_k c[k] · window[(taps-1) + n − k]
//   · 每个输出的累加顺序与标量参考一致；分块大小不影响结果
//   · taps == 0 时输出全 0（调用方通常应直接旁通）
// ---------------------------------------------------------------------
void fir_process_block(const double* coeffs, std::size_t taps, const double* window,
                       std::size_t count, double* out);
void fir_process_block_scalar(const double* coeffs, std::size_t taps, const double* window,
                              std::size_t count, double* out);

// ---------------------------------------------------------------------
// 分段（部分和）版本 —— 用于"核数 > 通道数"时按抽头切分并行
//
// 对应原版手册的 "Multicore DSP 勾选" 模式：为"核数远多于输出通道数"的场景优化，
// **会增加额外开销**（部分和缓冲 + 求和遍历），换来超过通道数的并行度。
//   out[n] = Σ_{j=j_begin}^{j_end-1} c[taps-1-j] · window[n+j]
//
// **确定性约束**：分段数必须是**滤波器/配置的属性，不能取决于线程数** ——
// 否则结果会随线程数变化。故调用方使用固定的分段规则（见 FirStage）。
// ---------------------------------------------------------------------
void fir_process_block_range(const double* coeffs, std::size_t taps, const double* window,
                             std::size_t count, double* out, std::size_t j_begin,
                             std::size_t j_end);
void fir_process_block_range_scalar(const double* coeffs, std::size_t taps,
                                    const double* window, std::size_t count, double* out,
                                    std::size_t j_begin, std::size_t j_end);

// 当前档位下一次分块调用处理的输出样本数（= 4 × 向量宽度），供基准与调优参考
std::size_t fir_block_outputs_per_pass();

// 本二进制是否启用了 Highway 多目标派发（否则使用标量后备实现）
bool hwy_available();

// ---------------------------------------------------------------------
// SIMD 目标信息（派发可观测性：必须能看出"实际跑的是哪一档"）
// ---------------------------------------------------------------------
struct HwTargetInfo {
    std::string name;        // 例：AVX2 / AVX3_DL / SSE2 / SCALAR
    long long bits = 0;      // Highway 目标位
    std::string tier;        // 映射到 §11.2 的档位描述
};

// 当前运行期实际选中的目标
HwTargetInfo hwy_chosen_target();
// 本 CPU 支持的目标（运行期探测，含 OS 状态校验）
std::vector<std::string> hwy_supported_targets();
// 本二进制编译进去的目标
std::vector<std::string> hwy_compiled_targets();
// 构建期基线目标（多目标以空格分隔）
std::string hwy_baseline_target();

// ---------------------------------------------------------------------
// 运行期档位限制（§11.3「回退可强制」）
//   cap：禁用比指定目标**更强**的目标，使派发落到该档或更低档
//        （模拟"老 CPU"以验证降级路径）。成功返回 true。
//   clear：解除限制，恢复按 CPU 能力选择。
//   apply_isa_env：读取环境变量 HRP_ISA（如 "SSE2"/"AVX2"）并施加限制；
//        返回描述性文本（未设置时返回空串）。**必须在首次派发前调用**。
// ---------------------------------------------------------------------
bool hwy_cap_targets(const std::string& name);
void hwy_clear_target_cap();
std::string hwy_apply_isa_env();

}  // namespace hrp::dsp
