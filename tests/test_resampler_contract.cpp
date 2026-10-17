// 重采样器的契约判据（D2 / D4）
//
// **D2**：`out_capacity` 不足时，`Resampler::process` 会"产出到容量为止 + 丢弃剩余输入 +
//   推进状态"。多次这样调用会让 `pos_ = half_ + out_index_·r − in_total_` 越来越负，
//   最终 `base = w + half_ + i + 1` 落到**窗口之前** ⇒ 越界读（未定义行为，
//   结果还会随块长/调用次数漂移）。
// **D4**：`lookahead_frames()` 返回 `half_`，但首个输出需要 `2·half_`（= taps）个输入样本
//   ⇒ 自报值少一半，调用方按自报值喂输入会**一个输出都拿不到**。

#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

#include <hrp/channel_buffer.hpp>
#include <hrp/resampler.hpp>

namespace {

using hrp::dsp::ChannelBuffer;
using hrp::dsp::Resampler;
using hrp::dsp::ResamplerConfig;

ResamplerConfig make_cfg(double in_rate, double out_rate) {
    ResamplerConfig cfg;
    cfg.in_rate = in_rate;
    cfg.out_rate = out_rate;
    return cfg;
}

void fill_sine(ChannelBuffer& b, std::size_t frames, double freq, double rate, double amp) {
    for (unsigned c = 0; c < b.channels(); ++c) {
        double* p = b.channel(c);
        for (std::size_t i = 0; i < frames; ++i) {
            p[i] = amp * std::sin(2.0 * 3.14159265358979323846 * freq * static_cast<double>(i) /
                                  rate);
        }
    }
    b.set_frames(frames);
}

}  // namespace

// D2：容量不足必须**明确失败且不改变状态**（以前会越界读 + 状态退化）
HRP_TEST(resampler_insufficient_capacity_fails_without_state_change) {
    Resampler rs(make_cfg(44100.0, 705600.0));
    std::string err;
    HRP_CHECK_EQ(rs.prepare(1, 1024, &err), true);

    const std::size_t frames = 1024;
    ChannelBuffer in(1, frames);
    fill_sine(in, frames, 1000.0, 44100.0, 0.5);

    // 参考：一次给足容量应该产出多少
    ChannelBuffer ref(1, rs.required_out_capacity(frames));
    const std::size_t ref_got = rs.process(in, frames, ref, ref.capacity());
    HRP_CHECK_EQ(ref_got > 0, true);

    // 重新来一遍：先连续三次"容量不足"（必须都不产出、不改变状态），再给足容量
    Resampler rs2(make_cfg(44100.0, 705600.0));
    HRP_CHECK_EQ(rs2.prepare(1, 1024, &err), true);
    ChannelBuffer tiny(1, 8);  // 远小于需要
    for (int k = 0; k < 3; ++k) {
        const std::size_t got = rs2.process(in, frames, tiny, tiny.capacity());
        HRP_CHECK_EQ(got, static_cast<std::size_t>(0));         // 明确失败：不产出
        HRP_CHECK_EQ(rs2.last_call_capacity_limited(), true);  // 且如实报告
    }
    ChannelBuffer after(1, rs2.required_out_capacity(frames));
    const std::size_t after_got = rs2.process(in, frames, after, after.capacity());

    // 失败的调用不得改变状态 ⇒ 两次输出必须逐位相同
    HRP_CHECK_EQ(after_got, ref_got);
    bool identical = (after_got == ref_got);
    for (std::size_t i = 0; identical && i < after_got; ++i) {
        if (after.channel(0)[i] != ref.channel(0)[i]) {
            identical = false;
        }
    }
    HRP_CHECK_EQ(identical, true);
}

// D4：自报的 lookahead 必须**精确** —— 喂这么多帧必须能产出至少 1 个输出
HRP_TEST(resampler_lookahead_is_exact) {
    Resampler rs(make_cfg(44100.0, 705600.0));
    std::string err;
    HRP_CHECK_EQ(rs.prepare(1, 4096, &err), true);

    const std::size_t la = rs.lookahead_frames();
    HRP_CHECK_EQ(la >= 1, true);

    ChannelBuffer in(1, la);
    fill_sine(in, la, 1000.0, 44100.0, 0.5);
    ChannelBuffer out(1, rs.required_out_capacity(la));
    const std::size_t got = rs.process(in, la, out, out.capacity());
    // ★ 修复前：la = half_ = 16，而首个输出需要 32 帧 ⇒ got == 0
    HRP_CHECK_EQ(got >= 1, true);
}
