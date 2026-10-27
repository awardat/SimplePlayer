// SRC 流式适配（见头文件的契约说明）

#include <hrp/src_stream.hpp>

#include <algorithm>
#include <cstring>

namespace hrp::dsp {

bool SrcStream::prepare(const ResamplerConfig& config, unsigned channels,
                        std::size_t max_in_per_pull, std::string* error) {
    prepared_ = false;
    channels_ = 0;
    if (channels == 0) {
        if (error != nullptr) { *error = "通道数必须为正"; }
        return false;
    }
    if (max_in_per_pull == 0) {
        if (error != nullptr) { *error = "max_in_per_pull 必须为正"; }
        return false;
    }
    // ★ 源率 == 目标率 ⇒ 真旁通（不建 Resampler）★
    // 容差口径：相对 1e-12（与"变率判定"一致；原 dsp_graph 已随 2026-10-27 清理删除）。
    bypass_ = std::abs(config.in_rate / config.out_rate - 1.0) <= 1e-12;
    if (bypass_) {
        in_buf_ = ChannelBuffer(channels, max_in_per_pull);
        channels_ = channels;
        metrics_ = DesignMetrics{};   // 无滤波器 ⇒ 无设计指标
        ratio_ = 1.0;
        reset();
        prepared_ = true;
        return true;
    }
    rs_.emplace(config);
    if (!rs_->prepare(channels, max_in_per_pull, error)) {
        return false;
    }
    in_buf_ = ChannelBuffer(channels, max_in_per_pull);
    // 一次 process 最多吃 max_in_per_pull 帧 ⇒ 输出缓冲按 required_out_capacity 给足，
    // 否则 Resampler 会按 D2 的契约"不产出 + 置位"（而不是越界写）。
    out_buf_ = ChannelBuffer(channels, rs_->required_out_capacity(max_in_per_pull));
    metrics_ = rs_->metrics();   // 缓存自报值（未 prepare 时也能安全返回）
    ratio_ = rs_->ratio();
    channels_ = channels;
    reset();
    prepared_ = true;
    return true;
}

void SrcStream::reset() {
    if (rs_) { rs_->reset(); }
    // 旁通时无状态可复位（只清计数器）
    pending_ = 0;
    pending_pos_ = 0;
    input_end_ = false;
    drain_fed_ = false;
    finished_ = false;
}

std::size_t SrcStream::fill(const PullFn& pull, ChannelBuffer& dst, std::size_t frames) {
    if (!prepared_ || frames == 0 || dst.channels() < channels_) {
        return 0;
    }
    std::size_t written = 0;
    if (bypass_) {
        // ★ 真旁通：直接从 pull 拷到 dst（**不进入 SRC 级**：无卷积、无延迟、无状态）★
        while (written < frames && !input_end_) {
            const std::size_t need = std::min(in_buf_.capacity(), frames - written);
            const std::size_t got = pull(in_buf_, need);
            if (got == 0) {
                return written;   // 暂时饿死（不是结束）
            }
            for (unsigned ch = 0; ch < channels_; ++ch) {
                std::memcpy(dst.channel(ch) + written, in_buf_.channel(ch), got * sizeof(double));
            }
            written += got;
        }
        return written;
    }
    while (written < frames) {
        // 1) 先把上一轮产出但还没交出的余量搬走（**只做内存拷贝**）
        if (pending_pos_ < pending_) {
            const std::size_t n = std::min(frames - written, pending_ - pending_pos_);
            for (unsigned ch = 0; ch < channels_; ++ch) {
                std::memcpy(dst.channel(ch) + written, out_buf_.channel(ch) + pending_pos_,
                            n * sizeof(double));
            }
            written += n;
            pending_pos_ += n;
            continue;
        }
        // 2) 余量交完，需要新输出
        if (finished_) {
            break;
        }
        std::size_t got_in = 0;
        if (!input_end_) {
            got_in = pull(in_buf_, in_buf_.capacity());
            if (got_in == 0) {
                // 暂时没有（饿死）⇒ 交回已产出的帧，让调用方按既有契约补零并记 starvation。
                // **绝不**在这里排空 —— 那会把一次饿死当成流结束。
                return written;
            }
        }
        if (input_end_) {
            if (drain_fed_) {
                // 已经喂过排空块，且这次没有新输出 ⇒ 真的结束
                finished_ = true;
                break;
            }
            // 用**一块零**排空滤波器尾巴：线性相位 FIR 要前瞻 `taps_per_phase` 个输入样本，
            // 不喂这一块就会把最后那一段对应的输出截掉。
            const std::size_t zeros =
                std::min<std::size_t>(in_buf_.capacity(), rs_->config().taps_per_phase + 2);
            for (unsigned ch = 0; ch < channels_; ++ch) {
                std::memset(in_buf_.channel(ch), 0, zeros * sizeof(double));
            }
            got_in = zeros;
            drain_fed_ = true;
        }
        const std::size_t got = rs_->process(in_buf_, got_in, out_buf_, out_buf_.capacity());
        pending_ = got;
        pending_pos_ = 0;
        if (got == 0 && input_end_) {
            finished_ = true;
            break;
        }
    }
    return written;
}

}  // namespace hrp::dsp
