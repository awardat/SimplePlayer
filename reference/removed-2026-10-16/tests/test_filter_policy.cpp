#include "test_framework.hpp"

#include "hrp/filter_policy.hpp"

#include <string>

using namespace hrp::dsp;

// ---------------------------------------------------------------------
// 负载判定
// ---------------------------------------------------------------------
HRP_TEST(filter_policy_allows_light_filter_with_many_channels) {
    const FilterCost light{"poly-sinc-gauss", 512, 0, ""};
    const AvailabilityVerdict v = evaluate_filter(light, 8, 705600.0, 20e9);
    HRP_CHECK(v.state == Availability::Allowed);
    HRP_CHECK(v.predicted_load < 0.2);
    HRP_CHECK(v.suggestion.empty());
    HRP_CHECK(!v.message.empty());
}

HRP_TEST(filter_policy_warns_when_load_is_tight) {
    const FilterCost cost{"x", 1000, 0, ""};
    // required = 1000 × 2 × 48000 = 9.6e7；thr = 1.2e8 → 负载 0.8（在 0.7~1.0 之间）
    const AvailabilityVerdict v = evaluate_filter(cost, 2, 48000.0, 1.2e8);
    HRP_CHECK(v.state == Availability::Warn);
    HRP_CHECK(v.predicted_load > kLoadWarn);
    HRP_CHECK(v.predicted_load <= kLoadCannot);
    HRP_CHECK(!v.suggestion.empty());
}

// 负载超过 1 时**只提示不禁止**（原版哲学：给建议，由用户决定）
HRP_TEST(filter_policy_warns_but_does_not_block_on_overload) {
    const FilterCost cost{"heavy", 100000, 0, ""};
    const AvailabilityVerdict v = evaluate_filter(cost, 8, 705600.0, 20e9);
    HRP_CHECK(v.state == Availability::Warn);
    HRP_CHECK(v.predicted_load > 1.0);
    HRP_CHECK(v.message.find("无法实时") != std::string::npos);
    HRP_CHECK(!v.suggestion.empty());
}

// ---------------------------------------------------------------------
// 2 通道专用限制（本项目新增策略）
// ---------------------------------------------------------------------
HRP_TEST(filter_policy_restricts_2ch_only_filter_for_multichannel) {
    const FilterCost* sinc_m = find_filter_cost("sinc-M");
    HRP_CHECK(sinc_m != nullptr);
    HRP_CHECK_EQ(sinc_m->max_channels, 2u);

    // 2ch：允许（可能提示负载紧张，但不应被拒绝）
    const AvailabilityVerdict two = evaluate_filter(*sinc_m, 2, 705600.0, 20e9);
    HRP_CHECK(two.state != Availability::Restricted);

    // >2ch：硬性不提供，并给出替代建议
    for (unsigned channels : {3u, 6u, 8u, 128u}) {
        const AvailabilityVerdict v = evaluate_filter(*sinc_m, channels, 705600.0, 20e9);
        HRP_CHECK(v.state == Availability::Restricted);
        HRP_CHECK(v.message.find("最多支持 2 通道") != std::string::npos);
        HRP_CHECK(v.suggestion.find("-2s") != std::string::npos);
    }
}

HRP_TEST(filter_policy_table_is_wellformed) {
    const std::vector<FilterCost>& table = two_channel_only_filters();
    HRP_CHECK(!table.empty());
    for (const FilterCost& c : table) {
        HRP_CHECK(!c.name.empty());
        HRP_CHECK_EQ(c.max_channels, 2u);
        HRP_CHECK(c.taps_per_output > 0);
        HRP_CHECK(c.restriction_reason != nullptr && c.restriction_reason[0] != '\0');
        // 表内每一项都能按名字查到
        HRP_CHECK(find_filter_cost(c.name) != nullptr);
    }
    HRP_CHECK(find_filter_cost("no-such-filter") == nullptr);
}

HRP_TEST(filter_policy_two_channel_filters_are_all_heavy) {
    // 表里的每一项在 8ch、高输出率下负载都应远超 1 —— 否则限制没有依据
    for (const FilterCost& c : two_channel_only_filters()) {
        const AvailabilityVerdict v = evaluate_filter(c, 8, 705600.0, 20e9);
        HRP_CHECK(v.predicted_load > 1.0);
    }
}

HRP_TEST(filter_policy_handles_invalid_parameters) {
    const FilterCost cost{"z", 100, 0, ""};
    // 通道数为 0：不评估（保持默认 Allowed，但给出说明）
    HRP_CHECK(evaluate_filter(cost, 0, 48000.0, 1e9).state == Availability::Allowed);
    // 采样率/吞吐非法：给出说明而不是瞎算
    HRP_CHECK(!evaluate_filter(cost, 2, 0.0, 1e9).message.empty());
    HRP_CHECK(!evaluate_filter(cost, 2, 48000.0, 0.0).message.empty());
}

HRP_TEST(filter_policy_availability_names) {
    HRP_CHECK(std::string(to_string(Availability::Allowed)).find("允许") != std::string::npos);
    HRP_CHECK(std::string(to_string(Availability::Warn)).find("紧张") != std::string::npos);
    HRP_CHECK(std::string(to_string(Availability::Restricted)).find("不提供") != std::string::npos);
}
