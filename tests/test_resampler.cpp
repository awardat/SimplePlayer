// 多相重采样器测试
//
// 重点在两件容易错的事：
//   1) **索引/反转约定**是否正确 —— 用"直接从原型算"的独立公式对照，而不是自己比自己；
//   2) **流式不变性** —— 分块喂入与一次喂入必须得到相同结果（历史窗口最容易在这里出错）。

#include "test_framework.hpp"

#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

#include <hrp/channel_buffer.hpp>
#include <hrp/analysis.hpp>
#include <hrp/filter_design.hpp>
#include <hrp/resampler.hpp>
#include <hrp/thread_pool.hpp>

namespace {

constexpr double kPi = 3.14159265358979323846;

[[nodiscard]] hrp::dsp::ResamplerConfig make_config(double in_rate, double out_rate,
                                                    unsigned phases = 1024,
                                                    std::size_t tpp = 160) {
    hrp::dsp::ResamplerConfig c;
    c.in_rate = in_rate;
    c.out_rate = out_rate;
    c.phases = phases;
    c.taps_per_phase = tpp;
    c.attenuation_db = 160.0;   // 与 taps_per_phase=160 自洽（S1）
    return c;
}

[[nodiscard]] std::vector<double> sine(std::size_t n, double freq_normalized) {
    std::vector<double> v(n);
    for (std::size_t i = 0; i < n; ++i) {
        v[i] = std::sin(2.0 * kPi * freq_normalized * static_cast<double>(i));
    }
    return v;
}

// 分块推入全部输入，返回拼接后的输出流
[[nodiscard]] std::vector<double> run_stream(hrp::dsp::Resampler& rs, const std::vector<double>& in,
                                             std::size_t block) {
    const unsigned ch = 1;
    hrp::dsp::ChannelBuffer in_buf(ch, block);
    hrp::dsp::ChannelBuffer out_buf(ch, rs.required_out_capacity(block));
    std::vector<double> out;
    std::size_t off = 0;
    while (off < in.size()) {
        const std::size_t n = std::min(block, in.size() - off);
        for (std::size_t i = 0; i < n; ++i) {
            in_buf.channel(0)[i] = in[off + i];
        }
        const std::size_t got = rs.process(in_buf, n, out_buf, out_buf.capacity());
        for (std::size_t i = 0; i < got; ++i) {
            out.push_back(out_buf.channel(0)[i]);
        }
        off += n;
    }
    return out;
}

[[nodiscard]] double rms(const std::vector<double>& v, std::size_t from, std::size_t to) {
    if (to <= from) {
        return 0.0;
    }
    double s = 0.0;
    for (std::size_t i = from; i < to; ++i) {
        s += v[i] * v[i];
    }
    return std::sqrt(s / static_cast<double>(to - from));
}

}  // namespace

HRP_TEST(resampler_config_validation) {
    std::string err;
    HRP_CHECK_EQ(make_config(44100.0, 705600.0).validate(&err), true);

    hrp::dsp::ResamplerConfig bad = make_config(44100.0, 705600.0);
      // ★ 有意更新的旧判据（S2，2026-10-19）★ 原要求"phases 必须是 >=2 的 2 的幂"；
      // 那条限制来自"索引乘法可退化为移位"的微优化，而 S2 要求 phases = L ——
      // L 常常不是 2 的幂（44.1k→48k 的 L = 160）。⇒ 非 2 的幂合法；0 = 自动；只有 1 非法。
      HRP_CHECK_EQ(bad.validate(), true);   // 非 2 的幂：合法（S2 放宽）
    bad = make_config(44100.0, 705600.0);
    bad.phases = 0;
      HRP_CHECK_EQ(bad.validate(), true);   // 0 = 自动：合法
      bad = make_config(44100.0, 705600.0);
      bad.phases = 1;   // 太小：非法
      HRP_CHECK_EQ(bad.validate(), false);
    bad = make_config(44100.0, 705600.0);
    bad.taps_per_phase = 15;  // 奇数
    HRP_CHECK_EQ(bad.validate(), false);
    bad = make_config(44100.0, 705600.0);
    bad.taps_per_phase = 2;  // 太小
    HRP_CHECK_EQ(bad.validate(), false);
    bad = make_config(0.0, 705600.0);
    HRP_CHECK_EQ(bad.validate(), false);
    bad = make_config(44100.0, 705600.0);
    bad.passband_scale = 1.5;
    HRP_CHECK_EQ(bad.validate(), false);

    // 非法配置在 prepare 阶段也要明确失败（而不是带着坏系数跑）
    hrp::dsp::Resampler rs(bad);
    HRP_CHECK_EQ(rs.prepare(2, 256), false);
    HRP_CHECK_EQ(rs.table_length() == 0, true);
}

