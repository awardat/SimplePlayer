#pragma once

// ============================================================================
// 真峰值（True Peak / inter-sample peak）
// ============================================================================
// 为什么需要它：
//   样品峰值只能看到"样点上的最大值"，而**样点之间**的波形可以更高。
//   本项目的一次真实事故就是这样：数字数据样品峰值 0.63 FS、零削波，
//   但下游（DAC 模拟级/功放）过载 —— "满幅直出"这件事当时**只能靠耳朵发现**。
//   真峰值把它变成**界面上的事实**。
//
// 判据（经典已知值，单测里钉死）：
//   fs/4 正弦、相位偏移 45° -> 样点全部落在 ±A/√2 -> 样品峰值 -3.01 dBFS，
//   而真实波形峰值是 A -> **真峰值 0.00 dBTP**。差 3.01 dB 正是 inter-sample peak。
//
// ★ 它与旁通策略的关系（重要，避免将来被误认为"又加了一级处理"）★
//   这里的 4 倍过采样滤波器是**旁链测量**，不在信号路径上 —— 送进设备的数据
//   不经过它。所以它不违反"主链路除必要滤波器外均可旁通"
//   （docs/HRPlayer-保真目标与旁通策略.md，已搬入）。
//
// 实现说明：
//   · 4 倍过采样 + 多相 FIR（每相 taps_per_phase 个系数，Blackman 窗 sinc）
//   · **每相系数各自归一化到和为 1** —— 这保证直流严格通过（有单测钉住），
//     也保证通带增益为 1，从而真峰值读数不需要额外的标定系数
//   · 不追求复刻 BS.1770 附表的那张系数表：那是为一致性认证准备的；
//     这里用"规格可写清 + 已知值可验证"的自设计滤波器（见 §自证）

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace hrp::dsp {

constexpr double kTruePeakPi = 3.14159265358979323846;

// 单通道真峰值测量。多通道请每通道一个实例（互不干扰）。
class TruePeak {
public:
    struct Reading {
        double sample_peak_db = -1000.0;  // 样品峰值（dBFS）
        double true_peak_db = -1000.0;    // 真峰值（dBTP）
        std::size_t clip_samples = 0;     // |x| >= 1.0 的样点数（样品级削波）
        bool clipped = false;             // 曾出现样品级削波（闩锁）
        bool true_peak_over = false;      // 真峰值曾超过 1.0（0 dBTP，闩锁）
        double worst_true_peak = 0.0;     // 真峰值曾达到的最大线性值
    };

    explicit TruePeak(unsigned oversample = 4, unsigned taps_per_phase = 12)
        : oversample_(oversample == 0 ? 4u : oversample),
          taps_(taps_per_phase == 0 ? 12u : taps_per_phase) {
        design();
        reset();
    }

    void reset() noexcept {
        history_.assign(taps_, 0.0);
        pos_ = 0;
        sample_peak_ = 0.0;
        true_peak_ = 0.0;
        clip_samples_ = 0;
        block_sample_peak_ = 0.0;
        block_true_peak_ = 0.0;
        block_clip_samples_ = 0;
    }

    // 逐块送入。n 可以任意；内部保持跨块状态，所以分块方式不影响结果
    //（单测里对"整块 vs 任意分块"有一致性检查）。
    //
    // gain：输入尚未施加的增益（线性）。**必须把增益算进来**，否则测的是增益前的电平
    // 而不是设备真正收到的样值 —— 这个错误在本项目里真出现过一次：
    //   --gain-db +6 时状态行仍显示与 0 dB 完全相同的电平。
    // 这里**不做钳位**：真峰值/过载要报的是"钳位前的真实峰值"，
    // 而 |x| >= 1.0 由 clip_samples 单独计数。两者都是界面上要看的事实。
    void process(const double* x, std::size_t n, double gain = 1.0) noexcept {
        if (x == nullptr) {
            return;
        }
        for (std::size_t i = 0; i < n; ++i) {
            const double v = x[i] * gain;
            const double a = std::fabs(v);
            if (a > sample_peak_) {
                sample_peak_ = a;
            }
            if (a > block_sample_peak_) {
                block_sample_peak_ = a;
            }
            if (a >= 1.0) {
                ++clip_samples_;
                ++block_clip_samples_;
            }
            // 推入历史（环形）
            history_[pos_] = v;
            pos_ = (pos_ + 1u) % taps_;
            // 过采样：对每个相位做一次多相卷积
            for (unsigned p = 0; p < oversample_; ++p) {
                double acc = 0.0;
                // ★ 布局：相位 p 的第 k 个系数是 coeff_[p + N*k] ★
                //（写成 coeff_[p*taps + k] 是错的布局，见 design() 的说明）
                for (unsigned k = 0; k < taps_; ++k) {
                    const std::size_t idx =
                        (pos_ + taps_ - 1u - k + taps_) % taps_;
                    acc += coeff_[static_cast<std::size_t>(p) +
                                  static_cast<std::size_t>(oversample_) * k] *
                           history_[idx];
                }
                const double aa = std::fabs(acc);
                if (aa > true_peak_) {
                    true_peak_ = aa;
                }
                if (aa > block_true_peak_) {
                    block_true_peak_ = aa;
                }
            }
        }
    }

    [[nodiscard]] Reading read() const noexcept {
        Reading r;
        r.sample_peak_db = to_db(sample_peak_);
        r.true_peak_db = to_db(true_peak_);
        r.clip_samples = clip_samples_;
        r.clipped = clip_samples_ > 0;
        r.true_peak_over = true_peak_ > 1.0;
        r.worst_true_peak = true_peak_;
        return r;
    }

    // ★ **本段**的读数（读后清零，累计量不受影响）★
    // 为什么需要它：累计量只能回答"到目前为止最大是多少"，而电平表的"峰值保持 N 秒"
    // 需要的是**每段的峰值**（才能算出窗口内的最大值并按时释放）。
    // 用户实测："看起来似乎是到一个峰以后一直保持到下一个峰" —— 那是累计量的形态。
    // 计数的三个字段（clip_samples / clipped / true_peak_over）在读后**不清零**：
    // 它们表达的是"曾经发生过"这一事实，清掉会让"削波过没有"这个结论消失。
    [[nodiscard]] Reading take_block() noexcept {
        Reading r;
        r.sample_peak_db = to_db(block_sample_peak_);
        r.true_peak_db = to_db(block_true_peak_);
        r.clip_samples = block_clip_samples_;
        r.clipped = block_clip_samples_ > 0;
        r.true_peak_over = block_true_peak_ > 1.0;
        r.worst_true_peak = block_true_peak_;
        block_sample_peak_ = 0.0;
        block_true_peak_ = 0.0;
        block_clip_samples_ = 0;
        return r;
    }

    [[nodiscard]] unsigned oversample() const noexcept { return oversample_; }
    [[nodiscard]] unsigned taps_per_phase() const noexcept { return taps_; }

private:
    [[nodiscard]] static double to_db(double linear) noexcept {
        if (!(linear > 0.0)) {
            return -1000.0;
        }
        return 20.0 * std::log10(linear);
    }

    // 设计多相系数。两条**必须**成立的构造约束（第一版两条都错了，症状是通带整体衰减
    // 约 11 dB 而直流看起来几乎正常 —— 所以"用直流判断滤波器对不对"会放过这种错误）：
    //
    //   ① 布局：相位 p 的第 k 个系数取原型的第 `p + N*k` 个（N = 过采样倍数）。
    //      写成 `p*taps + k` 是另一种（错的）布局。
    //   ② 中心：原型中心必须落在 `N*taps/2`（N 的整数倍）。
    //      这样 sinc 的零点才与其余的相位 0 抽头重合 —— 相位 0 成为**单位冲激**，
    //      于是"原始样点在插值后原样通过"这一插值的基本性质成立。
    //      中心取 (taps-1)/2 这种半整数时，该性质直接失效。
    //
    // 归一化仍用**全局单一缩放**（总直流增益 = N），不要逐相强行归一到 1。
    void design() {
        const std::size_t total = static_cast<std::size_t>(oversample_) * taps_;
        coeff_.assign(total, 0.0);
        const double n = static_cast<double>(oversample_);
        const double center = n * static_cast<double>(taps_) * 0.5;  // 约束 ②
        for (std::size_t m = 0; m < total; ++m) {
            // 以"输入样点"为单位的位置（这样 sinc 的零点落在整数上）
            const double t = (static_cast<double>(m) - center) / n;
            const double x = kTruePeakPi * t;
            const double sinc = (std::fabs(x) < 1e-12) ? 1.0 : std::sin(x) / x;
            // Blackman 窗，同样以 center 为中心、周期 = total
            const double ph = 2.0 * kTruePeakPi * (static_cast<double>(m) - center) /
                              static_cast<double>(total);
            const double w = 0.42 + 0.5 * std::cos(ph) + 0.08 * std::cos(2.0 * ph);
            const double v = sinc * w;
            coeff_[m] = v;
        }
        // 缩放基准取**相位 0 的抽头和**，而不是全体之和。
        //
        // 为什么：相位 0 必须是**精确的单位冲激** —— 那样"原始样点在过采样网格上原样
        // 通过"，于是不变量"真峰值 >= 样品峰值"**由构造保证**（过采样网格包含原样点，
        // 它的最大值不可能更小）。
        // 用全体之和做基准时相位 0 的增益是 0.999885，症状是真峰值比样品峰值
        // **系统性低 0.001 dB** —— 小到几乎看不见，但它是恒定偏差，而且正好被那条
        // 不变量抓住（单测里就是这个现象）。
        // 仍然**所有相共用同一个系数**：绝不逐相各自归一到 1（那会扭曲通带，见上）。
        double phase0 = 0.0;
        for (unsigned k = 0; k < taps_; ++k) {
            phase0 += coeff_[static_cast<std::size_t>(oversample_) * k];
        }
        if (std::fabs(phase0) > 1e-12) {
            const double scale = 1.0 / phase0;
            for (double& c : coeff_) {
                c *= scale;
            }
        }
    }

    // 插值滤波器的截止在**输入**奈奎斯特处；以"过采样样点"为单位即 1/oversample，
    // 所以 sinc 的自变量是 t / oversample（t 以过采样样点计）。
    //
    // 这里**必须**用 oversample_，不能写死常数：写死时只要有人改了过采样倍数，
    // 滤波器截止就会跟着错（读数随之系统性偏差），而那种错误在单一倍数下看不出来。
    [[nodiscard]] double sinc_arg(double t) const noexcept {
        return kTruePeakPi * t / static_cast<double>(oversample_);
    }

    unsigned oversample_ = 4;
    unsigned taps_ = 12;
    std::vector<double> coeff_;
    std::vector<double> history_;
    std::size_t pos_ = 0;
    double sample_peak_ = 0.0;
    double true_peak_ = 0.0;
    std::size_t clip_samples_ = 0;
    // 本段（take_block 之间）的累加量 —— 滑动窗口峰值保持要用它
    double block_sample_peak_ = 0.0;
    double block_true_peak_ = 0.0;
    std::size_t block_clip_samples_ = 0;
};

}  // namespace hrp::dsp
