#pragma once

// ============================================================================
// 滤波器设计（Phase 2 的第一块）
// ============================================================================
// 为什么这块在关键路径上：
//   · 重采样器（多相插值）需要**真实系数**才能写；
//   · 滤波器策略表里的 `taps_per_output` 是**估计值**，要设计器给出真实抽头数才能定；
//   · 手册里的 `-2s` 两阶段降级、以及"closed-form / sinc-M / sinc-L"等档位，
//     本质都是"用不同的设计方法产生同一接口的系数表"。
//
// 设计约束（与 §13 一致）：
//   · 全程 double —— 与内部精度一致，不做 float 中间态；
//   · 只产出**系数表**，不持有任何每通道状态 → 天然可共享、可缓存（§13.4）；
//   · 不依赖 FFT：窗函数法 sinc 是闭式的。最小相位化（倒谱法）确实需要 FFT，
//     它属"滤波器选项"，不在重采样器的关键路径上，留作下一块。
//
// 归一化约定：cutoff 与 freq_normalized 都是**归一化到采样率的频率**，
// 即 0.5 对应奈奎斯特频率。这是本模块唯一的频率单位，避免"Hz 还是归一化"的歧义。

#include <cstddef>
#include <functional>
#include <vector>

namespace hrp::dsp {

// ---------------------------------------------------------------------------
// 窗函数
// ---------------------------------------------------------------------------

// Kaiser 窗参数 β：由目标阻带衰减（dB）反推。
// 分段公式（Kaiser 原始拟合）：A>50 用 0.1102(A-8.7)，21..50 用幂式，<21 取 0。
[[nodiscard]] double kaiser_beta(double attenuation_db) noexcept;

// 零阶修正贝塞尔函数 I0(x)。级数展开，双精度。
// 收敛判据用**相对**误差（term < sum*1e-17），否则大 β 时会提前截断。
[[nodiscard]] double bessel_i0(double x) noexcept;

// Kaiser 窗，长度 taps。taps<=1 时返回全 1。
[[nodiscard]] std::vector<double> kaiser_window(std::size_t taps, double attenuation_db);

// ---------------------------------------------------------------------------
// 低通设计（窗函数法 sinc）
// ---------------------------------------------------------------------------

// 线性相位低通：理想 sinc 乘 Kaiser 窗，直流增益归一化为 1。
//   taps     抽头数（不必为奇；为奇时群延迟为整数采样）
//   cutoff   归一化截止频率，0 < cutoff < 0.5
//   attenuation_db  目标阻带衰减，决定窗的 β
// 说明：Kaiser 的经验式给出"衰减 ↔ 过渡带宽度 ↔ 抽头数"三者的关系，
// 因此实际得到的阻带衰减不会精确等于请求值（通常略优或略差）。
[[nodiscard]] std::vector<double> design_lowpass(std::size_t taps, double cutoff,
                                                 double attenuation_db);

// 按 L/M 重采样设计**原型**低通，供多相分解使用。
// 频率归一化到"上采样 L 倍之后"的采样率：
//   输入带宽折算过去是 0.5/L，输出奈奎斯特是 0.5/M，取两者较小者为截止。
//   passband_scale < 1 会在截止前留出保护带（换取更小的通带波纹）。
// 返回长度恰为 l * taps_per_phase（多相分解要求长度是相数的整数倍）。
[[nodiscard]] std::vector<double> design_for_ratio(std::size_t l, std::size_t m,
                                                   std::size_t taps_per_phase,
                                                   double attenuation_db,
                                                   double passband_scale = 1.0);

// 最小相位化（倒谱法）：**幅度响应不变**，能量前移到冲激响应前部，
// 因而群延迟大幅下降（预振铃变少，代价是相位非线性）。
// 输入为任意 FIR；返回长度相同的最小相位版本。需要 FFT（<hrp/fft.hpp>）。
[[nodiscard]] std::vector<double> minimum_phase(const std::vector<double>& coeffs);

// ---------------------------------------------------------------------------
// 任意幅频的 FIR 设计（频域采样 + 逆 FFT + 时域加窗）
// ---------------------------------------------------------------------------
// 用途：目标是一条**任意形状**的幅频曲线（由 (Hz, dB) 点列给出，见 magnitude_curve.hpp），
// 而窗函数法 sinc 只能做标准响应（低通/高通那几类）。
// 这是滤波器菜单（M3）里"按规格设计"那条路的工具：给定通带/阻带/过渡带的目标，
// 设计出系数，再用同一套工具把实际响应量出来（判据见 tests/test_fir_design_arbitrary.cpp）。
//
// 参数：
//   magnitude_db  归一化频率（0..0.5，0.5 = 奈奎斯特）-> 目标幅度（dB）
//   taps          抽头数，**必须是奇数**（Type I 线性相位；(taps-1)/2 为整数群延迟）。
//                 偶数会得到半样本延迟，本函数不支持 —— 返回空而不是悄悄做别的事。
//   window_attenuation_db  0 = 矩形窗；>0 = Kaiser 窗（复用 kaiser_window）
//
// 返回：长度恰为 taps 的**对称**系数（h[n] == h[taps-1-n]，线性相位、群延迟 (taps-1)/2）。
//
// 两条必须知道的约定：
// 1. **按目标在直流处的值对齐**（Σh = 10^(magnitude_db(0)/20)），与 design_lowpass 的
//    "直流增益归一化为 1"同一思路：让低频端准确，而不是让整体缩放因子随截断误差漂移。
//    所以目标含正增益时 Σh > 1 —— 即"设计出来的滤波器会放大"。
//    ★ 本项目没有软件音量、也没有 preamp（音量在下游调，见 README 第一条），
//    所以这件事**只能靠自报**：调用方必须把它说出来（不变量第 3 条：静默是缺陷）。
// 2. 加窗会**减小**时域截断引起的频域纹波，但会**加宽**急剧变化的过渡；
//    矩形窗反之。哪个更合适取决于目标曲线有多陡 —— 判据是"实测响应 vs 目标"的
//    最大偏差，见 tests/test_fir_design_arbitrary.cpp。
using MagnitudeDbFn = std::function<double(double)>;
[[nodiscard]] std::vector<double> design_fir_from_magnitude(const MagnitudeDbFn& magnitude_db,
                                                            std::size_t taps,
                                                            double window_attenuation_db = 0.0);

// ---------------------------------------------------------------------------
// 校验工具
// ---------------------------------------------------------------------------

// 直接 DFT 求某归一化频率处的幅度（dB）。O(taps)，用于测试与设计器自检——
// 简单但精确，不引入 FFT 依赖。返回 20*log10|H(f)|。
[[nodiscard]] double response_db(const std::vector<double>& coeffs,
                                 double freq_normalized) noexcept;

// ---------------------------------------------------------------------------
// 多相分解
// ---------------------------------------------------------------------------
// 把原型按相数抽取成 phases 组、每组 taps_per_phase 个系数。
//
// **为什么必须重排存储**：多相抽取在原型上是**跨步**取值
// （第 p 相的第 k 个系数 = prototype[k*phases + p]）。若内核直接跨步读，
// 每次访存都跨缓存行，且无法向量化。这里在**设计期**一次性重排成
// "每相连续存放"，内核就能顺序读取、直接进 SIMD（§13 的通道内并行）。
// 代价是设计期一次 O(n) 拷贝，与运行时相比可忽略。
class PolyphaseFilter {
  public:
    PolyphaseFilter() = default;

    // 原型长度必须是 phases 的整数倍，否则返回空对象（phases()==0）。
    [[nodiscard]] static PolyphaseFilter from_prototype(const std::vector<double>& prototype,
                                                        std::size_t phases);

    [[nodiscard]] std::size_t phases() const noexcept { return phases_; }
    [[nodiscard]] std::size_t taps_per_phase() const noexcept { return taps_per_phase_; }
    [[nodiscard]] std::size_t prototype_length() const noexcept { return prototype_length_; }
    [[nodiscard]] bool empty() const noexcept { return phases_ == 0; }

    // 第 p 相的系数（taps_per_phase 个连续 double）。越界返回 nullptr。
    [[nodiscard]] const double* phase(std::size_t p) const noexcept;

    // 还原成原型顺序（用于自检：应逐点等于 from_prototype 的输入）
    [[nodiscard]] std::vector<double> to_prototype() const;

  private:
    std::size_t phases_ = 0;
    std::size_t taps_per_phase_ = 0;
    std::size_t prototype_length_ = 0;
    std::vector<double> data_;
};

}  // namespace hrp::dsp