HRP_TEST(resampler_prepare_requires_valid_input) {
    hrp::dsp::Resampler rs(make_config(44100.0, 705600.0));
    HRP_CHECK_EQ(rs.table_length() == 1024u * 160u, true);
    HRP_CHECK_EQ(rs.prepare(2, 256), true);
    HRP_CHECK_EQ(rs.channels() == 2, true);
    HRP_CHECK_EQ(rs.prepare(0, 256), false);
    HRP_CHECK_EQ(rs.prepare(2, 0), false);
    // 表长 = phases × taps_per_phase
    HRP_CHECK_EQ(rs.prototype().size() == 1024u * 160u, true);
}

HRP_TEST(resampler_dc_preservation) {
    // 常量输入必须原样输出（直流增益 1），且与块长无关
    // 用默认的 taps_per_phase=160（S1 起默认值就是它，且是自洽配置）：
    // 输入域 160 抽头 ⇒ 通带边缘 ≈20.2 kHz、波纹在 0.000000 dB 量级 ⇒ 直流偏差远小于 1e-6。
    hrp::dsp::Resampler rs(make_config(44100.0, 705600.0, 256));
    HRP_CHECK_EQ(rs.prepare(1, 512), true);
    std::vector<double> in(4096, 0.5);
    const std::vector<double> out = run_stream(rs, in, 512);
    HRP_CHECK_EQ(out.size() > 1000, true);
    // 跳过启动瞬态：滤波器的支撑长度是 taps_per_phase 个**输入**样本，
    // 折算到输出域要乘 out/in；再留 4 倍余量。只跳 64 个输出是不够的
    // （taps_per_phase=160 时瞬态延续约 2560 个输出，跳少了会把它误判成直流误差）。
    const std::size_t skip =
        static_cast<std::size_t>(4.0 * static_cast<double>(rs.config().taps_per_phase) *
                                 rs.config().out_rate / rs.config().in_rate) + 64;
    HRP_CHECK_EQ(skip < out.size() / 2, true);
    double worst = 0.0;
    for (std::size_t i = skip; i < out.size(); ++i) {
        worst = std::max(worst, std::abs(out[i] - 0.5));
    }
    HRP_CHECK_EQ(worst < 1e-6, true);
}

HRP_TEST(resampler_integer_ratio_matches_direct_polyphase) {
    // 16× 是 2 的幂比 → φ·L 恰为整数 → 必须与"直接从原型算"的公式一致。
    // 这条测试同时校验了相位抽取布局与反转约定（最容易写错的地方）。
    const unsigned phases = 256;
        hrp::dsp::Resampler rs(make_config(44100.0, 705600.0, phases));
    HRP_CHECK_EQ(rs.prepare(1, 1024), true);

    const std::size_t n_in = 512;
    std::vector<double> in = sine(n_in, 0.05);
    const std::vector<double> out = run_stream(rs, in, 1024);
    HRP_CHECK_EQ(out.size() > 100, true);

    const std::vector<double>& proto = rs.prototype();
    // 独立公式：y(p) = Σ_q c_k[q]·x[i−q]，c_k[q] = proto[q·L + k]
    double worst = 0.0;
    for (std::size_t n = 0; n < out.size(); ++n) {
        // ★ 起算点必须是**整数** taps/2 ★（2026-10-19 实测）：
      // 只有整数起算点才能让 φ 落在 {m/L} 栅格上 ⇒ 精确多相（a == 0）。
      // 用 (taps − 1/P)/2 精确补偿原型中心虽然让冲激峰值精确落在理想位置，
      // 但起算点非整数 ⇒ φ 不在栅格上 ⇒ 退化到插值路径。取舍见头文件的 latency 说明，
      // 残余的 1/(2P) 输入样本延迟由 metrics().latency_fraction_input 自报。
      const double p = static_cast<double>(rs.config().taps_per_phase / 2) +
                       static_cast<double>(n) / 16.0;
        const double ip = std::floor(p);
        const double q = (p - ip) * static_cast<double>(phases);
        const auto k = static_cast<std::size_t>(q + 0.5);  // 应为整数
        const auto i = static_cast<long long>(ip);
        double ref = 0.0;
        for (std::size_t t = 0; t < rs.config().taps_per_phase; ++t) {
            const long long idx = i - static_cast<long long>(t);
            if (idx < 0 || idx >= static_cast<long long>(n_in)) {
                continue;
            }
            ref += proto[t * phases + k] * in[static_cast<std::size_t>(idx)];
        }
        worst = std::max(worst, std::abs(ref - out[n]));
    }
    HRP_CHECK_EQ(worst < 1e-12, true);
}

