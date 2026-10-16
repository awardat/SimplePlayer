// HRPlayer —— 逐通道 FIR 阶段（骨架版）
//
// 用途：把 §13 的架构约束跑通并验证——共享系数（决定 4）、逐通道状态（决定 3）、
// 运行期通道数（决定 2）、按时间块处理全部通道（§13.5）。
//
// 说明：这里用**直接型环形缓冲**逐样本计算，属正确性优先的实现。
// §11.8 已实测"朴素 FIR 是加载带宽受限"，性能优化（多输出分块/系数复用）
// 是后续独立增量，不改变本阶段的接口。
#pragma once

#include "hrp/dsp_graph.hpp"
#include "hrp/dsp_state.hpp"
#include "hrp/thread_pool.hpp"

#include <cstddef>
#include <memory>
#include <vector>

namespace hrp::dsp {

class FirStage final : public DspStage {
public:
    // latency_frames：该级引入的、并行分支对齐需补偿的延迟（因果直接型默认 0；
    // 线性相位设计可传入群延迟 (taps-1)/2）
    FirStage(std::shared_ptr<const FilterPlan> plan, unsigned channels,
             std::size_t latency_frames = 0);

    // 可选：接入线程池后按**通道**并行（各通道状态独立 → 结果与线程数逐位无关）
    void set_thread_pool(ThreadPool* pool) noexcept { pool_ = pool; }
    [[nodiscard]] const ThreadPool* thread_pool() const noexcept { return pool_; }

    [[nodiscard]] StageInfo info() const override;
    void prepare(double sample_rate, unsigned max_channels, std::size_t max_frames) override;
    void process(const ChannelBuffer& in, ChannelBuffer& out, std::size_t frames) override;
    void reset() override;

    [[nodiscard]] bool supports_in_place() const override { return true; }

    // 旁通：直通（用于 bit-perfect 对照测试）
    void set_bypass(bool bypass) noexcept { bypass_ = bypass; }
    [[nodiscard]] bool bypass() const noexcept { return bypass_; }

    // 分段（部分和）并行：§11.8 / 手册 "Multicore DSP 勾选" 模式
    //   **分段数只由滤波器与显式开关决定，绝不由线程数决定** ——
    //   否则同一个滤波器会随线程数给出不同的比特（破坏可复现性）。
    //
    //   启用条件（皆为配置量，与运行时无关）：taps >= kSegmentMinTaps 。
    //   通道数条件来自**实机标定（225H，14 核，交替采集）**：
    //     · 2ch：仅通道并行最多 2 路（2.15x），4 线程反降；开分段后到 3.97x
    //            → 接近翻倍，三轮测量一致，是**稳健的**收益
    //     · 6/8ch：分段无显著收益（±10%，噪声内）→ 不必启用（简化，不是修 bug）
    //     ⚠️ 早先"6/8ch 开分段慢约 20%"来自被顺序偏置污染的测量（见 §16.9）
    //   段数取 2：部分和缓冲要装进 L1；2 段已让 2ch 拿到 2×2=4 个工作项。
    //   单线程开销实测 0–4%（早先报的 24% 同样是偏置产物）。
    static constexpr std::size_t kSegmentMinTaps = 2048;
    static constexpr unsigned kFixedSegments = 2;
    static constexpr std::size_t kPartialBudgetBytes = 8u * 1024u * 1024u;

    [[nodiscard]] unsigned segments() const noexcept { return segments_; }
    // 第 s 段的抽头区间 [j_begin, j_end)
    void segment_range(unsigned s, std::size_t& j_begin, std::size_t& j_end) const noexcept;

    // 分段（部分和）并行的显式开关。**必须在 prepare 之前设置**。
    //   默认开启：长滤波器需要"超过通道数"的并行度（对应手册 Multicore DSP 勾选模式）
    //   关闭可获得最低单线程开销（代价是 2ch 时无法利用 4 个以上的核）
    // 注意：这是**配置**，不是由运行时线程数或负载推导的 —— 否则比特会不可复现。
    void set_segmentation_enabled(bool enabled) noexcept { segmentation_enabled_ = enabled; }
    [[nodiscard]] bool segmentation_enabled() const noexcept { return segmentation_enabled_; }

    [[nodiscard]] const std::shared_ptr<const FilterPlan>& plan_ref() const noexcept {
        return plan_;
    }
    // 在边界检查下取第 ch 通道状态（测试用）
    [[nodiscard]] const ChannelState* state(unsigned ch) const noexcept {
        return (ch < states_.size()) ? &states_[ch] : nullptr;
    }

private:
    void process_channel(unsigned ch, const ChannelBuffer& in, ChannelBuffer& out,
                         std::size_t frames);
    void fill_window(unsigned ch, const ChannelBuffer& in, std::size_t frames);
    void compute_segment(unsigned ch, unsigned segment, std::size_t frames);
    void combine_channel(unsigned ch, ChannelBuffer& out, std::size_t frames);

    std::shared_ptr<const FilterPlan> plan_;
    unsigned channels_;
    std::size_t latency_;
    std::vector<ChannelState> states_;
    bool bypass_ = false;
    ThreadPool* pool_ = nullptr;  // 非拥有

    unsigned segments_ = 1;
    bool segmentation_enabled_ = true;
    std::size_t max_frames_ = 0;
    // 部分和缓冲：[ch * segments_ + s]，每个 max_frames 长
    std::vector<std::vector<double>> partials_;
};

}  // namespace hrp::dsp
