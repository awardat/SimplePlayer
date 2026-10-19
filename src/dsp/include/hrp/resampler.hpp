#pragma once

// ============================================================================
// 多相重采样器（Phase 2 第二块）
// ============================================================================
// 用途：把输入采样率线性转换到输出采样率（44.1k ↔ 705.6k、48k → 44.1k 等）。
// 这是播放器最核心的一块 DSP：它决定了"能不能播"以及"播得对不对"。
//
// ## 为什么不用整数比 L/M 的经典多相结构
// 经典做法要求 L/M 为整数（例如 44100→705600 是 16/1，可以；但 44100→48000 是 160/147，
// 表长会爆炸）。因此这里采用**任意比**形式：
//   · 相数 `phases`（记作 L）是**表的解析度**，不是真实插值倍数；取 2 的幂（默认 1024）。
//   · 输出位置用实数推进：`pos += in_rate/out_rate`，整数部分定位输入样本，
//     小数部分 φ 映射到相位 `k = φ·L`。
//   · `k` 一般不是整数 → 在**相邻两个相位之间线性插值**系数
//     （即 (1-a)·dot(phase_k) + a·dot(phase_{k+1})）。
//   · 当比值为 2 的幂次（如 16×）时 φ·L 恰为整数 → a = 0，
//     退化成**精确的整数比多相插值**，没有插值误差（测试覆盖这一点）。
//
// ## 相位抽取与索引约定（容易搞错，写清楚）
// 原型 h 是在"把输入上采样 L 倍之后"的域上设计的低通，长度 H·L（H = 每相抽头数）。
// 理论推导给出：输出 y(p)（p 为实数输入位置，i = floor(p)，φ = p−i）满足
//     y = Σ_q h[φL + qL] · x[i − q]
// 即"相位 k 的系数 c_k[q] = h[qL + k]"，与 PolyphaseFilter 的布局一致。
//
// 内核里把它改写成一个**正向点积**：设 cr_k[t] = c_k[H−1−t]（相位系数反转一次），则
//     y = Σ_t cr_k[t] · w[base + t]      base = H + i + 1 − H = i + 1（窗口坐标）
// 反转在设计期做一次，热路径就是连续内存上的顺序点积 —— 可以直接交给 SIMD。
//
// ## 数据流与契约
// 采用**推模型**：调用方给出本块的输入，本函数产出能产出的输出。
//   · 线性相位 FIR 需要前瞻 H/2 个输入样本，所以第一批输出要等输入攒够；
//   · `out_capacity` 必须 >= required_out_capacity(in_frames)，否则会**丢弃**剩余输入
//     （不静默：`last_call_capacity_limited()` 会置位，音频引擎应据此报警或调整块长）；
//   · 输出与输入**时间对齐**（latency = 0）：读前瞻补偿了滤波器的群延迟，
//     因此第 0 个输出代表输入时间 0。`lookahead_frames()` 报告需要先攒够多少输入。
//
// ## 线程与确定性
// 只按**通道**并行（各通道状态独立），不按时间分段 —— 因此结果与线程数无关
// （测试覆盖）。系数表是共享只读对象（§13.4）。`process` 内不做任何分配。

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <hrp/channel_buffer.hpp>
#include <hrp/dsp_state.hpp>

namespace hrp {
class ThreadPool;
}