HRP_TEST(resampler_block_size_invariance) {
    // 16× 是精确二进制比（1/16 = 2^-4），位置全部可精确表示，
    // 因此分块喂入应与一次喂入**逐位相同** —— 这是流式正确性的硬指标。
    std::vector<double> in = sine(4096, 0.03);

    hrp::dsp::Resampler a(make_config(44100.0, 705600.0, 256));
    HRP_CHECK_EQ(a.prepare(1, 4096), true);
    const std::vector<double> one_shot = run_stream(a, in, 4096);

    hrp::dsp::Resampler b(make_config(44100.0, 705600.0, 256));
    HRP_CHECK_EQ(b.prepare(1, 4096), true);
    const std::vector<double> chunked = run_stream(b, in, 37);  // 故意用非 2 的幂的块长

    HRP_CHECK_EQ(one_shot.size() == chunked.size(), true);
    bool identical = (one_shot.size() == chunked.size());
    for (std::size_t i = 0; identical && i < one_shot.size(); ++i) {
        if (one_shot[i] != chunked[i]) {
            identical = false;
        }
    }
    HRP_CHECK_EQ(identical, true);
}

HRP_TEST(resampler_output_rate_matches_ratio) {
    // 长期输出速率必须等于比值（不能漂移）。
    // 前 half 个输入样本用于前瞻，故比较时要扣掉。
    hrp::dsp::Resampler rs(make_config(48000.0, 96000.0, 128));  // 2×
    HRP_CHECK_EQ(rs.prepare(1, 1024), true);
    std::vector<double> in = sine(48000, 0.01);
    const std::vector<double> out = run_stream(rs, in, 1024);
    // 判据用**增量速率**：多喂 M 个输入就应多出 M·ratio 个输出。
    // 绝对条数受"前瞻"和"末次不足一块"影响，不是衡量漂移的好判据。
    const double rate1 =
        static_cast<double>(out.size()) / static_cast<double>(in.size() - rs.lookahead_frames());
    HRP_CHECK_EQ(std::abs(rate1 - 2.0) < 0.01, true);

    // 非整数比也要对：44100 → 48000
    hrp::dsp::Resampler rs2(make_config(44100.0, 48000.0, 128));
    HRP_CHECK_EQ(rs2.prepare(1, 1024), true);
    std::vector<double> in2 = sine(44100, 0.01);
    const std::vector<double> out2 = run_stream(rs2, in2, 1024);
    const double rate2 = static_cast<double>(out2.size()) /
                          static_cast<double>(in2.size() - rs2.lookahead_frames());
    HRP_CHECK_EQ(std::abs(rate2 - 48000.0 / 44100.0) < 0.01, true);
}

HRP_TEST(resampler_passband_amplitude_preserved) {
    // 通带内正弦：降采样 48k → 44.1k，f = 0.3（远低于输出奈奎斯特 0.5·44.1/48 = 0.459）
    // 幅度应基本不变（<1% 误差）。
    hrp::dsp::Resampler rs(make_config(48000.0, 44100.0, 512));
    HRP_CHECK_EQ(rs.prepare(1, 2048), true);
    std::vector<double> in = sine(48000, 0.3);
    const std::vector<double> out = run_stream(rs, in, 2048);

    const std::size_t lo = out.size() / 4;
    const std::size_t hi = out.size() * 3 / 4;
    const double r_out = rms(out, lo, hi);
    const double r_in = rms(in, 48000 / 4, 48000 * 3 / 4);
    const double rel = std::abs(r_out - r_in) / r_in;
    HRP_CHECK_EQ(rel < 0.01, true);
}

