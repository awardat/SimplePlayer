// 真峰值（True Peak）单测
//
// 这个测量的价值全在"读数可信"上：本项目吃过"测量在说谎"的亏
//（自证打出 0/0 的假勾、恒报 0 dBc、23988 Hz 假峰），所以真峰值必须先用
// **经典已知值**钉死，再接进界面。
//
// 核心判据：fs/4 正弦、相位偏移 45°
//   样点落在 ±A/√2 -> 样品峰值 = -3.01 dBFS
//   真实波形峰值 = A -> **真峰值 = 0.00 dBTP**
//   两者相差 3.01 dB，正是 inter-sample peak 的定义。

#include "test_framework.hpp"

#include <cmath>
#include <cstddef>
#include <vector>

#include <hrp/true_peak.hpp>

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kFs = 48000.0;

// fs/4 正弦，带相位偏移（弧度）
[[nodiscard]] std::vector<double> quarter_rate_sine(double amp, double phase, std::size_t n) {
    std::vector<double> x(n);
    for (std::size_t i = 0; i < n; ++i) {
        x[i] = amp * std::sin(2.0 * kPi * (kFs / 4.0) * static_cast<double>(i) / kFs + phase);
    }
    return x;
}

}  // namespace

HRP_TEST(true_peak_quarter_rate_sine_45deg) {
    // ★ 经典判据 ★ 相位 45°：样点全部落在 ±A/√2
    const double amp = 1.0;
    const std::vector<double> x = quarter_rate_sine(amp, kPi / 4.0, 4096);
    hrp::dsp::TruePeak tp;
    tp.process(x.data(), x.size());
    const auto r = tp.read();
    const double expect_sample = 20.0 * std::log10(amp / std::sqrt(2.0));  // -3.0103
    std::printf("    [info] fs/4 @45°：样品峰值 %.4f dBFS（理论 %.4f）、真峰值 %.4f dBTP（理论 0）\n",
                r.sample_peak_db, expect_sample, r.true_peak_db);
    // 样品峰值必须精确等于理论值（这是纯粹的样点统计，不该有误差）
    HRP_CHECK_EQ(std::fabs(r.sample_peak_db - expect_sample) < 1e-9, true);
    // 真峰值必须把丢掉的那 3 dB 找回来：0 dBTP 附近
    HRP_CHECK_EQ(std::fabs(r.true_peak_db) < 0.2, true);
    HRP_CHECK_EQ(r.true_peak_db > r.sample_peak_db + 2.8, true);
}

HRP_TEST(true_peak_quarter_rate_sine_aligned) {
    // 相位 0：样点正好落在峰值上 -> 样品峰值与真峰值都应当是 0 dB
    const std::vector<double> x = quarter_rate_sine(1.0, kPi / 2.0, 4096);
    hrp::dsp::TruePeak tp;
    tp.process(x.data(), x.size());
    const auto r = tp.read();
    std::printf("    [info] fs/4 对齐：样品峰值 %.4f dBFS、真峰值 %.4f dBTP\n", r.sample_peak_db,
                r.true_peak_db);
    HRP_CHECK_EQ(std::fabs(r.sample_peak_db) < 1e-9, true);
    HRP_CHECK_EQ(std::fabs(r.true_peak_db) < 0.2, true);
}