namespace hrp::dsp {

// 设计指标自报（S1）：`prepare()` 通过后由 `metrics()` 取用，供播放器打印。
// **为什么必须自报**：不变量 3 —— "已启用但没说"是缺陷；而"通带只剩 14 kHz"这种事实
// 恰恰是最容易被沉默掉的一项。
struct DesignMetrics {
    std::size_t phases = 0;
    std::size_t taps_per_phase = 0;
    std::size_t table_length = 0;       // = phases × taps_per_phase（系数个数）
    double attenuation_db = 0.0;        // 请求的阻带衰减
    double achieved_stop_db = 0.0;      // 实测阻带最差点（负值）
    // ★ 下面两个频率量都是**输入域**口径（归一化到输入采样率，0.5 = 输入奈奎斯特）★
    // 由"输入域等效设计"测得：多相插值在输入域的每相滤波器 = 按 L 抽取 prototype_，
    // 其截止 = 0.5×passband_scale、长度 = taps，且 Kaiser 过渡带里的 L 精确抵消 ⇒ 与量原型等价。
    // （等价性由 tests/test_resampler.cpp 的 `metrics_match_prototype_evaluation` 钉住。）
    double transition_width = 0.0;      // 输入域（归一化）
    double transition_hz = 0.0;         // 输入域 Hz
    double pass_edge = 0.0;             // 输入域（归一化）
    double pass_edge_hz = 0.0;          // ★ 输入域 Hz —— 人看的那个数
    double passband_ripple_db = 0.0;
    double group_delay_input = 0.0;     // 输入样本数
    double mac_per_output = 0.0;        // 每个输出样本的乘加次数 = taps_per_phase
    // ★ 残余分数延迟（2026-10-19 实测）★ 原型的线性相位中心在 (P·taps − 1)/2，
    // 而"零延迟"要求读位置补偿它；起算点却必须是**整数**（否则 φ 不落在 {m/L} 栅格上、
    // 精确多相退化为插值）。⇒ 取最近的整数起算点，留下 `1/(2P)` 输入样本的常数延迟。
    // 它是延迟不是失真，但按不变量 3 必须自报。
    double latency_fraction_input = 0.0;  // 输入样本
    double latency_fraction_us = 0.0;     // 微秒
    // ★ 是否"精确多相"（无相位插值误差）★：`phases % L == 0`（L 为最简有理比的分母）时为真。
    // 为假 ⇒ 输出走了相位间线性插值，存在相位量化误差（量级见 S3 的实测）。
    bool exact_phases = false;
    std::size_t ratio_l = 0;             // 最简有理比的分母 L（0 = 未能有理化）
    std::size_t ratio_m = 0;             // 分子 M
};

struct ResamplerConfig {
    double in_rate = 44100.0;
    double out_rate = 705600.0;
    // 相位表解析度。★ **0 = 自动**（2026-10-19，S2；默认值）★
    // 自动的规则：把 in/out 化成最简有理比 `M/L`（两者都近似整数时用 gcd 精确求），
    //   相位只取 `{m/L}` 这 L 个值 ⇒ **`phases = L` 即精确多相、无插值误差**；
    //   若 L 超过 `phases_cap`，退回 `phases_cap` + 相位间线性插值，并**自报相位误差**
    //   （`DesignMetrics::exact_phases == false`）。
    // ★ 为什么不再要求"2 的幂" ★：那条限制来自"索引乘法可退化为移位"的微优化，
    //   而 S2 要求 `phases = L` —— L 常常不是 2 的幂（44.1k→48k 的 L = **160**）。
    //   实测（本机 2026-10-19，8× 整数比、taps=160）：`phases=8` 与 `phases=1024` 的
    //   **镜像抑制几乎相同**（−167.7 vs −168.0 dBc）⇒ 多出来的相位是**纯浪费**
    //   （表长与设计时间差 128 倍），而频率指标只由 `taps_per_phase` 决定。
    unsigned phases = 0;
    // 自动模式下的相位数上限（防止 L 过大导致表长爆炸）。
    unsigned phases_cap = 4096;
    // 每相抽头数（偶数）。总表长 = phases × taps_per_phase。
    // ★ 默认 160（2026-10-19，S1）：`taps_per_phase` 是**通带宽度 / 过渡带 / MAC 三者的唯一旋钮**
    // ——它越大，通带越宽、过渡带越窄、MAC 越大。原默认 32 与 160 dB 是**不可能的组合**：
    // 折算到输入域，通带边缘只剩 ≈14.3 kHz（把 16–20 kHz 砍掉）⇒ prepare() 会明确拒绝（S1）。
    std::size_t taps_per_phase = 160;
    // 目标阻带衰减（dB）与截止前的保护带系数。
    double attenuation_db = 160.0;
    double passband_scale = 0.98;
    // ★ S1 ★ 通带边缘下限，相对**输入奈奎斯特**的比例（0.5 即奈奎斯特）。
    // 默认 0.9 ⇒ 44.1k 下要求通带边缘 ≥ 19.845 kHz。取 0.9 而不是 1.0 的理由：
    // `fp = f_in/2` 时可用过渡带为 0，**全通带在数学上不存在**（计划 §2.6 A-2，
    // 商用 ASRC 也一致取 0.4535/0.5465·fs）。设 0 = 关闭该门槛（只在测机制时显式使用）。
    double min_passband_ratio = 0.9;