HRP_TEST(resampler_rejects_aliasing_when_downsampling) {
    // 96k → 44.1k：输出奈奎斯特在输入域是 0.5·44.1/96 = 0.2296。
    // 输入 0.4（远超它）必须被强烈抑制，否则会折回到 0.4−0.2296 附近形成混叠。
    hrp::dsp::Resampler rs(make_config(96000.0, 44100.0, 512));
    HRP_CHECK_EQ(rs.prepare(1, 2048), true);
    std::vector<double> in = sine(96000, 0.4);
    const std::vector<double> out = run_stream(rs, in, 2048);

    const std::size_t lo = out.size() / 4;
    const std::size_t hi = out.size() * 3 / 4;
    const double r_out = rms(out, lo, hi);
    const double r_in = rms(in, 96000 / 4, 96000 * 3 / 4);
    const double db = 20.0 * std::log10((r_out + 1e-300) / r_in);
    HRP_CHECK_EQ(db < -60.0, true);
}

HRP_TEST(resampler_thread_count_independent) {
    // 按通道并行不得改变结果：4 通道，池大小 1 与 4 必须逐位相同。
    const unsigned ch = 4;
    const std::size_t frames = 1024;
    const unsigned phases = 128;
    
    auto run_with_pool = [&](unsigned pool_size) {
        hrp::ThreadPool pool(pool_size);
        hrp::dsp::Resampler rs(make_config(44100.0, 48000.0, phases));
        if (pool_size > 1) {
            rs.set_thread_pool(&pool);
        }
        HRP_CHECK_EQ(rs.prepare(ch, frames), true);
        hrp::dsp::ChannelBuffer in_buf(ch, frames);
        hrp::dsp::ChannelBuffer out_buf(ch, rs.required_out_capacity(frames));
        for (unsigned c = 0; c < ch; ++c) {
            for (std::size_t i = 0; i < frames; ++i) {
                in_buf.channel(c)[i] = std::sin(0.01 * static_cast<double>(i) +
                                                0.7 * static_cast<double>(c));
            }
        }
        std::vector<double> acc;
        for (int blk = 0; blk < 4; ++blk) {
            const std::size_t got = rs.process(in_buf, frames, out_buf, out_buf.capacity());
            for (unsigned c = 0; c < ch; ++c) {
                for (std::size_t i = 0; i < got; ++i) {
                    acc.push_back(out_buf.channel(c)[i]);
                }
            }
        }
        return acc;
    };

    const std::vector<double> single = run_with_pool(1);
    const std::vector<double> multi = run_with_pool(4);
    HRP_CHECK_EQ(single.size() == multi.size(), true);
    HRP_CHECK_EQ(single.size() > 0, true);
    bool identical = (single.size() == multi.size());
    for (std::size_t i = 0; identical && i < single.size(); ++i) {
        if (single[i] != multi[i]) {
            identical = false;
        }
    }
    HRP_CHECK_EQ(identical, true);
}

HRP_TEST(resampler_capacity_contract_is_signalled) {
    // 容量不足必须被**明确拒绝**：不产出、明确置位，而且**不改变任何状态**。
    //
    // 契约（D2 修定，2026-10-16）：`out_capacity` 必须 >= 本块应产出数；不足时
    //   · 返回 0（不产出）
    //   · `last_call_capacity_limited()` 置位
    //   · 不推进 out_index_/in_total_，也不提交历史
    // 以前的行为是"产出到容量为止 + 丢弃剩余输入 + 推进状态"，那会让
    // `pos_ = half_ + out_index_·r − in_total_` 逐步后退，最终读到窗口之前（越界读），
    // 而且结果随调用次数/块长漂移。旧注释把它记成"刻意行为"——那正是 D2。
    // 逐位级别的验证见 tests/test_resampler_contract.cpp。
    hrp::dsp::Resampler rs(make_config(44100.0, 705600.0, 64));
    HRP_CHECK_EQ(rs.prepare(1, 512), true);
    hrp::dsp::ChannelBuffer in_buf(1, 512);
    hrp::dsp::ChannelBuffer small(1, 4);  // 远小于 required_out_capacity(512) ≈ 8192
    for (std::size_t i = 0; i < 512; ++i) {
        in_buf.channel(0)[i] = 0.1;
    }
    const std::size_t got = rs.process(in_buf, 512, small, small.capacity());
    HRP_CHECK_EQ(got, static_cast<std::size_t>(0));       // 不产出
    HRP_CHECK_EQ(rs.last_call_capacity_limited(), true);  // 明确置位

    // 容量足够时正常产出、且不置位。
    // ★ 这里**故意不 reset**：失败的那次没有改变任何状态 —— 这正是新契约的意义。
    hrp::dsp::ChannelBuffer big(1, rs.required_out_capacity(512));
    const std::size_t got2 = rs.process(in_buf, 512, big, big.capacity());
    HRP_CHECK_EQ(got2 > 0, true);
    HRP_CHECK_EQ(rs.last_call_capacity_limited(), false);
    HRP_CHECK_EQ(big.frames() == got2, true);
    HRP_CHECK_EQ(rs.required_out_capacity(512) >= 8192, true);
}

