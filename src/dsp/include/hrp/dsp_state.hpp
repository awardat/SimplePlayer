// SimplePlayer —— DSP 状态：共享滤波方案、逐通道状态
//
// 这一组是架构约束的落地形态：
//   · 每通道状态放进容器，**禁止 left/right 命名变量**
//   · 系数表/滤波方案是**共享对象**，各通道引用（不是每通道一份拷贝）
//
// 注：旧仓库还有一条"抖动/噪声整形的 PRNG 逐通道独立"（决定 6）。本项目的不变量 1 是
// **零处理**（默认路径无抖动/无噪声整形），所以那条连同 `ChannelRng` 一起移除了；
// 将来若真要做抖动，必须按不变量 3 自报，并重新引入"逐通道独立种子"这条约束。
#pragma once

#include <cstddef>
#include <memory>
#include <vector>

namespace hrp::dsp {

// ---------------------------------------------------------------------
// 共享的滤波方案：**系数表只存一份**
//   8ch × 1M 抽头若每通道各存一份 = 内存爆炸。
// ---------------------------------------------------------------------
class FilterPlan {
public:
    static std::shared_ptr<const FilterPlan> make(std::vector<double> coeffs);

    [[nodiscard]] const double* coeffs() const noexcept { return coeffs_.data(); }
    [[nodiscard]] std::size_t taps() const noexcept { return coeffs_.size(); }

private:
    explicit FilterPlan(std::vector<double> coeffs);
    std::vector<double> coeffs_;
};

// ---------------------------------------------------------------------
// 逐通道 DSP 状态：**线性历史窗口**
//
// 为什么是线性窗口而不是环形缓冲：多输出分块内核（减少访存的优化方向）
// 需要连续访问 `window[n + j]`，环形缓冲会破坏连续性。
// 窗口布局： [ history_len 个历史样本 | block_capacity 个当前块 ]
// ---------------------------------------------------------------------
class ChannelState {
public:
    // history_len 通常为 taps-1；窗口总长 = history_len + block_capacity
    void configure(std::size_t history_len, std::size_t block_capacity);

    [[nodiscard]] std::size_t history_len() const noexcept { return history_len_; }
    [[nodiscard]] std::size_t block_capacity() const noexcept { return block_capacity_; }
    [[nodiscard]] std::size_t window_size() const noexcept { return window_.size(); }

    [[nodiscard]] double* window() noexcept { return window_.data(); }
    [[nodiscard]] const double* window() const noexcept { return window_.data(); }
    // 当前块应写入的位置
    [[nodiscard]] double* block_start() noexcept { return window_.data() + history_len_; }

    // 处理完 processed 帧后调用：把窗口末尾的 history_len 个样本移到开头，供下一块使用
    void commit(std::size_t processed) noexcept;

    void clear() noexcept;

private:
    std::vector<double> window_;
    std::size_t history_len_ = 0;
    std::size_t block_capacity_ = 0;
};

}  // namespace hrp::dsp
