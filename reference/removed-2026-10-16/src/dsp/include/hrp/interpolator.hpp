#pragma once

// ============================================================================
// 整数倍多相插值器 —— SDM 路径的 ×16 上采样
// ============================================================================
// 为什么需要它（都有实测依据）：
//   让链直接做 44100 -> 2822400（比率 1/64）时：
//     · **速率基准出现歧义**：链输出 2822400 而设备是 176400，实测源消费量是理论的 2.32 倍
//       （5 秒音频应读 14,112,000 个 DSD 帧，实测 32,776,128），听感就是"倍速"；
//     · **性能差**：块大小稍大就慢 34 倍（链会按块大小过请求输入）。
//   改成两级：链只做 44100 -> 176400（比率 1/4，输出率＝设备率，无歧义），
//   剩下的 ×16 由这里做 —— 比率温和、每输出只需 taps 次 MAC、且可独立测试。
//
// 抽头数是"镜像间距"决定的，不是"抽取级过渡带"决定的：
//   176.4k -> 2.8224M 零填充后，镜像出现在 176.4k ± f，所以只要
//   通带到 ~21 kHz、阻带从 176.4 − 21 = 155 kHz 起即可 —— 过渡带极宽，
//   于是每相位只需约 11 抽头（这里取 16，留余量）。
//   若按"抽取级"去设计，过渡带会被要求窄 15 倍以上，代价随之涨 15 倍以上。
//
// 为什么相位是 p = n % L、输入是 q − i：
//   对零填充信号 z[j]（j % L == 0 处等于 x[j/L]，其余为 0）做卷积
//     out[n] = Σ_m h[m]·z[n − m]
//   只有 m ≡ n (mod L) 的项非零 -> out[n] = Σ_i h[p + i·L] · x[q − i]，
//   其中 p = n % L、q = n / L。于是**只用当前与过去的输入**（无前视需求），
//   群延迟自然由对称原型的中心决定。
//
// 增益：零填充让能量降到 1/L，所以原型必须乘 L；但窗化 + 有限抽头仍会让 ∑h 落到 L
// 以下（实测 9.7619 vs 16，即 -4.29 dB），所以构造末尾**按总和对齐到 L**，
// 使通带增益精确为 1（详见构造函数里的说明）。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

#include <hrp/channel_buffer.hpp>

namespace hrp::dsp {

class IntegerInterpolator {
public:
    // ratio: 整数倍；taps_per_phase: 每相位抽头数（>=4）；
    // passband_hz: 通带上限；fs_out: 输出采样率
    IntegerInterpolator(unsigned ratio, unsigned taps_per_phase, double passband_hz,
                        double fs_out)
        : ratio_(ratio), taps_(taps_per_phase) {
        if (ratio_ == 0 || taps_ < 4 || fs_out <= 0.0 || passband_hz <= 0.0) {
            return;
        }
        const std::size_t total = static_cast<std::size_t>(ratio_) * taps_;
        coef_.assign(total, 0.0);
        const double fc = passband_hz / fs_out;  // 归一化到输出率（0..0.5）
        if (fc <= 0.0 || fc >= 0.5) {
            return;
        }
        const double center = (static_cast<double>(total) - 1.0) / 2.0;
        // 4 项 Blackman-Harris 窗（旁瓣约 -92 dB）—— 对 DSD 调制噪声来说绰绰有余
        const double a0 = 0.35875;
        const double a1 = 0.48829;
        const double a2 = 0.14128;
        const double a3 = 0.01168;
        const double denom = static_cast<double>(total) - 1.0;
        for (std::size_t m = 0; m < total; ++m) {
            const double d = static_cast<double>(m) - center;
            const double s = (d == 0.0) ? 1.0
                                        : std::sin(2.0 * 3.14159265358979323846 * fc * d) /
                                              (2.0 * 3.14159265358979323846 * fc * d);
            const double t = (denom > 0.0) ? (static_cast<double>(m) / denom) : 0.0;
            const double w = a0 - a1 * std::cos(2.0 * 3.14159265358979323846 * t) +
                             a2 * std::cos(4.0 * 3.14159265358979323846 * t) -
                             a3 * std::cos(6.0 * 3.14159265358979323846 * t);
            // 乘 L 补偿零填充带来的 1/L
            coef_[m] = 2.0 * fc * static_cast<double>(ratio_) * s * w;
        }
        // 按相位重排：g[p][i] = h[p + i·L]
        std::vector<double> g(total, 0.0);
        for (unsigned p = 0; p < ratio_; ++p) {
            for (unsigned i = 0; i < taps_; ++i) {
                const std::size_t m = static_cast<std::size_t>(p) +
                                      static_cast<std::size_t>(i) * ratio_;
                if (m < total) {
                    g[static_cast<std::size_t>(p) * taps_ + i] = coef_[m];
                }
            }
        }
        coef_.swap(g);
        // ★ 归一化：让"每个相位的系数和"精确为 1 ★
        //
        // 为什么必要（实测，不是推测）：上面的 2*fc*L 原型**只对无限长、无窗**的理想
        // 情况才等于 1/(2fc)*2fc*L = L。窗化 + 有限抽头会把 ∑h 拉到 L 以下 ——
        // 本类实际参数（ratio=16、taps=16、通带 21 kHz、输出 5.6448M）实测
        // **∑h = 9.7619，而单位增益要求 ∑h = L = 16**，于是通带整体低 4.29 dB
        //（0.610117 倍）。这个偏差是**平的**：直流与 1 kHz 正弦实测同为 0.610，
        // 所以它是纯粹的整电平错误，不是频率整形。
        //
        // 用**一个共同系数**缩放，不逐相位归一 —— 逐相位归一会破坏相位之间的相对
        // 关系，在输入率的整数倍处造出镜像。这里各相位和本来就相等（实测 16 个相位
        // 全为 0.610117），共同缩放后每个相位都精确为 1。
        //
        // 与 filter_design::design_lowpass 的"直流增益归一化为 1"同一做法
        //（那里也是按总和对齐，理由同为"级联时不改变电平"）。
        double sum = 0.0;
        for (const double v : coef_) {
            sum += v;
        }
        if (sum > 0.0) {
            const double scale = static_cast<double>(ratio_) / sum;
            for (double& v : coef_) {
                v *= scale;
            }
        }
        hist_.assign(taps_, 0.0);
        prepared_ = true;
    }