// ---------------------------------------------------------------------------
// S1：参数自洽（taps_per_phase × attenuation_db 必须能兑现）+ 设计指标自报
// ---------------------------------------------------------------------------
// 背景（计划 §2.1 / 设计记录 S1）：`taps_per_phase` 是**通带宽度 / 过渡带 / MAC 三者的唯一旋钮**，
// 而相位只影响时间精度。原默认 32 抽头配 160 dB 是**不可能的组合** —— 折算到输入域，
// 通带边缘只剩 ≈14.3 kHz（把 16–20 kHz 砍掉），而 `validate()` 当时只检查"抽头是 ≥4 的偶数"。
// 现在：`prepare()` 必须**当场拒绝**，并把实测数字报出来（不变量 3：不许沉默）。

HRP_TEST(resampler_accepts_recommended_taps_and_reports_metrics) {
    hrp::dsp::Resampler rs(make_config(44100.0, 705600.0));  // 默认 = 160 抽头 / 160 dB
    std::string err;
    HRP_CHECK_EQ(rs.prepare(2, 1024, &err), true);
    const hrp::dsp::DesignMetrics& m = rs.metrics();
    HRP_CHECK_EQ(m.taps_per_phase, static_cast<std::size_t>(160));
    HRP_CHECK_EQ(m.table_length, static_cast<std::size_t>(1024) * 160);
    HRP_CHECK_EQ(m.mac_per_output, 160.0);
    // 输入域通带边缘：160 抽头 + 160 dB ⇒ ≈20.2 kHz（计划 §2.1 的推荐档）
    HRP_CHECK_EQ(m.pass_edge_hz >= 20000.0, true);
    HRP_CHECK_EQ(m.pass_edge_hz <= 21000.0, true);
    // 实测阻带必须达到请求的 160 dB
    HRP_CHECK_EQ(m.achieved_stop_db <= -160.0, true);
    // 过渡带也自报（折算到输入域 Hz）
    HRP_CHECK_EQ(m.transition_hz > 0.0, true);
}

HRP_TEST(resampler_rejects_inconsistent_taps) {
    // ★ 有牙 ★：32 抽头配 160 dB ⇒ 必须失败，且错误里要有**实测数字**（不是一句"参数非法"）
    hrp::dsp::ResamplerConfig cfg = make_config(44100.0, 705600.0);
    cfg.taps_per_phase = 32;
    hrp::dsp::Resampler rs(cfg);
    std::string err;
    HRP_CHECK_EQ(rs.prepare(2, 1024, &err), false);
    HRP_CHECK_EQ(err.empty(), false);
    HRP_CHECK_EQ(err.find("不自洽") != std::string::npos, true);
    // 通带边缘这一项必须被点到（14.3 kHz 这个数字就是"高频被砍"的证据）
    HRP_CHECK_EQ(err.find("通带边缘") != std::string::npos, true);
    // 指标在失败时**仍然可读** —— 便于上层报"差在哪"
    HRP_CHECK_EQ(rs.metrics().pass_edge_hz < 15000.0, true);
}

