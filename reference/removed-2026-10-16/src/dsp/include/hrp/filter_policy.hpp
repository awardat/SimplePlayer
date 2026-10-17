// HRPlayer —— 滤波器可用性策略（含"2 通道专用"限制）
//
// **这是本项目的新增设计，不是对原版的复刻。**
// 原版不按通道数硬性禁用滤波器（手册核对过），它的手段是：
//   · `-2s` 两阶段变体（降低负载、质量不变）
//   · 文档化的负载提示
//   · Multicore DSP 三态 + E 核卸载
// 我们额外增加一条**显式、可解释、可测试**的限制：某些极端滤波器只在 2ch 提供。
// 依据是 §11.8 的实测——这类滤波器在 2ch 下已经贴近实时边界，多通道必然无法实时。
//
// 设计原则：
//   · 数据驱动（一张表 + 一个判定函数），不是散落各处的 if
//   · 判定给出**量化依据**（预测负载）与**替代建议**，不静默拒绝
//   · 保守，且把"估计值尚未标定"这件事写在明面上
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace hrp::dsp {

enum class Availability {
    Allowed,     // 允许
    Warn,        // 允许但预计实时余量紧张
    Restricted,  // 不提供该组合
};

const char* to_string(Availability availability);

// 一个滤波器的成本画像
struct FilterCost {
    std::string name;
    // 目标采样率下每个输出样本需要的 MAC 数（= 有效抽头数）。
    // **量级估计**：滤波器设计器实现后需用实测标定（见 §11.8 基准）。
    std::uint64_t taps_per_output = 0;
    // 允许的最大输出通道数；0 = 不限制
    unsigned max_channels = 0;
    // 受限原因（面向用户）
    const char* restriction_reason = "";
};

struct AvailabilityVerdict {
    Availability state = Availability::Allowed;
    double predicted_load = 0.0;  // 预测单线程负载（>1 无法实时）
    std::string message;          // 面向用户的说明
    std::string suggestion;       // 替代建议（空 = 无）
};

// 判定：给定滤波器成本、输出通道数、输出采样率、实测单线程吞吐（MAC/s）
AvailabilityVerdict evaluate_filter(const FilterCost& cost, unsigned channels,
                                    double output_sample_rate,
                                    double measured_macs_per_sec);

// 负载阈值（与 §11.5 的预算模型一致）
inline constexpr double kLoadWarn = 0.7;    // 超过即提示紧张
inline constexpr double kLoadCannot = 1.0;  // 超过即无法实时

// ---------------------------------------------------------------------
// 内置表：**2 通道专用**滤波器（本项目新增限制）
//   estimated_taps 为该滤波器在最高常用输出率下的**量级估计**，尚未标定。
//   多通道下这些组合的预测负载远超 1（见 §11.8），因此直接不提供。
// ---------------------------------------------------------------------
const std::vector<FilterCost>& two_channel_only_filters();

// 按名字查表（找不到返回 nullptr）
const FilterCost* find_filter_cost(const std::string& name);

}  // namespace hrp::dsp
