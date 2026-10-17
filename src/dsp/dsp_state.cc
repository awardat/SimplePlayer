#include "hrp/dsp_state.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>

namespace hrp::dsp {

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
