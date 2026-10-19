#pragma once

// ============================================================================
// SRC 流式适配（M3 接线用）
// ============================================================================
// 播放路径的形态是"**按需取帧**"：设备要 N 个输出帧，播放器就去源侧取输入。
// 升频插在中间之后，这段逻辑变成：
//
//     设备要 N 帧 → 源侧取输入 → 多相重采样 → 交出 N 帧（或更少）
//
// 本类把这段收成一个**可判据**的小对象（而不是散在 tools/player/main.cpp 里）：
//   · `fill()` 的契约与 `StagedSource::take` 一致 —— **只做内存拷贝**，实时安全
//     （输入由调用方通过 `pull` 回调提供；回调同样只该做内存拷贝，I/O 留在安全点）；
//   · **块长无关**：同一素材无论每次要多少帧，输出必须逐位相同（判据钉住）；
//   · **尾巴排空**：输入取尽后用**一块零**把滤波器尾巴排出来 —— 否则最后 `taps_per_phase`
//     个输入样本对应的输出会被截掉（线性相位 FIR 的前瞻需求）；
//   · **零延迟**：整数样本对齐（`latency_frames() == 0`）；残余的 `1/(2P)` 输入样本分数延迟
//     由 `metrics().latency_fraction_input` 如实自报（见 resampler.hpp 的说明）。

#include <cstddef>
#include <functional>
#include <optional>
#include <string>

#include <hrp/channel_buffer.hpp>
#include <hrp/resampler.hpp>

namespace hrp::dsp {

class SrcStream {
  public:
    // 取输入：把至多 frames 帧写进 dst，返回**实际取到**的帧数。
    // ★ 返回 0 只表示"**暂时**没有"（饿死），**不代表流结束** ★ ——
    // 一次饿死若被当成"输入已尽"，就会去排空尾巴并把流提前收尾。
    // 真正的结束由调用方通过 `mark_input_end()` 显式声明（对应 StagedSource::at_end()）。
    using PullFn = std::function<std::size_t(ChannelBuffer& dst, std::size_t frames)>;

    // max_in_per_pull：单次向 pull 要多少帧（决定内部缓冲与一次 process 的规模）。
    [[nodiscard]] bool prepare(const ResamplerConfig& config, unsigned channels,
                               std::size_t max_in_per_pull, std::string* error = nullptr);

    // 产出至多 frames 个输出帧，返回实际产出。
    // 返回 0 ⇒ 流已结束（输入取尽且尾巴已排空）。
    std::size_t fill(const PullFn& pull, ChannelBuffer& dst, std::size_t frames);

    [[nodiscard]] bool prepared() const noexcept { return prepared_; }
    // ★ 真旁通 ★（2026-10-19）：源率 == 目标率时**不建 Resampler、不卷积、不引入延迟**，
    // `fill()` 直接从 pull 拷到 dst。规范见 README §0「关闭 = 真旁通」。
    // **为什么必须单独判**：位精确分不出"没做"与"×1.0"，而 `Resampler` 在 ratio == 1 时
    // 仍是一个低通滤波器（不是恒等）—— 它会把信号带限到 0.49·fs。所以这里必须显式旁通。
    [[nodiscard]] bool is_bypass() const noexcept { return bypass_; }
    // 调用方声明"源已经取尽"⇒ 下一次 fill 会用一块零排空滤波器尾巴，然后结束
    void mark_input_end() noexcept { input_end_ = true; }
    [[nodiscard]] bool input_end() const noexcept { return input_end_; }
    [[nodiscard]] bool finished() const noexcept { return finished_; }
    [[nodiscard]] unsigned channels() const noexcept { return channels_; }
    [[nodiscard]] double ratio() const noexcept { return ratio_; }
    [[nodiscard]] std::size_t latency_frames() const noexcept { return 0; }
    // 设计指标（prepare 时缓存 ⇒ 未 prepare 时也能安全返回）
    [[nodiscard]] const DesignMetrics& metrics() const noexcept { return metrics_; }
    [[nodiscard]] const Resampler* resampler() const noexcept { return rs_ ? &*rs_ : nullptr; }

    void reset();

  private:
    // `Resampler` 没有默认构造（必须带配置）⇒ 用 optional，prepare 时 emplace
    std::optional<Resampler> rs_;
    DesignMetrics metrics_{};   // prepare 时缓存（自报用）
    double ratio_ = 1.0;
    ChannelBuffer in_buf_;
    ChannelBuffer out_buf_;
    unsigned channels_ = 0;
    std::size_t pending_ = 0;      // out_buf_ 里已产出但还没交出的帧数
    std::size_t pending_pos_ = 0;  // 已交出的位置
    bool prepared_ = false;
    bool bypass_ = false;   // 源率 == 目标率 ⇒ 真旁通（不建 Resampler）
    bool input_end_ = false;    // 调用方已声明"源取尽"（不是"暂时饿死"）
    bool drain_fed_ = false;    // 已经喂过排空用的零块
    bool finished_ = false;     // 排空也做完了
};

}  // namespace hrp::dsp