    [[nodiscard]] bool validate(std::string* error = nullptr) const;
};

class Resampler {
  public:
    explicit Resampler(ResamplerConfig config);

    // 按通道并行用的线程池（可选）。nullptr 时单线程处理。
    void set_thread_pool(ThreadPool* pool) noexcept { pool_ = pool; }

    // max_channels 个通道；单次调用最多 max_in_frames 个输入帧。
    [[nodiscard]] bool prepare(unsigned max_channels, std::size_t max_in_frames,
                               std::string* error = nullptr);

    // 推模型主入口。契约见文件头。返回实际产出的输出帧数，并写入 out.set_frames()。
    std::size_t process(const ChannelBuffer& in, std::size_t in_frames, ChannelBuffer& out,
                        std::size_t out_capacity);

    // 给定输入帧数，输出缓冲至少要多大（含前瞻带来的额外 2 帧余量）。
    [[nodiscard]] std::size_t required_out_capacity(std::size_t in_frames) const noexcept;

    [[nodiscard]] double ratio() const noexcept { return config_.in_rate / config_.out_rate; }
    [[nodiscard]] const ResamplerConfig& config() const noexcept { return config_; }
    [[nodiscard]] unsigned channels() const noexcept { return channels_; }

    // S1：设计指标（构造期算好；prepare() 未通过时它仍然可用，便于报出"差在哪"）
    [[nodiscard]] const DesignMetrics& metrics() const noexcept { return metrics_; }

    // 滤波器群延迟（输入样本）。输出已做读前瞻补偿，故对上层报告 0 延迟。
    [[nodiscard]] std::size_t filter_group_delay() const noexcept { return half_; }
    // 启动时需要先攒够的输入帧数。**首个输出**要求 `pos_(= half_) + half_ ≤ in_frames`，
    // 即 `2·half_ = taps_` 帧。曾经返回 `half_` ⇒ 少报一半，调用方按自报值喂输入
    // 会一个输出都拿不到（D4；判据见 tests/test_resampler_contract.cpp）。
    [[nodiscard]] std::size_t lookahead_frames() const noexcept { return taps_; }
    [[nodiscard]] std::size_t latency_frames() const noexcept { return 0; }

    // 上一次 process 是否因为 out_capacity 不足而丢弃了输入
    [[nodiscard]] bool last_call_capacity_limited() const noexcept { return capacity_limited_; }

    [[nodiscard]] std::size_t table_length() const noexcept { return prototype_.size(); }
    [[nodiscard]] const std::vector<double>& prototype() const noexcept { return prototype_; }
    // 反转后的相位系数（热路径使用的布局）：cr[p*H + t] = prototype[(H-1-t)*L + p]
    [[nodiscard]] const std::vector<double>& reversed_phases() const noexcept { return rev_; }

    void reset() noexcept;

  private:
    [[nodiscard]] double dot_phase(std::size_t phase, const double* base) const noexcept;

    ResamplerConfig config_{};
    unsigned channels_ = 0;
    std::size_t max_in_frames_ = 0;
    std::size_t taps_ = 0;   // = taps_per_phase
    std::size_t half_ = 0;   // = taps_/2（同时是**整数起算点**：见 latency 说明）
    std::size_t phases_ = 0;
    bool exact_phases_ = false;   // phases_ 是否覆盖了整个相位栅格（L | phases_）
    std::size_t ratio_l_ = 0;     // 最简有理比的分母（0 = 未能有理化）
    std::size_t ratio_m_ = 0;     // 分子
    std::vector<double> prototype_;
    std::vector<double> rev_;
    DesignMetrics metrics_{};
    std::vector<ChannelState> states_;
    ThreadPool* pool_ = nullptr;
    double pos_ = 0.0;
    // 绝对计数：输出位置一律由整数帧号重算，避免跨调用浮点累加漂移。
    // 跨调用累加会让结果依赖调用次数/块长 —— 实测 144 帧步进与 4096 帧步进会不一致。
    std::uint64_t out_index_ = 0;
    std::uint64_t in_total_ = 0;
    bool capacity_limited_ = false;
};

}  // namespace hrp::dsp
