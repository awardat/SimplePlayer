// 电平表（只读测量）——**被动**：只看样值，不改一个字节。
//
// 为什么放在库里而不是界面里：
//   · 三条播放路径（WASAPI 引擎 / ASIO PCM / native DSD）都要用同一套口径，
//     放在界面里就会出现"三份实现、三种口径"；
//   · 它必须能被判据咬住（喂已知样值，断言 peak）。
//
// 口径（和字节级判据一致的那一条）：
//   · peak 取**样值的绝对值最大值**，线性 1.0 = 满幅；>1 就是削波（不裁掉，如实报）；
//   · 测量发生在**增益之后**（界面看到的电平就是你听到的电平）；
//   · 只读：0 dB 旁通时照样测量 —— 测量不是处理，不进入增益级、不改样值。
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>

#include <hrp/channel_buffer.hpp>

namespace hrp::dsp {

class LevelMeter {
  public:
    static constexpr unsigned kMaxChannels = 8;

    LevelMeter() {
        for (auto& v : peak_) { v.store(0.0F, std::memory_order_relaxed); }
    }

    // 测一个块：把每声道的峰值发布出去（原子写，界面线程随便读）
    void measure(const ChannelBuffer& buf, std::size_t frames) noexcept {
        const unsigned n = std::min(buf.channels(), kMaxChannels);
        for (unsigned ch = 0; ch < n; ++ch) {
            const double* p = buf.channel(ch);
            double m = 0.0;
            for (std::size_t i = 0; i < frames; ++i) {
                const double a = (p[i] < 0.0) ? -p[i] : p[i];
                if (a > m) { m = a; }
            }
            peak_[ch].store(static_cast<float>(m), std::memory_order_relaxed);
        }
        for (unsigned ch = n; ch < kMaxChannels; ++ch) { peak_[ch].store(0.0F, std::memory_order_relaxed); }
    }

    // 没数据时归零（停止/暂停/切曲的瞬间）—— 否则界面会一直亮着上一块的峰值
    void reset() noexcept {
        for (auto& v : peak_) { v.store(0.0F, std::memory_order_relaxed); }
    }

    [[nodiscard]] float peak(unsigned ch) const noexcept {
        return (ch < kMaxChannels) ? peak_[ch].load(std::memory_order_relaxed) : 0.0F;
    }

    // 线性 → dBFS。极小值返回 -200，调用方不必自己防 log(0)
    [[nodiscard]] float peak_db(unsigned ch) const noexcept {
        const float p = peak(ch);
        if (p <= 1.0e-10F) { return -200.0F; }
        return 20.0F * static_cast<float>(std::log10(static_cast<double>(p)));
    }

  private:
    std::atomic<float> peak_[kMaxChannels];
};

}  // namespace hrp::dsp
