// SRC 流式适配（M3 接线）的判据
//
// 三条契约（头文件里写明，这里逐条钉住）：
//   ① **块长无关**：无论设备每次要多少帧，输出必须逐位相同；
//   ② **尾巴排空**：输入取尽后要用零块把滤波器尾巴排出来，否则最后一段输出被截掉；
//   ③ **自报**：设计指标与延迟可从 `metrics()` / `latency_frames()` 取到。

#include "test_framework.hpp"

#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

#include <hrp/src_stream.hpp>

using hrp::dsp::ChannelBuffer;
using hrp::dsp::ResamplerConfig;
using hrp::dsp::SrcStream;

namespace {

constexpr double kPi = 3.14159265358979323846;

// 一段 DC 信号（用 DC 是为了"尾巴有没有排出来"一眼可判：没排出来就是 0）
std::vector<double> dc_signal(std::size_t n, double value) {
    return std::vector<double>(n, value);
}

// 按固定块长把 src 送进 SrcStream，返回全部输出
std::vector<double> run_stream(const ResamplerConfig& cfg, const std::vector<double>& in,
                               std::size_t out_block) {
    SrcStream s;
    std::string err;
    if (!s.prepare(cfg, 1, 1024, &err)) {
        return {};
    }
    std::size_t pos = 0;
    const auto pull = [&in, &pos](ChannelBuffer& dst, std::size_t frames) -> std::size_t {
        const std::size_t n = std::min(frames, in.size() - pos);
        for (std::size_t i = 0; i < n; ++i) { dst.channel(0)[i] = in[pos + i]; }
        pos += n;
        return n;
    };
    std::vector<double> out;
    ChannelBuffer dst(1, out_block);
    for (;;) {
        // 取尽之后**显式声明结束**（pull 返回 0 只是"暂时没有"）
        if (pos >= in.size()) { s.mark_input_end(); }
        const std::size_t got = s.fill(pull, dst, out_block);
        if (got == 0) {
            if (s.finished()) { break; }
            continue;   // 还没结束但这次没产出（攒前瞻）
        }
        for (std::size_t i = 0; i < got; ++i) { out.push_back(dst.channel(0)[i]); }
    }
    return out;
}

ResamplerConfig make_cfg() {
    ResamplerConfig c;
    c.in_rate = 44100.0;
    c.out_rate = 352800.0;   // 8× 整数比 ⇒ 自动取 phases = 8
    return c;
}

}  // namespace

HRP_TEST(src_stream_is_block_size_independent) {
    // ★ 契约 ① ★ 输出块长 64 与 4096 必须逐位相同
    const std::vector<double> in = dc_signal(5000, 0.25);
    const std::vector<double> a = run_stream(make_cfg(), in, 64);
    const std::vector<double> b = run_stream(make_cfg(), in, 4096);
    HRP_CHECK_EQ(a.empty(), false);
    HRP_CHECK_EQ(a.size(), b.size());
    bool identical = true;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i] != b[i]) { identical = false; break; }
    }
    HRP_CHECK_EQ(identical, true);
}

HRP_TEST(src_stream_drains_the_filter_tail) {
    // ★ 契约 ② ★ DC 输入 5000 帧、8× ⇒ 至少要有 8×5000 = 40000 个输出；
    // 而且**真实信号段**的末尾（第 39000..40000 个输出）必须还是 0.25 ——
    // 若没排空尾巴，这段会缺（输出长度不足）或被截断。
    const std::size_t n_in = 5000;
    const std::vector<double> in = dc_signal(n_in, 0.25);
    const std::vector<double> out = run_stream(make_cfg(), in, 512);
    HRP_CHECK_EQ(out.size() >= n_in * 8, true);
    // 尾巴排空会多产出一些（零块的贡献），但必须有界
    HRP_CHECK_EQ(out.size() <= n_in * 8 + 8 * 200, true);
    // 真实信号段的**中段**必须稳定在 0.25。
    // ⚠ 末尾**不能**要求恒为 0.25：DC 信号在输入结束处，滤波器尾巴会按支撑长度**自然滚降**
    //   （taps=160 ⇒ 末尾约 160×8 = 1280 个输出样本在滚降）—— 那是物理正确的，
    //   不是缺陷。所以这里只检查"离末尾足够远"的一段。
    double worst = 0.0;
    for (std::size_t i = n_in * 8 - 3000; i < n_in * 8 - 2000; ++i) {
        worst = std::max(worst, std::abs(out[i] - 0.25));
    }
    HRP_CHECK_EQ(worst < 1e-9, true);
    // ★ 这才是"排空"的判据 ★：没有排空时，输出只能到 `8·(N − taps)`（少 1280 个），
    // 因为线性相位 FIR 需要前瞻 taps 个输入样本。上面 `out.size() >= n_in*8` 就是那条断言。
}

