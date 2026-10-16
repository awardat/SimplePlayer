#include "hrp/dsp_graph.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>

namespace hrp::dsp {
namespace {

// 变率阶段的内部留量。重采样器每次调用最多留下"不足一个输出帧"的进位，
// 每级多留这么多帧足以安全界住所有进位（实测进位 < 1 帧）。
constexpr std::size_t kChainSlackFrames = 64;

}  // namespace

std::size_t DspStage::process_varying(const ChannelBuffer& in, std::size_t in_frames,
                                      ChannelBuffer& out, std::size_t out_capacity) {
    // 默认：帧数不变。普通阶段无需实现它。
    const std::size_t n = std::min(in_frames, out_capacity);
    process(in, out, n);
    return n;
}

bool DspStage::validate(std::string& error) const {
    (void)error;
    return true;
}

void DspChain::add_stage(std::shared_ptr<DspStage> stage) {
    stages_.push_back(std::move(stage));
}

void DspChain::add_tap(AudioTap* tap, std::size_t position) {
    if (tap != nullptr) {
        taps_.push_back(TapSlot{tap, position});
    }
}

double DspChain::rate_at_position(std::size_t position) const noexcept {
    if (position == kTapBeforeAnyStage) {
        return sample_rate_;
    }
    if (position == kTapFinalOutput) {
        return sample_rate_ * total_ratio_;
    }
    const std::size_t idx = position - 1;
    if (idx < cum_ratio_.size()) {
        return sample_rate_ * cum_ratio_[idx];
    }
    return sample_rate_ * total_ratio_;
}

bool DspChain::prepare(double sample_rate, unsigned input_channels, std::size_t max_frames,
                       std::string& error) {
    error.clear();
    sample_rate_ = sample_rate;
    max_frames_ = max_frames;
    input_channels_ = input_channels;
    latency_ = 0;
    total_ratio_ = 1.0;
    capacity_limited_ = false;
    cum_ratio_.clear();
    cum_ratio_.reserve(stages_.size());

    // 逐级校验：第 0 级的输入必须等于链输入，之后逐级衔接
    unsigned expected_in = input_channels;
    unsigned max_channels = input_channels;
    double ratio = 1.0;
    for (std::size_t i = 0; i < stages_.size(); ++i) {
        const StageInfo info = stages_[i]->info();
        if (info.input_channels != expected_in) {
            error = std::string("阶段 '") + info.name + "' 期望 " +
                    std::to_string(info.input_channels) + " 输入通道，但链在此处提供 " +
                    std::to_string(expected_in);
            return false;
        }
        if (info.output_channels == 0) {
            error = std::string("阶段 '") + info.name + "' 的输出通道数为 0";
            return false;
        }
        if (!(info.rate_ratio > 0.0)) {
            error = std::string("阶段 '") + info.name + "' 的 rate_ratio 必须为正";
            return false;
        }
        expected_in = info.output_channels;
        ratio *= info.rate_ratio;
        cum_ratio_.push_back(ratio);
        latency_ += info.latency_frames;
        max_channels = std::max(max_channels, std::max(info.input_channels, info.output_channels));
    }
    output_channels_ = expected_in;
    total_ratio_ = ratio;

    // 中间缓冲按**累计比率**扩容：变率阶段之后帧数会变
    scratch_.clear();
    scratch_.reserve(stages_.size());
    for (std::size_t i = 0; i < stages_.size(); ++i) {
        const StageInfo info = stages_[i]->info();
        const double scaled = static_cast<double>(max_frames) * cum_ratio_[i];
        const std::size_t cap = static_cast<std::size_t>(scaled) + kChainSlackFrames + 1;
        scratch_.emplace_back(info.output_channels, cap);
    }

    // 逐级 prepare：**采样率按位置传播**。这一条必须做对 ——
    // 重采样器之后的 FIR 若以为自己还在原采样率，滤波器设计与延迟换算都会错。
    double rate = sample_rate;
    for (std::size_t i = 0; i < stages_.size(); ++i) {
        stages_[i]->prepare(rate, max_channels, max_frames_);
        if (!stages_[i]->validate(error)) {
            return false;
        }
        rate *= stages_[i]->info().rate_ratio;
    }
    // 抽头的采样率同样按位置决定
    for (const TapSlot& slot : taps_) {
        slot.tap->prepare(rate_at_position(slot.position), max_channels, max_frames_);
    }
    return true;
}

std::size_t DspChain::required_out_capacity(std::size_t in_frames) const noexcept {
    const double scaled = static_cast<double>(in_frames) * total_ratio_;
    return static_cast<std::size_t>(scaled) + kChainSlackFrames + 1;
}

std::size_t DspChain::process_io(const ChannelBuffer& in, std::size_t in_frames,
                                 ChannelBuffer& out, std::size_t out_capacity) {
    capacity_limited_ = false;
    if (in_frames > max_frames_) {
        in_frames = max_frames_;
        capacity_limited_ = true;
    }
    assert(in.channels() == input_channels_);
    assert(out.channels() == output_channels_);

    // 位置 0 的抽头观察链输入（例如"源电平"）
    for (const TapSlot& slot : taps_) {
        if (slot.position == kTapBeforeAnyStage) {
            slot.tap->observe(in, in_frames);
        }
    }

    if (out_capacity == 0) {
        out.set_frames(0);
        return 0;
    }

    std::size_t produced = 0;
    if (stages_.empty()) {
        // 无阶段：直通（bit-exact）
        produced = std::min(in_frames, out_capacity);
        for (unsigned ch = 0; ch < input_channels_; ++ch) {
            std::copy_n(in.channel(ch), produced, out.channel(ch));
        }
    } else {
        const std::size_t last = stages_.size() - 1;
        std::size_t frames = in_frames;
        for (std::size_t i = 0; i < stages_.size(); ++i) {
            const ChannelBuffer& src = (i == 0) ? in : scratch_[i - 1];
            ChannelBuffer& dst = (i == last) ? out : scratch_[i];
            const std::size_t cap =
                (i == last) ? std::min(out_capacity, dst.capacity()) : dst.capacity();

            std::size_t got = 0;
            if (stages_[i]->info().rate_changing()) {
                // 变率阶段自己决定产出多少；它内部若被容量限制会自行报告
                got = stages_[i]->process_varying(src, frames, dst, cap);
                if (got > cap) {
                    got = cap;
                    capacity_limited_ = true;
                }
            } else {
                if (frames > cap) {
                    frames = cap;
                    capacity_limited_ = true;
                }
                stages_[i]->process(src, dst, frames);
                got = frames;
            }
            dst.set_frames(got);
            for (const TapSlot& slot : taps_) {
                if (slot.position == i + 1) {
                    slot.tap->observe(dst, got);
                }
            }
            frames = got;
        }
        produced = frames;
    }

    out.set_frames(produced);

    // 最终输出抽头
    for (const TapSlot& slot : taps_) {
        if (slot.position == kTapFinalOutput) {
            slot.tap->observe(out, produced);
        }
    }
    return produced;
}

void DspChain::process(const ChannelBuffer& in, ChannelBuffer& out, std::size_t frames) {
    // 帧数不变的入口：链里有变率阶段时必须改用 process_io（否则帧数对不上）
    assert(!rate_changing());
    assert(frames <= max_frames_);
    const std::size_t got = process_io(in, frames, out, out.capacity());
    assert(got == frames);
    (void)got;
}

void DspChain::reset() {
    for (const std::shared_ptr<DspStage>& stage : stages_) {
        stage->reset();
    }
    capacity_limited_ = false;
}

}  // namespace hrp::dsp
