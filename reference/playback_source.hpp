#pragma once

// ============================================================================
// PlaybackSource —— 从源拉出**恰好请求数量**的帧（变量块长安全）
// ============================================================================
// 为什么需要它（真实教训）：
//   设备缓冲可能很小（实测 144 帧 / 3 ms）。如果按"固定读一大块源数据 -> 过链 ->
//   只取设备缓冲装得下的部分"，**多出来的帧会被静默丢弃**：喂 2048 帧源数据、
//   重采样后应产出约 2229 帧，却只保留 144 帧 —— 2085 帧消失。
//   听起来不是"音质差"，而是**噪音**（音频被切碎再拼接）。
//
//   所以拉取必须"按需读源"：需要多少输出帧，就只读相应数量的输入帧，
//   再把链多产出的少量余量**留存到下一次**，绝不丢弃。
//
// 与设计约束的关系（§13）：
//   这条路径的正确性依赖"结果与块长无关"——链本身是块长无关的，
//   因此**小步拉取与整块拉取必须逐位相同**，这正是单元测试钉住的判据。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <functional>

#include <hrp/channel_buffer.hpp>
#include <hrp/dsp_graph.hpp>

namespace hrp::io {

class PlaybackSource {
public:
    // 读取至多 max_frames 帧源数据；返回 0 表示源结束
    using ReadFn = std::function<std::size_t(hrp::dsp::ChannelBuffer&, std::size_t)>;

    PlaybackSource(hrp::dsp::DspChain& chain, ReadFn read, unsigned channels,
                   std::size_t block_frames, std::size_t carry_capacity = 8192)
        : chain_(chain),
          read_(std::move(read)),
          channels_(channels),
          in_(channels, block_frames),
          tmp_(channels, std::max<std::size_t>(chain.required_out_capacity(block_frames), 64)),
          carry_(channels, carry_capacity) {}

    // 拉取至多 frames 帧到 out（第 0 帧起）。返回实际帧数；0 = 源结束。
    std::size_t pull(hrp::dsp::ChannelBuffer& out, std::size_t frames) {
        if (frames == 0) {
            out.set_frames(0);
            return 0;
        }
        std::size_t filled = 0;

        // 1) 先消费上一次留下的余量
        if (carry_len_ > 0) {
            const std::size_t n = std::min(carry_len_, frames);
            for (unsigned ch = 0; ch < channels_; ++ch) {
                std::memcpy(out.channel(ch), carry_.channel(ch), n * sizeof(double));
            }
            carry_len_ -= n;
            if (carry_len_ > 0) {
                for (unsigned ch = 0; ch < channels_; ++ch) {
                    std::memmove(carry_.channel(ch), carry_.channel(ch) + n,
                                 carry_len_ * sizeof(double));
                }
            }
            filled = n;
        }

        // 2) 不足则按需读源：需要多少输出就只读相应输入（+少量余量），
        //    绝不让链产出的帧超出 out 容量而被截断。
        const double ratio = chain_.rate_ratio();
        while (filled < frames && !finished_) {
            const std::size_t need_out = frames - filled;
            std::size_t need_in = static_cast<std::size_t>(
                                      std::ceil(static_cast<double>(need_out) * ratio)) +
                                  8;
            need_in = std::clamp<std::size_t>(need_in, 1, in_.capacity());
            const std::size_t got_in = read_(in_, need_in);
            if (got_in == 0) {
                finished_ = true;
                break;
            }
            const std::size_t got = chain_.process_io(in_, got_in, tmp_, tmp_.capacity());
            const std::size_t take = std::min(got, need_out);
            if (take > 0) {
                for (unsigned ch = 0; ch < channels_; ++ch) {
                    std::memcpy(out.channel(ch) + filled, tmp_.channel(ch), take * sizeof(double));
                }
            }
            filled += take;
            if (got > take) {
                const std::size_t extra = got - take;
                if (carry_len_ + extra <= carry_.capacity()) {
                    for (unsigned ch = 0; ch < channels_; ++ch) {
                        std::memcpy(carry_.channel(ch) + carry_len_, tmp_.channel(ch) + take,
                                    extra * sizeof(double));
                    }
                    carry_len_ += extra;
                } else {
                    ++overflow_events_;  // 记账：余量装不下（设计上不该发生）
                }
            }
        }

        out.set_frames(filled);
        total_ += filled;
        return filled;
    }

    [[nodiscard]] bool finished() const noexcept { return finished_; }
    [[nodiscard]] std::size_t total() const noexcept { return total_; }
    [[nodiscard]] std::size_t carry_pending() const noexcept { return carry_len_; }
    // 余量缓冲溢出的次数；只要不为 0 就说明容量估算错了
    [[nodiscard]] std::size_t overflow_events() const noexcept { return overflow_events_; }
    // 源侧的链容量被撑爆的次数（链自己记账）
    [[nodiscard]] bool chain_capacity_limited() const noexcept {
        return chain_.last_call_capacity_limited();
    }

private:
    hrp::dsp::DspChain& chain_;
    ReadFn read_;
    unsigned channels_ = 0;
    hrp::dsp::ChannelBuffer in_;
    hrp::dsp::ChannelBuffer tmp_;
    hrp::dsp::ChannelBuffer carry_;
    std::size_t carry_len_ = 0;
    std::size_t total_ = 0;
    std::size_t overflow_events_ = 0;
    bool finished_ = false;
};

}  // namespace hrp::io