HRP_TEST(src_stream_reports_metrics_and_zero_latency) {
    // ★ 契约 ③ ★ 自报：8× 整数比 ⇒ phases = 8、精确多相、比值 1/8、整数延迟 0
    SrcStream s;
    std::string err;
    HRP_CHECK_EQ(s.prepare(make_cfg(), 1, 1024, &err), true);
    HRP_CHECK_EQ(s.metrics().phases, static_cast<std::size_t>(8));
    HRP_CHECK_EQ(s.metrics().exact_phases, true);
    HRP_CHECK_EQ(s.metrics().ratio_l, static_cast<std::size_t>(8));
    HRP_CHECK_EQ(s.metrics().ratio_m, static_cast<std::size_t>(1));
    HRP_CHECK_EQ(s.latency_frames(), static_cast<std::size_t>(0));
    HRP_CHECK_EQ(std::abs(s.ratio() - 0.125) < 1e-12, true);
    HRP_CHECK_EQ(s.metrics().pass_edge_hz >= 20000.0, true);
    // 非法参数必须明确失败（不是崩、也不是默认值）
    SrcStream bad;
    HRP_CHECK_EQ(bad.prepare(make_cfg(), 0, 1024, &err), false);
    HRP_CHECK_EQ(bad.prepare(make_cfg(), 1, 0, &err), false);
}

HRP_TEST(src_stream_ratio_one_is_true_bypass) {
    // ★ "关闭 = 真旁通"的第二件判据（单元级"该级未被进入"）★
    // 位精确**分不出**"没做"与"×1.0"，而 `Resampler` 在 ratio == 1 时仍是个低通滤波器
    // （会把信号带限到 0.49·fs）⇒ 必须显式旁通，且可查询。
    ResamplerConfig cfg;
    cfg.in_rate = 48000.0;
    cfg.out_rate = 48000.0;   // 源率 == 目标率
    SrcStream s;
    std::string err;
    HRP_CHECK_EQ(s.prepare(cfg, 1, 1024, &err), true);
    HRP_CHECK_EQ(s.is_bypass(), true);            // ① 该级**未被进入**（可查询）
    HRP_CHECK_EQ(s.latency_frames(), static_cast<std::size_t>(0));

    // ② 逐位精确：输出与输入**逐字节相同**，长度也完全相同（没有前瞻、没有尾巴）
    std::vector<double> in(3000);
    for (std::size_t i = 0; i < in.size(); ++i) {
        in[i] = 0.5 * std::sin(2.0 * kPi * 1000.0 * static_cast<double>(i) / 48000.0);
    }
    std::size_t pos = 0;
    const auto pull = [&in, &pos](ChannelBuffer& dst, std::size_t frames) -> std::size_t {
        const std::size_t n = std::min(frames, in.size() - pos);
        for (std::size_t i = 0; i < n; ++i) { dst.channel(0)[i] = in[pos + i]; }
        pos += n;
        return n;
    };
    std::vector<double> out;
    ChannelBuffer dst(1, 512);
    for (;;) {
        if (pos >= in.size()) { s.mark_input_end(); }
        const std::size_t got = s.fill(pull, dst, 512);
        if (got == 0) { break; }
        for (std::size_t i = 0; i < got; ++i) { out.push_back(dst.channel(0)[i]); }
    }
    HRP_CHECK_EQ(out.size(), in.size());          // 长度完全相同（无延迟、无排空尾巴）
    bool identical = true;
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (out[i] != in[i]) { identical = false; break; }
    }
    HRP_CHECK_EQ(identical, true);                // 逐位相同

    // ③ 反向：变率配置**不许**被标成旁通（否则这个标志就是恒真的假判据）
    SrcStream r;
    HRP_CHECK_EQ(r.prepare(make_cfg(), 1, 1024, &err), true);   // 44100 → 352800
    HRP_CHECK_EQ(r.is_bypass(), false);
}
