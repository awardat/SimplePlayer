#include "hrp/filter_policy.hpp"

#include <algorithm>
#include <cstdio>

namespace hrp::dsp {

const char* to_string(Availability availability) {
    switch (availability) {
        case Availability::Allowed:
            return "允许";
        case Availability::Warn:
            return "允许（实时余量紧张）";
        case Availability::Restricted:
            return "不提供";
    }
    return "未知";
}

const std::vector<FilterCost>& two_channel_only_filters() {
    // 说明：
    //   · 这些滤波器的共同点是**抽头数极大**（几十万到上百万级），
    //     以至于 2ch 下已贴近或超过实时能力（§11.8 实测：sinc-M 级 2ch/4T 负载 1.02）。
    //   · 多通道下负载按通道数线性放大，必然无法实时，故直接不提供。
    //   · `taps_per_output` 为量级估计；滤波器设计器实现后必须用实测替换。
    static const std::vector<FilterCost> kTable = {
        {"sinc-M", 62500, 2, "抽头数极大，2ch 已贴近实时边界；多通道必然无法实时"},
        {"sinc-Mx", 62500, 2, "抽头数极大，2ch 已贴近实时边界；多通道必然无法实时"},
        {"sinc-L", 250000, 2, "抽头数为 sinc-M 的约 4 倍，仅 2ch 有意义"},
        {"sinc-Lh", 125000, 2, "抽头数极大，仅 2ch 有意义"},
        {"sinc-long", 250000, 2, "抽头数极大，仅 2ch 有意义"},
        {"closed-form", 500000, 2, "闭式解滤波器抽头数极大，仅 2ch 有意义"},
        {"poly-sinc-ext2-xla", 32768, 2, "超长变体，与 §11.8 实测的长抽头场景同级"},
        {"poly-sinc-gauss-xla", 32768, 2, "超长变体，与 §11.8 实测的长抽头场景同级"},
    };
    return kTable;
}

const FilterCost* find_filter_cost(const std::string& name) {
    const std::vector<FilterCost>& table = two_channel_only_filters();
    const auto it = std::find_if(table.begin(), table.end(),
                                 [&name](const FilterCost& c) { return c.name == name; });
    return (it == table.end()) ? nullptr : &*it;
}

AvailabilityVerdict evaluate_filter(const FilterCost& cost, unsigned channels,
                                    double output_sample_rate, double measured_macs_per_sec) {
    AvailabilityVerdict verdict;
    if (channels == 0 || output_sample_rate <= 0.0 || measured_macs_per_sec <= 0.0) {
        verdict.message = "参数无效，无法评估";
        return verdict;
    }

    const double required =
        static_cast<double>(cost.taps_per_output) * static_cast<double>(channels) *
        output_sample_rate;
    verdict.predicted_load = required / measured_macs_per_sec;

    char buf[256];

    // 1) **硬性通道数限制**（本项目新增策略，与负载无关）
    if (cost.max_channels != 0 && channels > cost.max_channels) {
        verdict.state = Availability::Restricted;
        std::snprintf(buf, sizeof(buf), "「%s」最多支持 %u 通道：%s", cost.name.c_str(),
                      cost.max_channels, cost.restriction_reason);
        verdict.message = buf;
        std::snprintf(buf, sizeof(buf),
                      "建议改用两阶段变体（如 %s-2s，负载更低、质量不变），或降低通道数",
                      cost.name.c_str());
        verdict.suggestion = buf;
        return verdict;
    }

    // 2) 负载判定 —— **只提示，不静默拒绝**（与原版"文档化负载提示"思路一致：
    //    实测数据来自本机，用户机器可能更快，且 DSP 是异步的，应由用户决定）
    if (verdict.predicted_load > kLoadCannot) {
        verdict.state = Availability::Warn;
        std::snprintf(buf, sizeof(buf), "预计无法实时：%u 通道 × %.0f Hz 的预测负载为 %.2f",
                      channels, output_sample_rate, verdict.predicted_load);
        verdict.message = buf;
        verdict.suggestion = "建议改用 -2s 两阶段变体，或降低输出采样率/通道数";
        return verdict;
    }
    if (verdict.predicted_load > kLoadWarn) {
        verdict.state = Availability::Warn;
        std::snprintf(buf, sizeof(buf), "实时余量紧张：预测负载 %.2f（>%.1f 即提示）",
                      verdict.predicted_load, kLoadWarn);
        verdict.message = buf;
        verdict.suggestion = "若出现断续，可改用 -2s 两阶段变体";
        return verdict;
    }

    verdict.state = Availability::Allowed;
    std::snprintf(buf, sizeof(buf), "预测负载 %.3f，余量充足", verdict.predicted_load);
    verdict.message = buf;
    return verdict;
}

}  // namespace hrp::dsp