    [[nodiscard]] bool valid() const noexcept { return prepared_; }
    [[nodiscard]] unsigned ratio() const noexcept { return ratio_; }
    [[nodiscard]] unsigned taps_per_phase() const noexcept { return taps_; }
    [[nodiscard]] std::string error() const {
        return prepared_ ? std::string()
                         : std::string("插值器参数非法（ratio/taps/passband 需为正且 passband < 输出 Nyquist）");
    }

    void reset() {
        std::fill(hist_.begin(), hist_.end(), 0.0);
    }

    // 输出帧数 = in_frames × ratio（受 max_out_frames 限制）。
    // in 与 out 的通道数必须相同；返回实际写出的帧数。
    std::size_t process(const hrp::dsp::ChannelBuffer& in, std::size_t in_frames,
                        hrp::dsp::ChannelBuffer& out, std::size_t max_out_frames) {
        if (!prepared_ || in.channels() != out.channels() || in.channels() == 0) {
            return 0;
        }
        const unsigned chs = in.channels();
        // 历史缓冲按**通道数**分配：hist_[c * taps_ + i]。
        // 构造时还不知道通道数，所以在这里按需扩容。
        // （曾经只分配了 taps_ 个元素，声道 2 起就越界写 -> 堆损坏 0xC0000374。）
        if (hist_.size() < static_cast<std::size_t>(chs) * taps_) {
            hist_.assign(static_cast<std::size_t>(chs) * taps_, 0.0);
        }
        std::size_t written = 0;
        for (std::size_t j = 0; j < in_frames; ++j) {
            if (written + ratio_ > max_out_frames) {
                break;
            }
            for (unsigned c = 0; c < chs; ++c) {
                // 推入一个输入样本（hist_ 是每通道一份，按通道展开存储）
                double* h = &hist_[static_cast<std::size_t>(c) * taps_];
                for (unsigned i = 0; i + 1 < taps_; ++i) {
                    h[i] = h[i + 1];
                }
                h[taps_ - 1] = in.channel(c)[j];
                double* dst = out.channel(c) + written;
                for (unsigned p = 0; p < ratio_; ++p) {
                    const double* g = &coef_[static_cast<std::size_t>(p) * taps_];
                    double acc = 0.0;
                    for (unsigned i = 0; i < taps_; ++i) {
                        // x[q − i] = hist_[taps_ − 1 − i]
                        acc += g[i] * h[taps_ - 1 - i];
                    }
                    dst[p] = acc;
                }
            }
            written += ratio_;
        }
        out.set_frames(written);
        return written;
    }

private:
    unsigned ratio_ = 0;
    unsigned taps_ = 0;
    bool prepared_ = false;
    std::vector<double> coef_;  // [p * taps_ + i]
    std::vector<double> hist_;  // [c * taps_ + i]，每通道一份历史
};

}  // namespace hrp::dsp
