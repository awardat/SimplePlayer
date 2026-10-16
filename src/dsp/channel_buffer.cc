#include "hrp/channel_buffer.hpp"

#include <algorithm>
#include <cassert>

namespace hrp::dsp {

ChannelBuffer::ChannelBuffer(unsigned channels, std::size_t capacity) {
    configure(channels, capacity);
}

void ChannelBuffer::configure(unsigned channels, std::size_t capacity) {
    channels_ = channels;
    capacity_ = capacity;
    frames_ = 0;
    data_.assign(static_cast<std::size_t>(channels) * capacity, 0.0);
}

void ChannelBuffer::set_frames(std::size_t n) noexcept {
    frames_ = std::min(n, capacity_);
}

double* ChannelBuffer::channel(unsigned ch) noexcept {
    assert(ch < channels_);
    assert(static_cast<std::size_t>(ch) * capacity_ < data_.size());
    return data_.data() + static_cast<std::size_t>(ch) * capacity_;
}

const double* ChannelBuffer::channel(unsigned ch) const noexcept {
    assert(ch < channels_);
    return data_.data() + static_cast<std::size_t>(ch) * capacity_;
}

void ChannelBuffer::clear(std::size_t frames) noexcept {
    const std::size_t n = std::min(frames, capacity_);
    for (unsigned ch = 0; ch < channels_; ++ch) {
        std::fill_n(channel(ch), n, 0.0);
    }
    frames_ = n;
}

}  // namespace hrp::dsp
