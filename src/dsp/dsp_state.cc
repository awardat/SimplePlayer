#include "hrp/dsp_state.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>

namespace hrp::dsp {

// ---------------------------------------------------------------------
// ChannelRng
// ---------------------------------------------------------------------
void ChannelRng::seed(std::uint64_t s) noexcept {
    // 0 是 xorshift 的不动点，必须避开
    state_ = (s == 0) ? 0x9E3779B97F4A7C15ull : s;
    // 先搅拌几轮，避免相邻种子初期相关
    for (int i = 0; i < 4; ++i) {
        (void)next_u64();
    }
}

std::uint64_t ChannelRng::next_u64() noexcept {
    std::uint64_t x = state_;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    state_ = x;
    return x * 0x2545F4914F6CDD1Dull;
}

double ChannelRng::next_bipolar() noexcept {
    // 取高 53 位映射到 [0,1)，再平移到 [-1,1)
    const std::uint64_t v = next_u64() >> 11;  // 53 bits
    const double unit = static_cast<double>(v) * (1.0 / 9007199254740992.0);  // 2^-53
    return unit * 2.0 - 1.0;
}

// ---------------------------------------------------------------------
// FilterPlan
// ---------------------------------------------------------------------
FilterPlan::FilterPlan(std::vector<double> coeffs) : coeffs_(std::move(coeffs)) {}

std::shared_ptr<const FilterPlan> FilterPlan::make(std::vector<double> coeffs) {
    return std::shared_ptr<const FilterPlan>(new FilterPlan(std::move(coeffs)));
}

// ---------------------------------------------------------------------
// ChannelState
// ---------------------------------------------------------------------
void ChannelState::configure(std::size_t history_len, std::size_t block_capacity) {
    history_len_ = history_len;
    block_capacity_ = block_capacity;
    window_.assign(history_len + block_capacity, 0.0);
}

void ChannelState::clear() noexcept {
    for (double& v : window_) {
        v = 0.0;
    }
}

void ChannelState::commit(std::size_t processed) noexcept {
    if (history_len_ == 0) {
        return;
    }
    const std::size_t n = std::min(processed, block_capacity_);
    const std::size_t avail = history_len_ + n;  // 历史 + 本块的有效样本数
    const std::size_t keep = std::min(history_len_, avail);
    const std::size_t src = avail - keep;

    if (keep != 0 && src != 0) {
        std::memmove(window_.data(), window_.data() + src, keep * sizeof(double));
    }
    // 历史区未填满的部分清零，避免残留（也便于调试）
    std::fill(window_.begin(), window_.begin() + static_cast<std::ptrdiff_t>(history_len_ - keep),
              0.0);
}

}  // namespace hrp::dsp