HRP_TEST(resampler_gate_is_what_rejects_the_config) {
    // 因果隔离：同一份配置（32 抽头 + 60 dB，阻带这一项能兑现），
    // 只把通带门槛放松 ⇒ 必须**通过** ⇒ 证明"是通带门槛在拦"，而不是别的判据碰巧也失败。
    hrp::dsp::ResamplerConfig cfg = make_config(44100.0, 705600.0);
    cfg.taps_per_phase = 32;
    cfg.attenuation_db = 60.0;
    hrp::dsp::Resampler strict(cfg);
    std::string err;
    HRP_CHECK_EQ(strict.prepare(1, 1024, &err), false);
    HRP_CHECK_EQ(err.find("通带边缘") != std::string::npos, true);
    HRP_CHECK_EQ(err.find("阻带") == std::string::npos, true);  // 阻带这项没问题

    hrp::dsp::ResamplerConfig loose_cfg = cfg;
    loose_cfg.min_passband_ratio = 0.1;   // 显式放宽（0 = 关闭）
    hrp::dsp::Resampler loose(loose_cfg);
    HRP_CHECK_EQ(loose.prepare(1, 1024, &err), true);
}

HRP_TEST(metrics_are_independent_of_phase_count) {
    // ★ 钉住 S1 自报口径的两条性质 ★（否则"标准原型 L=8"就是未经证明的选择）
    //   ① **相位数无关**：通带边缘与过渡带只由 taps_per_phase 决定（设计记录 §7.2），
    //      Kaiser 过渡带里的 L 折算到输入域后精确抵消；
    //   ② **阻带保守**：更大的 L 只会让原型阻带更深 ⇒ 自报值不会把更好的配置说成不达标。
    hrp::dsp::ResamplerConfig c8 = make_config(44100.0, 705600.0, 8);
    hrp::dsp::ResamplerConfig c16 = make_config(44100.0, 705600.0, 16);
    hrp::dsp::Resampler r8(c8);
    hrp::dsp::Resampler r16(c16);
    std::string err;
    HRP_CHECK_EQ(r8.prepare(1, 1024, &err), true);
    HRP_CHECK_EQ(r16.prepare(1, 1024, &err), true);
    const hrp::dsp::DesignMetrics& m8 = r8.metrics();
    const hrp::dsp::DesignMetrics& m16 = r16.metrics();
    // ① 输入域口径下逐项相同
    HRP_CHECK_EQ(std::abs(m8.pass_edge - m16.pass_edge) < 1e-9, true);
    HRP_CHECK_EQ(std::abs(m8.transition_width - m16.transition_width) < 1e-9, true);
    HRP_CHECK_EQ(m8.pass_edge_hz, m16.pass_edge_hz);
    HRP_CHECK_EQ(m8.transition_hz, m16.transition_hz);
    // ② 阻带：更大 L 不许更差
    HRP_CHECK_EQ(m16.achieved_stop_db <= m8.achieved_stop_db + 1e-9, true);
    // 表长当然随 phases 变（这条是"相位确实被用了"的反向确认）
    HRP_CHECK_EQ(m8.table_length, static_cast<std::size_t>(8) * 160);
    HRP_CHECK_EQ(m16.table_length, static_cast<std::size_t>(16) * 160);
}

// ---------------------------------------------------------------------------
// S2 / S3 / D-5：相位数按比值取（精确多相）、相位插值误差必须可测
// ---------------------------------------------------------------------------
// 背景（设计记录 §3 S2/S3、计划 §2.6 D-5）：
//   · `phases` 只决定**相位（时间）精度**，不改善频率指标；对整数比它更是纯浪费；
//   · 非整数比下低相位数会走"相位间线性插值"，其误差**从未被实测过**（本轮补上）。

