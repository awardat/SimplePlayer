// 电平表（库层，只读测量）的判据。
//
// 为什么值得单独咬：界面上"两根柱子"最容易被写成"看起来在动就行"。
// 这里把口径钉死：满幅 = 1.0、>1 = 削波不裁、按声道独立、reset 归零、dB 换算是 20·log10。
#include <hrp/level_meter.hpp>

#include <cmath>
#include <vector>

#include "test_framework.hpp"

namespace dsp = hrp::dsp;

namespace {

// 造一个 N 声道、frames 帧的缓冲；每声道给不同的样值
hrp::dsp::ChannelBuffer make(unsigned channels, std::size_t frames) {
    hrp::dsp::ChannelBuffer b;
    b.configure(channels, frames);
    for (unsigned ch = 0; ch < channels; ++ch) {
        double* p = b.channel(ch);
        for (std::size_t i = 0; i < frames; ++i) { p[i] = 0.0; }
    }
    return b;
}

}  // namespace

// ① 满幅 = 1.0；负半周也按绝对值算
HRP_TEST(level_meter_full_scale_and_abs) {
    dsp::LevelMeter m;
    auto b = make(2, 4);
    b.channel(0)[0] = 0.5;
    b.channel(0)[1] = -1.0;      // ★ 负半周必须算成 1.0 ★
    b.channel(1)[2] = 0.25;
    m.measure(b, 4);
    HRP_CHECK(std::fabs(m.peak(0) - 1.0F) < 1e-6F);
    HRP_CHECK(std::fabs(m.peak(1) - 0.25F) < 1e-6F);
}

// ② 超过满幅要**如实报**（削波可见），不许裁到 1.0
HRP_TEST(level_meter_reports_clipping) {
    dsp::LevelMeter m;
    auto b = make(1, 2);
    b.channel(0)[0] = 1.5;
    m.measure(b, 2);
    HRP_CHECK(m.peak(0) > 1.49F);
}

// ③ 只测**给定帧数**内的数据（块尾的旧数据不算数）
HRP_TEST(level_meter_measures_only_given_frames) {
    dsp::LevelMeter m;
    auto b = make(1, 8);
    b.channel(0)[0] = 0.125;
    b.channel(0)[5] = 0.9;       // 在 frames=4 之外
    m.measure(b, 4);
    HRP_CHECK(std::fabs(m.peak(0) - 0.125F) < 1e-6F);
}

// ④ reset 必须归零（停止/切曲时界面要立刻灭）
HRP_TEST(level_meter_reset) {
    dsp::LevelMeter m;
    auto b = make(2, 2);
    b.channel(0)[0] = 0.8;
    b.channel(1)[0] = 0.7;
    m.measure(b, 2);
    HRP_CHECK(m.peak(0) > 0.7F);
    m.reset();
    HRP_CHECK(m.peak(0) == 0.0F);
    HRP_CHECK(m.peak(1) == 0.0F);
    HRP_CHECK(m.peak_db(0) <= -199.0F);
}

// ⑤ dB 换算：1.0 → 0 dB、0.5 → -6.02 dB、0.001 → -60 dB
HRP_TEST(level_meter_db_conversion) {
    dsp::LevelMeter m;
    auto b = make(1, 3);
    b.channel(0)[0] = 1.0;
    m.measure(b, 3);
    HRP_CHECK(std::fabs(m.peak_db(0)) < 1e-4F);
    b.channel(0)[0] = 0.5;
    m.measure(b, 3);
    HRP_CHECK(std::fabs(m.peak_db(0) - (-6.0206F)) < 0.01F);
    b.channel(0)[0] = 0.001;
    m.measure(b, 3);
    HRP_CHECK(std::fabs(m.peak_db(0) - (-60.0F)) < 0.01F);
}

// ⑥ 声道数变少时，多出来的声道要清零（否则上一首的残留会一直亮着）
HRP_TEST(level_meter_clears_unused_channels) {
    dsp::LevelMeter m;
    auto b2 = make(2, 2);
    b2.channel(0)[0] = 0.6;
    b2.channel(1)[0] = 0.6;
    m.measure(b2, 2);
    auto b1 = make(1, 2);
    b1.channel(0)[0] = 0.3;
    m.measure(b1, 2);
    HRP_CHECK(std::fabs(m.peak(0) - 0.3F) < 1e-6F);
    HRP_CHECK(m.peak(1) == 0.0F);
}
