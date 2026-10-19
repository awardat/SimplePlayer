#pragma once

// ============================================================================
// 滤波器设计（重采样/SRC 的系数来源）
// ============================================================================
// 为什么这块在关键路径上：
//   · 重采样器（多相插值）需要**真实系数**才能写；
//   · SRC 各档（2×/4×/8×/16×、统一 384k、非整数回退）的参数都要落到这里；
//   · 每档的实测指标（过渡带 / 阻带 / 群延迟）都由本模块的设计 + 测量函数产生。
//
// 设计约束：
//   · 全程 double —— 与内部精度一致，不做 float 中间态；
//   · 只产出**系数表**，不持有任何每通道状态 → 天然可共享、可缓存；
//   · 不依赖 FFT：窗函数法 sinc 是闭式的。
//
// 归一化约定：cutoff 与 freq_normalized 都是**归一化到采样率的频率**，
// 即 0.5 对应奈奎斯特频率。这是本模块唯一的频率单位，避免"Hz 还是归一化"的歧义。

#include <cstddef>
#include <string>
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
// "每相连续存放"，内核就能顺序读取、直接进 SIMD。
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


// ---------------------------------------------------------------------------
// 设计验收（B4）：把"验收逻辑"从工具搬进库，才能被单元判据覆盖
// ---------------------------------------------------------------------------
// 为什么必须搬进来：验收逻辑留在 tools/ 里时**没有单元判据**，于是"通带盲区"这种缺陷
// 可以静默存在很久 —— 计划 §3 B4 记的就是它：`sp-design` 只扫 0..0.4·cutoff
// （8× 下即 0–8.82 kHz），而真正的通带边缘在 ≈20.4 kHz；而且 `pass` 判定**完全不含通带项**，
// 所以"通带在 15 kHz 掉了 3 dB"从来不会被发现。
//
// 现在的口径：
//   · 通带验收上界 = `cutoff − Δ/2`（Δ 取 Kaiser 的理论过渡带宽度），并在实测到过渡带时
//     用"对称假设"收紧；上界 ≤0 直接判不通过（说明过渡带宽到把通带吃掉了）；
//   · `pass` 同时要求：直流增益、**通带波纹**、阻带到达、阻带最差点 四项全过；
//   · 未通过时 `fail_reason` 逐项说明是哪一条（不是一句"未满足"）。
struct DesignReport {
    double dc = 0.0;                  // 直流增益（应为 1）
    double pass_edge = 0.0;           // ★ 通带验收上界（归一化）—— 不再是 0.4*cutoff
    double passband_ripple_db = 0.0;  // [0, pass_edge] 内 |dB| 的最大值
    double passband_ripple_limit_db = 0.0;
    double stop_start = 0.0;          // 首次降到 -atten 的频率
    bool stopband_reached = false;    // 是否在 0..0.5 内达到 -atten
    double transition_width = 0.0;    // = stop_start - cutoff（未达到时为 0）
    double worst_stop_db = -1000.0;   // 阻带最差点
    double worst_stop_at = 0.0;
    double group_delay = 0.0;         // (taps-1)/2，线性相位
    bool pass = false;
    std::string fail_reason;          // 通过时为空；否则逐项列出未满足的判据
};

// 对**已设计好的系数**做端到端验收。coeffs 为空 ⇒ 直接不通过。
[[nodiscard]] DesignReport evaluate_design(const std::vector<double>& coeffs, double cutoff,
                                           double attenuation_db,
                                           double passband_ripple_limit_db = 0.1);


// ★ 判据钩子（只服务"判据必须能失败"的验证，不进任何正常路径）★
// 在通带频率 f 处注入指定深度的凹坑：把 h 与 3 抽头凹陷 g = [1, -2a·cos(2πf), a²] 卷积，
// 再除以 sum(g) 把直流增益拉回 1。a 用二分法求解，使"凹坑相对直流"恰好等于 depth_db。
// 用途：证明 `evaluate_design` 的**通带波纹**项真的会失败 —— 这正是 B4 修掉的那个盲区
// （旧口径只扫 0..0.4·cutoff，且 pass 判定完全不含通带项）。
// depth_db < 0；freq_normalized ∈ (0, 0.5)。参数非法时返回原系数。
[[nodiscard]] std::vector<double> inject_passband_dip(const std::vector<double>& coeffs,
                                                      double depth_db, double freq_normalized);

}  // namespace hrp::dsp
