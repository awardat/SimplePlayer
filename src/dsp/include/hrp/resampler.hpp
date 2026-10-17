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

struct ResamplerConfig {
    double in_rate = 44100.0;
    double out_rate = 705600.0;
    // 相位表解析度，必须是 2 的幂且 >= 2。取 2 的幂有两个理由：
    //   · 2 的幂比值（16×、8×…）下 φ·L 恰好是整数 → 精确多相，无插值误差；
    //   · 索引乘法可以退化成移位。
    unsigned phases = 1024;
    // 每相抽头数（偶数）。总表长 = phases × taps_per_phase。
    std::size_t taps_per_phase = 32;
    // 目标阻带衰减（dB）与截止前的保护带系数。
    double attenuation_db = 160.0;
    double passband_scale = 0.98;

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
    std::size_t half_ = 0;   // = taps_/2
    std::size_t phases_ = 0;
    std::vector<double> prototype_;
    std::vector<double> rev_;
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