HRP_TEST(true_peak_never_below_sample_peak) {
    // ★ 不变量：真峰值 >= 样品峰值 ★
    // 理由：真峰值是在**更高采样率**上观察同一个信号，它的最大值必然不小于
    // 只在原始样点上取的最大值。这条对**任意**信号都成立，所以它比"某个直流值等于多少"
    // 更适合做判据 —— 而且能抓住"过采样滤波器把信号整体衰减"这类致命错误。
    //
    // 为什么不用"直流必须等于稳态值"：线性相位 FIR 对**阶跃**必然过冲（Gibbs），
    // 而闩锁记录的就是包含过冲的最大值。第一版那样断言，测到的其实是阶跃响应，
    // 而且我还在预热后误调了 reset()（那恰好清掉了稳态所需的历史），于是
    // "稳态段"打出了与阶跃完全相同的值 —— 这个巧合本身就是诊断线索。
    struct Case {
        const char* name;
        double amp;
        double freq;
    };
    const Case cases[] = {
        {"dc", 0.5, 0.0}, {"100Hz", 0.7, 100.0}, {"1kHz", 0.9, 1000.0},
        {"5kHz", 0.8, 5000.0}, {"12kHz(fs/4)", 0.6, 12000.0}, {"20kHz", 0.3, 20000.0},
    };
    bool all_ok = true;
    for (const Case& c : cases) {
        std::vector<double> x(8192, 0.0);
        for (std::size_t i = 0; i < x.size(); ++i) {
            x[i] = (c.freq <= 0.0) ? c.amp
                                   : c.amp * std::sin(2.0 * kPi * c.freq *
                                                      static_cast<double>(i) / kFs);
        }
        hrp::dsp::TruePeak tp;
        tp.process(x.data(), x.size());
        const auto r = tp.read();
        const bool ok = r.true_peak_db >= r.sample_peak_db - 1e-9;
        if (!ok) {
            all_ok = false;
        }
        std::printf("    [info] %-12s 样品 %.3f dBFS -> 真峰 %.3f dBTP（差 %+.3f dB）%s\n",
                    c.name, r.sample_peak_db, r.true_peak_db,
                    r.true_peak_db - r.sample_peak_db, ok ? "" : "  ✗ 违反不变量");
    }
    HRP_CHECK_EQ(all_ok, true);
}

HRP_TEST(true_peak_clip_counting) {
    // 样品级削波计数：纯样点统计，必须精确。
    std::vector<double> x = {0.5, 1.0, -1.0, 1.5, -1.2, 0.0};
    hrp::dsp::TruePeak tp;
    tp.process(x.data(), x.size());
    const auto r = tp.read();
    std::printf("    [info] 削波计数 %zu（期望 4：1.0/-1.0/1.5/-1.2 都算 >= 1.0）\n", r.clip_samples);
    HRP_CHECK_EQ(r.clip_samples == 4u, true);
    HRP_CHECK_EQ(r.clipped, true);

    // 真峰值过载闩锁：要用**足够长**的满幅段。
    // 注意不能只给几个样点就断言 —— 滤波器有群延迟，短输入时过采样输出还没建立起来。
    // （第一版就是因为这个断言时机不对而假失败。）
    std::vector<double> over(2048, 1.05);
    hrp::dsp::TruePeak tp2;
    tp2.process(over.data(), over.size());
    std::printf("    [info] 满幅 1.05 持续 2048 点：真峰值 %.4f dBTP、过载闩锁 %d\n",
                tp2.read().true_peak_db, tp2.read().true_peak_over ? 1 : 0);
    HRP_CHECK_EQ(tp2.read().true_peak_over, true);

    // 未削波时不得误报
    std::vector<double> y(256, 0.25);
    hrp::dsp::TruePeak tp3;
    tp3.process(y.data(), y.size());
    HRP_CHECK_EQ(tp3.read().clipped, false);
    HRP_CHECK_EQ(tp3.read().true_peak_over, false);
}

HRP_TEST(true_peak_chunking_is_invariant) {
    // 分块方式不得影响读数（内部状态跨块保持）。整块 vs 各种碎块必须一致。
    const std::vector<double> x = quarter_rate_sine(0.9, kPi / 4.0, 2000);
    hrp::dsp::TruePeak whole;
    whole.process(x.data(), x.size());
    const double a = whole.read().true_peak_db;

    hrp::dsp::TruePeak chunked;
    std::size_t off = 0;
    const std::size_t steps[] = {1, 7, 13, 64, 255};
    std::size_t si = 0;
    while (off < x.size()) {
        const std::size_t n = std::min(steps[si % 5u], x.size() - off);
        chunked.process(x.data() + off, n);
        off += n;
        ++si;
    }
    const double b = chunked.read().true_peak_db;
    std::printf("    [info] 分块无关性：整块 %.6f dBTP vs 碎块 %.6f dBTP（差 %.2e dB）\n", a, b,
                std::fabs(a - b));
    HRP_CHECK_EQ(std::fabs(a - b) < 1e-12, true);
}

