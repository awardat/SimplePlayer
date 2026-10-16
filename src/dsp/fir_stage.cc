#include "hrp/fir_stage.hpp"

#include "hrp/fir_kernel.hpp"

#include <algorithm>
#include <cassert>

namespace hrp::dsp {

FirStage::FirStage(std::shared_ptr<const FilterPlan> plan, unsigned channels,
                   std::size_t latency_frames)
    : plan_(std::move(plan)), channels_(channels), latency_(latency_frames) {
    states_.resize(channels_);
}

StageInfo FirStage::info() const {
    StageInfo info;
    info.input_channels = channels_;
    info.output_channels = channels_;  // FIR 不改变通道数
    info.latency_frames = latency_;
    info.name = "fir";
    return info;
}

void FirStage::prepare(double /*sample_rate*/, unsigned /*max_channels*/,
                       std::size_t max_frames) {
    const std::size_t taps = plan_ ? plan_->taps() : 0;
    max_frames_ = max_frames;

    // 历史窗口 = taps-1 个历史样本 + max_frames 个当前块（分块内核需要连续访问）
    const std::size_t history = (taps == 0) ? 0 : (taps - 1);
    for (ChannelState& st : states_) {
        st.configure(history, max_frames);
    }

    // 分段数**只由滤波器与显式开关决定，绝不由线程数/池大小决定**。
    // 理由：一旦分段数随线程数变化，同一个滤波器在不同核数的机器上就会给出不同的比特，
    // "结果与线程数无关"这个不变量（也是我们全部并行测试的基础）立刻失效。
    // 代价：分段有固定开销（部分和缓冲 + 求和遍历），即使单线程也要付；
    // 因此提供显式开关 `set_segmentation_enabled(false)` 可整体关闭。
    //
    // 通道数条件是**配置**而非运行时状态，不影响可复现性。
    // 为什么加 channels <= 2：实机标定（225H，14 核）——
    //   · 2ch：仅通道并行最多 2 路（2.15x），4 线程反降到 2.13x；
    //          开分段后 4 线程到 3.97x → 接近翻倍，是**稳健的**收益（三轮测量一致）
    //   · 6/8ch：分段**没有显著收益**（±10%，落在测量噪声内）
    //     ⚠️ 早先"6/8ch 开分段慢约 20%"来自**被顺序偏置污染的测量**（见 §16.9）；
    //        改用交替采集后该差异消失，单线程开销也从 24% 降到 0–4%。
    // 即：分段只在"通道数不足以提供并行度"时才值得 —— 这是**简化**，不是修 bug。
    segments_ = 1;
    if (segmentation_enabled_ && taps >= kSegmentMinTaps) {
        const std::size_t need = static_cast<std::size_t>(kFixedSegments) * channels_ *
                                 max_frames * sizeof(double);
        if (need <= kPartialBudgetBytes) {
            segments_ = kFixedSegments;
        }
    }

    partials_.clear();
    if (segments_ > 1) {
        partials_.resize(static_cast<std::size_t>(channels_) * segments_);
        for (std::vector<double>& buf : partials_) {
            buf.assign(max_frames, 0.0);
        }
    }
}

void FirStage::segment_range(unsigned s, std::size_t& j_begin, std::size_t& j_end) const noexcept {
    const std::size_t taps = plan_ ? plan_->taps() : 0;
    if (segments_ <= 1) {
        j_begin = 0;
        j_end = taps;
        return;
    }
    j_begin = taps * s / segments_;
    j_end = taps * (s + 1) / segments_;
}

void FirStage::reset() {
    for (ChannelState& st : states_) {
        st.clear();
    }
    for (std::vector<double>& buf : partials_) {
        std::fill(buf.begin(), buf.end(), 0.0);
    }
}

void FirStage::process(const ChannelBuffer& in, ChannelBuffer& out, std::size_t frames) {
    const std::size_t taps = plan_ ? plan_->taps() : 0;

    if (bypass_ || taps == 0 || !plan_) {
        for (unsigned ch = 0; ch < channels_; ++ch) {
            std::copy_n(in.channel(ch), frames, out.channel(ch));
        }
        return;
    }

    const bool use_pool = (pool_ != nullptr) && (pool_->size() > 1);

    if (segments_ <= 1 || partials_.empty()) {
        // 仅按通道并行：各通道有独立 ChannelState 与输出区域 → 与串行逐位相同
        if (use_pool && channels_ >= 2) {
            pool_->parallel_for(channels_, 1,
                                [this, &in, &out, frames](std::size_t begin, std::size_t end) {
                                    for (std::size_t ch = begin; ch < end; ++ch) {
                                        process_channel(static_cast<unsigned>(ch), in, out, frames);
                                    }
                                });
        } else {
            for (unsigned ch = 0; ch < channels_; ++ch) {
                process_channel(ch, in, out, frames);
            }
        }
        return;
    }

    // 分段模式（对应手册 "Multicore DSP 勾选"：并行度可超过通道数，代价是额外开销）
    //   三步分开是为了避免并发写同一通道的历史窗口：
    //   1) 填窗口（每通道恰好一次）  2) 分段部分和（可跨通道×段并行）  3) 求和 + 提交历史
    auto fill = [this, &in, frames](std::size_t begin, std::size_t end) {
        for (std::size_t ch = begin; ch < end; ++ch) {
            fill_window(static_cast<unsigned>(ch), in, frames);
        }
    };
    if (use_pool && channels_ >= 2) {
        pool_->parallel_for(channels_, 1, fill);
    } else {
        fill(0, channels_);
    }

    const std::size_t items = static_cast<std::size_t>(channels_) * segments_;
    auto segments_body = [this, frames](std::size_t begin, std::size_t end) {
        for (std::size_t item = begin; item < end; ++item) {
            compute_segment(static_cast<unsigned>(item / segments_),
                            static_cast<unsigned>(item % segments_), frames);
        }
    };
    if (use_pool && items >= 2) {
        pool_->parallel_for(items, 1, segments_body);
    } else {
        segments_body(0, items);
    }

    auto combine = [this, &out, frames](std::size_t begin, std::size_t end) {
        for (std::size_t ch = begin; ch < end; ++ch) {
            combine_channel(static_cast<unsigned>(ch), out, frames);
        }
    };
    if (use_pool && channels_ >= 2) {
        pool_->parallel_for(channels_, 1, combine);
    } else {
        combine(0, channels_);
    }
}

void FirStage::process_channel(unsigned ch, const ChannelBuffer& in, ChannelBuffer& out,
                               std::size_t frames) {
    const std::size_t taps = plan_->taps();
    assert(frames <= states_[ch].block_capacity());

    fill_window(ch, in, frames);
    fir_process_block(plan_->coeffs(), taps, states_[ch].window(), frames, out.channel(ch));
    states_[ch].commit(frames);
}

void FirStage::fill_window(unsigned ch, const ChannelBuffer& in, std::size_t frames) {
    std::copy_n(in.channel(ch), frames, states_[ch].block_start());
}

void FirStage::compute_segment(unsigned ch, unsigned segment, std::size_t frames) {
    const std::size_t taps = plan_->taps();
    std::size_t j_begin = 0;
    std::size_t j_end = 0;
    segment_range(segment, j_begin, j_end);

    std::vector<double>& partial = partials_[static_cast<std::size_t>(ch) * segments_ + segment];
    fir_process_block_range(plan_->coeffs(), taps, states_[ch].window(), frames, partial.data(),
                            j_begin, j_end);
}

void FirStage::combine_channel(unsigned ch, ChannelBuffer& out, std::size_t frames) {
    double* dst = out.channel(ch);
    // 固定按段号升序求和 → 与线程数无关
    const std::vector<double>& first = partials_[static_cast<std::size_t>(ch) * segments_];
    std::copy_n(first.data(), frames, dst);
    for (unsigned s = 1; s < segments_; ++s) {
        const std::vector<double>& part = partials_[static_cast<std::size_t>(ch) * segments_ + s];
        for (std::size_t i = 0; i < frames; ++i) {
            dst[i] += part[i];
        }
    }
    states_[ch].commit(frames);
}

}  // namespace hrp::dsp