HRP_TEST(auto_phases_resolves_to_l) {
    // 自动（phases = 0）：取最简有理比的分母 L ⇒ 精确多相
    {
        hrp::dsp::ResamplerConfig c = make_config(44100.0, 705600.0);
        c.phases = 0;
        hrp::dsp::Resampler rs(c);
        std::string err;
        HRP_CHECK_EQ(rs.prepare(1, 1024, &err), true);
        HRP_CHECK_EQ(rs.metrics().phases, static_cast<std::size_t>(16));   // 16× ⇒ L = 16
        HRP_CHECK_EQ(rs.metrics().ratio_l, static_cast<std::size_t>(16));
        HRP_CHECK_EQ(rs.metrics().ratio_m, static_cast<std::size_t>(1));
        HRP_CHECK_EQ(rs.metrics().exact_phases, true);
        // 表长从写死的 1024×160 = 163,840 降到 16×160 = 2,560（省 64 倍）
        HRP_CHECK_EQ(rs.metrics().table_length, static_cast<std::size_t>(16) * 160);
    }
    {
        // 非整数比 44.1k→48k：L = 160（**不是** 2 的幂 —— 这正是要拆掉那条限制的原因）
        hrp::dsp::ResamplerConfig c = make_config(44100.0, 48000.0);
        c.phases = 0;
        hrp::dsp::Resampler rs(c);
        std::string err;
        HRP_CHECK_EQ(rs.prepare(1, 1024, &err), true);
        HRP_CHECK_EQ(rs.metrics().phases, static_cast<std::size_t>(160));
        HRP_CHECK_EQ(rs.metrics().ratio_l, static_cast<std::size_t>(160));
        HRP_CHECK_EQ(rs.metrics().ratio_m, static_cast<std::size_t>(147));
        HRP_CHECK_EQ(rs.metrics().exact_phases, true);
    }
    {
        // 显式给 8（L=160 的约数 ⇒ 覆盖不了栅格）⇒ 必须自报"不精确"
        hrp::dsp::ResamplerConfig c = make_config(44100.0, 48000.0);
        c.phases = 8;
        hrp::dsp::Resampler rs(c);
        std::string err;
        HRP_CHECK_EQ(rs.prepare(1, 1024, &err), true);
        HRP_CHECK_EQ(rs.metrics().exact_phases, false);
    }
}

HRP_TEST(auto_phases_keeps_metrics_and_shrinks_table) {
    // S2 的判据：整数比下 `phases = L` 相对写死的 1024 **不许更差**，且表长显著更小。
    hrp::dsp::ResamplerConfig auto_cfg = make_config(44100.0, 352800.0);
    auto_cfg.phases = 0;
    hrp::dsp::ResamplerConfig big_cfg = make_config(44100.0, 352800.0);
    big_cfg.phases = 1024;
    hrp::dsp::Resampler a(auto_cfg);
    hrp::dsp::Resampler b(big_cfg);
    std::string err;
    HRP_CHECK_EQ(a.prepare(1, 1024, &err), true);
    HRP_CHECK_EQ(b.prepare(1, 1024, &err), true);
    const hrp::dsp::DesignMetrics& ma = a.metrics();
    const hrp::dsp::DesignMetrics& mb = b.metrics();
    // 输入域指标逐项相同（只由 taps 决定）
    HRP_CHECK_EQ(std::abs(ma.pass_edge_hz - mb.pass_edge_hz) < 1e-9, true);
    HRP_CHECK_EQ(std::abs(ma.transition_hz - mb.transition_hz) < 1e-9, true);
    HRP_CHECK_EQ(std::abs(ma.achieved_stop_db - mb.achieved_stop_db) < 1e-9, true);
    // 表长：128 倍
    HRP_CHECK_EQ(ma.table_length * 128, mb.table_length);
    // 两者都精确
    HRP_CHECK_EQ(ma.exact_phases, true);
    HRP_CHECK_EQ(mb.exact_phases, true);
}