HRP_TEST(true_peak_reset_clears_state) {
    std::vector<double> x(512, 1.0);
    hrp::dsp::TruePeak tp;
    tp.process(x.data(), x.size());
    HRP_CHECK_EQ(tp.read().clipped, true);
    tp.reset();
    const auto r = tp.read();
    HRP_CHECK_EQ(r.clip_samples == 0u, true);
    HRP_CHECK_EQ(r.clipped, false);
    HRP_CHECK_EQ(r.true_peak_db < -900.0, true);
}

HRP_TEST(true_peak_take_block_is_per_block_and_leaves_cumulative_alone) {
    // `take_block()` 是给"峰值保持 N 秒"用的：它必须给**本段**的值并清零，
    // 同时**不能动累计量**（累计量回答"这一趟有没有过载"，清掉结论就没了）。
    // 用户实测的背景：状态行显示的电平一直是累计最大值 ——
    // "看起来似乎是到一个峰以后一直保持到下一个峰"。
    hrp::dsp::TruePeak tp;
    const std::vector<double> loud = quarter_rate_sine(0.9, 0.3, 256);   // 峰值高
    const std::vector<double> quiet = quarter_rate_sine(0.05, 0.0, 256); // 峰值低

    tp.process(loud.data(), loud.size());
    const auto b1 = tp.take_block();
    const auto c1 = tp.read();
    std::printf("    [info] 第 1 段：本段真峰 %.2f dBTP；累计真峰 %.2f dBTP\n", b1.true_peak_db,
                c1.true_peak_db);
    HRP_CHECK_EQ(std::fabs(b1.true_peak_db - c1.true_peak_db) < 1e-9, true);  // 第一段两者相同

    tp.process(quiet.data(), quiet.size());
    const auto b2 = tp.take_block();
    const auto c2 = tp.read();
    std::printf("    [info] 第 2 段（安静，但紧接响段）：本段真峰 %.2f dBTP；累计真峰 %.2f dBTP\n",
                b2.true_peak_db, c2.true_peak_db);
    // ★ 累计量必须**不受 take_block 影响** ★
    HRP_CHECK_EQ(std::fabs(c2.true_peak_db - c1.true_peak_db) < 1e-9, true);
    // ★ 段边界上的本段读数会**带着前一段的尾巴** ★：真峰是卷积（滤波器有历史），
    //   所以紧接响段之后的那一小段安静素材，本段真峰仍接近响段电平。
    //   这不是缺陷（那个样点之间确实有峰），但判据不能假设"安静段立刻掉下来"——
    //   第一版就是这么写的，被实测纠正（期望 < -20 dB，实测 -0.90 dBTP）。
    HRP_CHECK_EQ(b2.true_peak_db > b1.true_peak_db - 20.0, true);

    // 尾巴过去之后（再送一段 2048 样本的安静素材），本段读数才反映真实的安静电平
    std::vector<double> quiet2(2048);
    for (std::size_t i = 0; i < quiet2.size(); ++i) {
        quiet2[i] = 0.05 * std::sin(2.0 * kPi * (kFs / 4.0) * static_cast<double>(i) / kFs);
    }
    tp.process(quiet2.data(), quiet2.size());
    const auto b2b = tp.take_block();
    std::printf("    [info] 第 3 段（安静，尾巴已过）：本段真峰 %.2f dBTP —— "
                "这才是「能释放」的前提\n",
                b2b.true_peak_db);
    HRP_CHECK_EQ(b2b.true_peak_db < b1.true_peak_db - 20.0, true);
    HRP_CHECK_EQ(std::fabs(tp.read().true_peak_db - c1.true_peak_db) < 1e-9, true);

    // 削波：本段计数与累计计数的关系（本段清零、累计保留）
    const std::vector<double> over(64, 1.2);
    tp.process(over.data(), over.size());
    const auto b3 = tp.take_block();
    const auto c3 = tp.read();
    HRP_CHECK_EQ(b3.clip_samples == 64u, true);
    HRP_CHECK_EQ(c3.clip_samples == 64u, true);
    const auto b4 = tp.take_block();  // 再取一次：本段应为 0（已清零）
    HRP_CHECK_EQ(b4.clip_samples == 0u, true);
    HRP_CHECK_EQ(tp.read().clip_samples == 64u, true);  // 累计仍是 64
    std::printf("    [info] 削波：本段 64 -> 再取 0；累计仍 64（「曾经削波过」这一事实不会消失）\n");
}
