#pragma once

// ============================================================================
// ResamplerStage —— 把 Resampler 适配成链上的一个变率阶段
// ============================================================================
// 三个必须注意的点：
//
// 1. **通道数在构造时确定**。`DspChain::prepare` 会先查询 `info()` 做通道衔接校验，
//    然后才调用 `prepare()` —— 所以通道数不能等到 prepare 才知道。
//
// 2. **配置里的 in_rate 必须与链在该位置传入的采样率一致**。
//    不一致意味着链的配置错了（例如链以 48 kHz 起链，却挂了一个 44.1 kHz 输入的重采样器），
//    此时输出音高就是错的。基类 `prepare` 没有 error 通道，因此这里用
//    `validate()` 把它变成链 prepare 的失败 —— 宁可拒绝启动，也不要播出错音高。
//
// 3. **in_rate == out_rate 时是位精确旁通**（D3）。
//    若仍然建 Resampler 并跑多相插值：① `passband_scale = 0.98` 的低通会改变样值
//    （0.49·fs 以上开始衰减）；② 读前瞻会让首批少产出、帧数不再守恒。
//    两者都属于"默默处理了"，违反不变量 1（默认路径零处理）。
//
// 群延迟按 0 记账：重采样器用"读前瞻"补偿了线性相位滤波器的群延迟，输出与输入
// 时间对齐（详见 resampler.hpp）。`lookahead_frames()` 是启动时需要先攒够的输入量。

#include <cstddef>
#include <string>

#include <hrp/dsp_graph.hpp>
#include <hrp/resampler.hpp>

namespace hrp {
class ThreadPool;
}

namespace hrp::dsp {

class ResamplerStage : public DspStage {
public:
    ResamplerStage(ResamplerConfig config, unsigned channels);

    void set_thread_pool(ThreadPool* pool) noexcept { pool_ = pool; }

    [[nodiscard]] StageInfo info() const override;
    void prepare(double sample_rate, unsigned max_channels, std::size_t max_frames) override;
    void process(const ChannelBuffer& in, ChannelBuffer& out, std::size_t frames) override;
    std::size_t process_varying(const ChannelBuffer& in, std::size_t in_frames, ChannelBuffer& out,
                                std::size_t out_capacity) override;
    [[nodiscard]] bool validate(std::string& error) const override;
    void reset() override;
    [[nodiscard]] bool supports_in_place() const override { return false; }

    [[nodiscard]] const ResamplerConfig& config() const noexcept { return config_; }
    [[nodiscard]] const Resampler& resampler() const noexcept { return rs_; }
    // 输入率 == 输出率时为 true：此时本阶段**不改变任何样值**（帧数与内容都不变）
    [[nodiscard]] bool is_bypass() const noexcept { return bypass_; }
    // 启动前需要攒够的输入帧数；旁通时不需要攒
    [[nodiscard]] std::size_t lookahead_frames() const noexcept {
        return bypass_ ? 0 : rs_.lookahead_frames();
    }

private:
    ResamplerConfig config_{};
    unsigned channels_ = 0;
    Resampler rs_;
    ThreadPool* pool_ = nullptr;
    bool prepared_ = false;
    bool bypass_ = false;
    double prepared_input_rate_ = 0.0;
};

}  // namespace hrp::dsp