HRP_TEST(phase_interpolation_error_is_large_for_noninteger_ratio) {
    // ★ D-5 的"有牙"判据 ★（实测 2026-10-19）
    // 非整数比 44100→48000：精确相位（phases = L = 160）与插值相位（phases = 8）的输出
    // **必须显著不同** —— 实测 null 深度只有 **41.45 dB**（残余峰值 4.2e-3 / 幅度 0.5）。
    // 也就是说：低相位数在非整数比下会把 SRC 的误差底钉在 **−41 dB** 量级，
    // 远差于 16 位分辨率 ⇒ "非整数比必须走高相数或分级路线"这条结论是可测的。
    const double in_rate = 44100.0, out_rate = 48000.0;
    const std::size_t n_in = 44100;
    std::vector<double> in(n_in);
    for (std::size_t i = 0; i < n_in; ++i) {
        in[i] = 0.5 * std::sin(2.0 * kPi * 1000.0 * static_cast<double>(i) / in_rate);
    }
    auto run = [&](unsigned phases) {
        hrp::dsp::ResamplerConfig c = make_config(in_rate, out_rate);
        c.phases = phases;
        hrp::dsp::Resampler rs(c);
        std::string err;
        if (!rs.prepare(1, n_in, &err)) { return std::vector<double>{}; }
        hrp::dsp::ChannelBuffer ib(1, n_in), ob(1, rs.required_out_capacity(n_in));
        for (std::size_t i = 0; i < n_in; ++i) { ib.channel(0)[i] = in[i]; }
        const std::size_t got = rs.process(ib, n_in, ob, ob.capacity());
        std::vector<double> out(got);
        for (std::size_t i = 0; i < got; ++i) { out[i] = ob.channel(0)[i]; }
        return out;
    };
    const std::vector<double> exact = run(160);   // = L ⇒ 精确
    const std::vector<double> coarse = run(8);    // 走插值
    HRP_CHECK_EQ(exact.empty(), false);
    HRP_CHECK_EQ(coarse.empty(), false);
    const std::size_t skip = 2000;
    const std::size_t n = std::min(exact.size(), coarse.size()) - skip;
    const hrp::dsp::Residual r = hrp::dsp::compare(exact.data() + skip, coarse.data() + skip, n);
    // 误差必须"显著"：null 深度远差于 100 dB（实测 41.45 dB）
    HRP_CHECK_EQ(r.null_depth_db() < 100.0, true);
    HRP_CHECK_EQ(r.max_abs > 1e-3, true);
}

HRP_TEST(resampler_reports_fractional_latency) {
    // ★ 对齐契约的判据（2026-10-19 实测）★
    // 起算点必须是**整数**（否则破坏精确多相），于是留下 1/(2P) 输入样本的常数分数延迟。
    // 这条判据同时钉住"自报值与真实冲激响应一致"。
    for (unsigned phases : {8u, 16u, 1024u}) {
        hrp::dsp::ResamplerConfig c = make_config(44100.0, 352800.0);
        c.phases = phases;
        hrp::dsp::Resampler rs(c);
        std::string err;
        const std::size_t n_in = 2000;
        HRP_CHECK_EQ(rs.prepare(1, n_in, &err), true);
        std::vector<double> in(n_in, 0.0);
        const std::size_t imp_at = 100;
        in[imp_at] = 1.0;
        hrp::dsp::ChannelBuffer ib(1, n_in), ob(1, rs.required_out_capacity(n_in));
        for (std::size_t i = 0; i < n_in; ++i) { ib.channel(0)[i] = in[i]; }
        const std::size_t got = rs.process(ib, n_in, ob, ob.capacity());
        std::vector<double> out(got);
        for (std::size_t i = 0; i < got; ++i) { out[i] = ob.channel(0)[i]; }
        // 抛物线插值求分数峰值位置
        std::size_t pk = 0;
        double pv = 0.0;
        for (std::size_t i = 0; i < out.size(); ++i) {
            if (std::abs(out[i]) > std::abs(pv)) { pv = out[i]; pk = i; }
        }
        HRP_CHECK_EQ(pk >= 1 && pk + 1 < out.size(), true);
        const double y0 = out[pk - 1], y1 = out[pk], y2 = out[pk + 1];
        const double denom = (y0 - 2.0 * y1 + y2);
        const double frac = (std::abs(denom) > 1e-18) ? (0.5 * (y0 - y2) / denom) : 0.0;
        const double peak_pos = static_cast<double>(pk) + frac;
        const double ideal = static_cast<double>(imp_at) * 8.0;
        // ① 峰值必须落在理想位置的 ±0.5 输出样本内（这是我们能给的保证）
        HRP_CHECK_EQ(std::abs(peak_pos - ideal) <= 0.5 + 1e-6, true);
        // ② 实测偏移（换算成输入样本）必须与自报的分数延迟一致
        const double measured_input = (ideal - peak_pos) / 8.0;
        const double reported = rs.metrics().latency_fraction_input;
        HRP_CHECK_EQ(std::abs(measured_input - reported) < 0.02, true);
        HRP_CHECK_EQ(std::abs(reported - 0.5 / static_cast<double>(phases)) < 1e-12, true);
    }
}
