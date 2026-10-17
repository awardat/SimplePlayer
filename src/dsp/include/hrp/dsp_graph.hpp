// SimplePlayer —— DSP 阶段链与只读抽头
//
// 阶段链带**声明的输入/输出通道数**：矩阵会改变通道数（5.1 → 2.0 下混），
// 所以"端到端通道数恒定"的假设一定会破。
//
// 链的入口是**"处理这一刻时间块的所有通道"**，而不是"单通道单块"。
// 实测 FIR 是加载带宽受限，因此默认并行方式是"同一时间块内所有通道在同一线程顺序处理"
// （系数跨通道复用），把并行度留给时间块 —— 而不是每通道一线程。
//
// **只读抽头（AudioTap）在接口上就没有输出缓冲**，因此结构上不可能改变音频，
// 这正是"电平表不破坏 bit-perfect"的保证方式。
//
// 延迟记账：StageInfo::latency_frames 是"并行分支相加时需要对齐补偿的延迟"，
// 在骨架阶段就把钩子留好。
//
// ---------------------------------------------------------------------------
// 变率阶段 与 max_frames 的按位置传播（D1）
// ---------------------------------------------------------------------------
// 重采样器会改变帧数：`process(in, out, frames)` 那种"输入输出同帧数"的契约对它不成立。因此：
//   · StageInfo 有 `rate_ratio`（输出帧数/输入帧数），默认 1.0；
//   · DspStage 有 `process_varying()`，**只有变率阶段需要实现它**；
//   · DspChain 有 `process_io()`：消费 N 帧、产出至多 M 帧、返回实际帧数。
//
// ★ 关键（曾经做错、后果是堆破坏）：**每一级的 `max_frames` 必须按它所在的位置算**，
//   即"链输入帧数 × 该级输入侧的累计比率"。变率阶段之后的 FIR 实际会收到被放大的帧数，
//   若仍按链输入的块长分配窗口，就会**越界写**。
//
// **采样率同样按位置传播**：第 i 级拿到的采样率是"链输入率 × 前 i 级的 ratio 之积"，
// 抽头同理（位置 p 观察第 p-1 级的输出）。这一条必须做对 —— 否则重采样器之后的
// FIR 会以为自己还在 44.1 kHz，滤波器设计、RMS 窗口、延迟换算全都会错。
#pragma once

#include "hrp/channel_buffer.hpp"

#include <cmath>
#include <cstddef>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace hrp::dsp {

// 抽头位置：链上第 N 级 stage 的输出（0 = 链输入；kFinalPosition = 链最终输出）
inline constexpr std::size_t kTapBeforeAnyStage = 0;
inline constexpr std::size_t kTapFinalOutput = std::numeric_limits<std::size_t>::max();

struct StageInfo {
    unsigned input_channels = 0;
    unsigned output_channels = 0;
    std::size_t latency_frames = 0;  // 并行分支对齐需补偿的延迟
    // 输出帧数 / 输入帧数。1.0 表示帧数不变（绝大多数阶段）；
    // 重采样器、将来的 DSD 调制器不为 1。
    double rate_ratio = 1.0;
    const char* name = "stage";

    // 注意：**不能**写 `rate_ratio != 1.0` —— 浮点噪声会把 1.0 判成"变率"，
    // 于是链改走 process_varying、帧数不再守恒（D3 的根因之一）。
    [[nodiscard]] bool rate_changing() const noexcept {
        return std::abs(rate_ratio - 1.0) > 1e-12;
    }
};

// 会改变音频的阶段
class DspStage {
public:
    virtual ~DspStage() = default;

    [[nodiscard]] virtual StageInfo info() const = 0;
    // max_frames：**本阶段实际可能收到的最大帧数**（不是链输入的块长！见文件头 D1 说明）。
    // 需要缓冲历史/延迟线的阶段必须按它分配。
    virtual void prepare(double sample_rate, unsigned max_channels,
                         std::size_t max_frames) = 0;
    virtual void process(const ChannelBuffer& in, ChannelBuffer& out, std::size_t frames) = 0;
    // 变率阶段的入口：消费 in_frames 帧，产出至多 out_capacity 帧，返回实际产出帧数。
    // 默认实现按"帧数不变"处理，因此普通阶段不必关心它。
    virtual std::size_t process_varying(const ChannelBuffer& in, std::size_t in_frames,
                                        ChannelBuffer& out, std::size_t out_capacity);
    // prepare 之后的校验。基类的 prepare 没有 error 通道，故校验独立成一步：
    // 返回 false 会让链的 prepare 失败（典型用途：链传入的采样率与本阶段配置不符）。
    [[nodiscard]] virtual bool validate(std::string& error) const;
    virtual void reset() {}
    // in 与 out 可以是同一个缓冲（就地处理）
    [[nodiscard]] virtual bool supports_in_place() const { return false; }
};

