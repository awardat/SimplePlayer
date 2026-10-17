#include <hrp/resampler_stage.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hrp::dsp {

ResamplerStage::ResamplerStage(ResamplerConfig config, unsigned channels)
    : config_(config), channels_(channels), rs_(config) {}

StageInfo ResamplerStage::info() const {
    StageInfo out;
    out.input_channels = channels_;
    out.output_channels = channels_;  // 重采样不改变通道数
    // 群延迟已由读前瞻补偿，对上层报告 0（需要对齐时用 lookahead_frames()）
    out.latency_frames = 0;
    out.rate_ratio = config_.out_rate / config_.in_rate;
    out.name = "resampler";
    return out;
}

void ResamplerStage::prepare(double sample_rate, unsigned max_channels, std::size_t max_frames) {
    prepared_ = false;
    bypass_ = false;
    prepared_input_rate_ = sample_rate;
    if (channels_ == 0 || max_channels < channels_ || max_frames == 0) {
        return;
    }
    // 链传入的采样率必须与配置的输入率一致，否则比值错、音高就错。
    // 这里不做"自动改正"：静默用错比值比直接失败危险得多。
    const double tol = 1e-9 * std::max(1.0, std::abs(sample_rate));
    if (!(std::abs(sample_rate - config_.in_rate) <= tol)) {
        return;
    }
    // ★ D3：输入率 == 输出率 ⇒ **位精确旁通** ★
    // 仍然建 Resampler 跑多相插值的话：① passband_scale=0.98 的低通会改变样值；
    // ② 读前瞻会让首批少产出、帧数不再守恒。两者都是"默默处理了"，违反不变量 1。
    const double rate_tol = 1e-12 * std::max(1.0, std::abs(config_.in_rate));
    if (std::abs(config_.out_rate - config_.in_rate) <= rate_tol) {
        bypass_ = true;
        prepared_ = true;
        return;
    }
    rs_ = Resampler(config_);
    rs_.set_thread_pool(pool_);
    if (!rs_.prepare(channels_, max_frames)) {
        return;
    }
    prepared_ = true;
}

bool ResamplerStage::validate(std::string& error) const {
    error.clear();
    if (channels_ == 0) {
        error = "ResamplerStage: 通道数必须为正";
        return false;
    }
    if (!prepared_) {
        error = std::string("ResamplerStage: prepare 失败 —— 链传入采样率 ") +
                std::to_string(prepared_input_rate_) + "，而配置的输入率是 " +
                std::to_string(config_.in_rate) +
                "（两者必须一致；否则输出音高会错）。也可能是参数非法或缓冲不足。";
        return false;
    }
    return true;
}

void ResamplerStage::process(const ChannelBuffer& in, ChannelBuffer& out, std::size_t frames) {
    // 变率阶段的"帧数不变"入口在语义上不成立（帧数本来就会变），
    // 链对变率阶段总是调用 process_varying。这里保留一个合理行为以便单独使用：
    // 尽量产出到 out 容量为止。
    (void)process_varying(in, frames, out, out.capacity());
}

std::size_t ResamplerStage::process_varying(const ChannelBuffer& in, std::size_t in_frames,
                                            ChannelBuffer& out, std::size_t out_capacity) {
    if (!prepared_) {
        out.set_frames(0);
        return 0;
    }
    if (bypass_) {
        // 位精确旁通：直接拷贝，帧数与内容都不变。
        // 容量不足时**明确失败**（不产出、不截断）—— 与 Resampler 的契约一致。
        if (in_frames > out_capacity) {
            out.set_frames(0);
            return 0;
        }
        const unsigned n_ch = std::min(channels_, std::min(in.channels(), out.channels()));
        for (unsigned c = 0; c < n_ch; ++c) {
            std::memcpy(out.channel(c), in.channel(c), in_frames * sizeof(double));
        }
        out.set_frames(in_frames);
        return in_frames;
    }
    return rs_.process(in, in_frames, out, out_capacity);
}

void ResamplerStage::reset() {
    rs_.reset();
}

}  // namespace hrp::dsp
