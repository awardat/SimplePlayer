// DSP 阶段链的契约判据（D1 / D3）
//
// **D1**：`DspChain::prepare` 曾把**链输入**的 `max_frames` 传给每一级，而变率阶段之后的阶段
//   实际会收到 `max_frames × 累计比率` 帧 ⇒ FIR 的窗口按旧的（小的）值分配 ⇒ **越界写**
//   （审核报告实测：发布构建堆破坏 0xC0000374，越界约 119 KB）。
// **D3**：帧数不变入口 `process()` 断言 `got == frames`，但 1:1 的 `ResamplerStage` 仍走
//   `process_varying`（读前瞻导致首次少产出）⇒ 链少产出而调用方以为满帧；
//   而且 1:1 的 SRC 本身会低通（`passband_scale = 0.98` ⇒ 截止 0.49）⇒ 违反"默认路径零处理"。

#include "test_framework.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>

#include <hrp/channel_buffer.hpp>
#include <hrp/dsp_graph.hpp>
#include <hrp/resampler.hpp>
#include <hrp/resampler_stage.hpp>

namespace {

using hrp::dsp::ChannelBuffer;
using hrp::dsp::DspChain;
using hrp::dsp::DspStage;
using hrp::dsp::StageInfo;

// 探针阶段：记录 prepare 收到的 max_frames，并按 ratio 改变帧数。
// 用它而不是真 FIR：D1 的真实后果是越界写（会崩测试进程），
// 而"每级拿到的 max_frames 是否覆盖它实际收到的帧数"可以被精确断言。
class ProbeStage : public DspStage {
public:
    ProbeStage(double ratio, unsigned channels) : ratio_(ratio), channels_(channels) {}

    [[nodiscard]] StageInfo info() const override {
        StageInfo i;
        i.input_channels = channels_;
        i.output_channels = channels_;
        i.rate_ratio = ratio_;
        i.name = "probe";
        return i;
    }
    void prepare(double, unsigned, std::size_t max_frames) override { max_frames_ = max_frames; }
    void process(const ChannelBuffer& in, ChannelBuffer& out, std::size_t frames) override {
        for (unsigned c = 0; c < channels_; ++c) {
            std::copy_n(in.channel(c), frames, out.channel(c));
        }
        processed_ = frames;
    }
    std::size_t process_varying(const ChannelBuffer& in, std::size_t in_frames, ChannelBuffer& out,
                                std::size_t out_capacity) override {
        const auto want = static_cast<std::size_t>(static_cast<double>(in_frames) * ratio_);
        const std::size_t n = std::min(want, out_capacity);
        for (unsigned c = 0; c < channels_; ++c) {
            std::copy_n(in.channel(c), n, out.channel(c));
        }
        processed_ = n;
        return n;
    }

    std::size_t max_frames_ = 0;  // prepare 收到的
    std::size_t processed_ = 0;   // 最后一次处理的帧数

private:
    double ratio_;
    unsigned channels_;
};

void fill_ramp(ChannelBuffer& b, std::size_t frames, double scale) {
    for (unsigned c = 0; c < b.channels(); ++c) {
        double* p = b.channel(c);
        for (std::size_t i = 0; i < frames; ++i) {
            p[i] = scale * (static_cast<double>(i) / static_cast<double>(frames) - 0.5);
        }
    }
    b.set_frames(frames);
}

}  // namespace

// D1：每一级 prepare 收到的 max_frames 必须覆盖"它实际可能收到的帧数"
HRP_TEST(dsp_chain_max_frames_follows_position) {
    auto s1 = std::make_shared<ProbeStage>(1.0, 2);
    auto s2 = std::make_shared<ProbeStage>(16.0, 2);  // 变率阶段：输出 16×
    auto s3 = std::make_shared<ProbeStage>(1.0, 2);   // 在变率之后 ⇒ 可能收到 16× 帧

    DspChain chain;
    chain.add_stage(s1);
    chain.add_stage(s2);
    chain.add_stage(s3);
    std::string err;
    HRP_CHECK_EQ(chain.prepare(48000.0, 2, 1024, err), true);

    HRP_CHECK_EQ(s1->max_frames_ >= 1024, true);
    HRP_CHECK_EQ(s2->max_frames_ >= 1024, true);
    // ★ 关键：第 3 级在 16× 变率之后，实际会收到 16384 帧
    HRP_CHECK_EQ(s3->max_frames_ >= 1024 * 16, true);
    HRP_CHECK_EQ(chain.required_out_capacity(1024) >= 1024 * 16, true);
}

// D1 的另一半：真的把 16× 的帧数走一遍（发布构建下越界写会堆破坏）
HRP_TEST(dsp_chain_rate_changing_runs_without_overflow) {
    auto s1 = std::make_shared<ProbeStage>(1.0, 2);
    auto s2 = std::make_shared<ProbeStage>(16.0, 2);
    auto s3 = std::make_shared<ProbeStage>(1.0, 2);

    DspChain chain;
    chain.add_stage(s1);
    chain.add_stage(s2);
    chain.add_stage(s3);
    std::string err;
    HRP_CHECK_EQ(chain.prepare(48000.0, 2, 1024, err), true);

    ChannelBuffer in(2, 1024);
    ChannelBuffer out(2, chain.required_out_capacity(1024));
    fill_ramp(in, 1024, 1.0);

    const std::size_t got = chain.process_io(in, 1024, out, out.capacity());
    HRP_CHECK_EQ(got, static_cast<std::size_t>(1024 * 16));
    HRP_CHECK_EQ(s3->processed_, static_cast<std::size_t>(1024 * 16));  // 第 3 级确实收到 16× 帧
    HRP_CHECK_EQ(chain.last_call_capacity_limited(), false);
}

// D3：1:1 的 ResamplerStage 必须**位精确旁通**
HRP_TEST(dsp_chain_one_to_one_resampler_is_bit_exact) {
    hrp::dsp::ResamplerConfig cfg;
    cfg.in_rate = 44100.0;
    cfg.out_rate = 44100.0;
    auto stage = std::make_shared<hrp::dsp::ResamplerStage>(cfg, 2);
    HRP_CHECK_EQ(stage->info().rate_changing(), false);

    DspChain chain;
    chain.add_stage(stage);
    std::string err;
    HRP_CHECK_EQ(chain.prepare(44100.0, 2, 1024, err), true);
    HRP_CHECK_EQ(chain.rate_changing(), false);

    ChannelBuffer in(2, 1024);
    ChannelBuffer out(2, 1024);
    fill_ramp(in, 1024, 1.0);
    chain.process(in, out, 1024);
    HRP_CHECK_EQ(out.frames(), static_cast<std::size_t>(1024));

    bool identical = true;
    for (unsigned c = 0; c < 2; ++c) {
        for (std::size_t i = 0; i < 1024; ++i) {
            if (out.channel(c)[i] != in.channel(c)[i]) {
                identical = false;
            }
        }
    }
    HRP_CHECK_EQ(identical, true);
}