// 只读抽头：**没有输出缓冲**，无法改变音频
class AudioTap {
public:
    virtual ~AudioTap() = default;
    virtual void prepare(double sample_rate, unsigned max_channels,
                         std::size_t max_frames) = 0;
    virtual void observe(const ChannelBuffer& buf, std::size_t frames) = 0;
    [[nodiscard]] virtual const char* name() const = 0;
};

class DspChain {
public:
    void add_stage(std::shared_ptr<DspStage> stage);
    void add_tap(AudioTap* tap, std::size_t position = kTapFinalOutput);

    // 配置并校验；失败时填充 error 并返回 false（不在音频线程调用）
    bool prepare(double sample_rate, unsigned input_channels, std::size_t max_frames,
                 std::string& error);

    // 帧数不变的常用入口：链内**不得**有变率阶段（否则用 process_io）
    void process(const ChannelBuffer& in, ChannelBuffer& out, std::size_t frames);

    // 可变帧数入口：消费 in_frames，产出至多 out_capacity 帧，返回实际产出帧数。
    // 无变率阶段时与 process() 等价。
    std::size_t process_io(const ChannelBuffer& in, std::size_t in_frames, ChannelBuffer& out,
                           std::size_t out_capacity);

    [[nodiscard]] unsigned input_channels() const noexcept { return input_channels_; }
    [[nodiscard]] unsigned output_channels() const noexcept { return output_channels_; }
    [[nodiscard]] std::size_t latency_frames() const noexcept { return latency_; }
    [[nodiscard]] std::size_t stage_count() const noexcept { return stages_.size(); }

    // 变率相关
    [[nodiscard]] double rate_ratio() const noexcept { return total_ratio_; }
    [[nodiscard]] double input_sample_rate() const noexcept { return sample_rate_; }
    [[nodiscard]] double output_sample_rate() const noexcept { return sample_rate_ * total_ratio_; }
    [[nodiscard]] bool rate_changing() const noexcept {
        return std::abs(total_ratio_ - 1.0) > 1e-12;
    }
    // 给定输入帧数，输出缓冲至少要多大（含变率进位留量）
    [[nodiscard]] std::size_t required_out_capacity(std::size_t in_frames) const noexcept;
    // 上一次 process_io 是否因容量不足被链自己截断（变率阶段内部的截断由该阶段自行报告）
    [[nodiscard]] bool last_call_capacity_limited() const noexcept { return capacity_limited_; }

    void reset();

private:
    struct TapSlot {
        AudioTap* tap = nullptr;
        std::size_t position = kTapFinalOutput;
    };

    // 位置 p 处的采样率（0 = 链输入，kTapFinalOutput = 链输出，其余为第 p 级输出）
    [[nodiscard]] double rate_at_position(std::size_t position) const noexcept;
    // 位置 p 处的"最大帧数"（0 = 链输入，kTapFinalOutput = 链输出，其余为第 p 级输出）
    [[nodiscard]] std::size_t max_frames_at_position(std::size_t position) const noexcept;

    std::vector<std::shared_ptr<DspStage>> stages_;
    std::vector<TapSlot> taps_;
    std::vector<ChannelBuffer> scratch_;  // 每级 stage 一个中间缓冲（按累计比率扩容）
    std::vector<double> cum_ratio_;       // 第 i 级之后的累计比率
    // 每级 prepare 时**声明**的 max_frames（运行期防线用：实际传入超过它就必须明确失败，
    // 而不是越界写 —— D1 的后果曾是发布构建堆破坏）
    std::vector<std::size_t> stage_max_frames_;

    double sample_rate_ = 48000.0;
    double total_ratio_ = 1.0;
    std::size_t max_frames_ = 0;
    unsigned input_channels_ = 0;
    unsigned output_channels_ = 0;
    std::size_t latency_ = 0;
    bool capacity_limited_ = false;
};

}  // namespace hrp::dsp
