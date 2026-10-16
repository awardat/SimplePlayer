// HRPlayer —— 多通道音频缓冲（平面/去交织）
//
// §13 决定 1：**逐通道连续存储（planar）**，绝不用 stereo-interleaved。
// 理由：SIMD 点积本来就是按通道连续样本写的（`fir_dot(系数, 输入, n)`）；
// 若用交织布局，所有内核签名都要重写。
//
// §13 决定 2：**通道数是运行期量**（不是模板/常量），因此矩阵阶段将来可以改变
// 通道数（5.1 → 2.0 下混）而无需重构。
#pragma once

#include <cstddef>
#include <vector>

namespace hrp::dsp {

class ChannelBuffer {
public:
    ChannelBuffer() = default;
    ChannelBuffer(unsigned channels, std::size_t capacity);

    // 重新配置（会重新分配；**不要在音频线程调用**）
    void configure(unsigned channels, std::size_t capacity);

    [[nodiscard]] unsigned channels() const noexcept { return channels_; }
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] std::size_t frames() const noexcept { return frames_; }

    // 设置当前有效帧数（钳制到 capacity）
    void set_frames(std::size_t n) noexcept;

    // 第 ch 通道的起始指针（连续 frames 个样本）
    [[nodiscard]] double* channel(unsigned ch) noexcept;
    [[nodiscard]] const double* channel(unsigned ch) const noexcept;

    void clear(std::size_t frames) noexcept;

private:
    unsigned channels_ = 0;
    std::size_t capacity_ = 0;
    std::size_t frames_ = 0;
    std::vector<double> data_;  // data_[ch * capacity_ + i]
};

}  // namespace hrp::dsp
