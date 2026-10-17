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
#include <hrp/resampler.hpp>
#include <hrp/thread_pool.hpp>

namespace {

constexpr double kPi = 3.14159265358979323846;

[[nodiscard]] hrp::dsp::ResamplerConfig make_config(double in_rate, double out_rate,
                                                    unsigned phases = 1024,
                                                    std::size_t tpp = 16) {
    hrp::dsp::ResamplerConfig c;
    c.in_rate = in_rate;
    c.out_rate = out_rate;
    c.phases = phases;
    c.taps_per_phase = tpp;
    c.attenuation_db = 140.0;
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
    bad.phases = 3;  // 非 2 的幂
    HRP_CHECK_EQ(bad.validate(), false);
    bad = make_config(44100.0, 705600.0);
    bad.phases = 0;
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
    HRP_CHECK_EQ(rs.table_length() == 1024u * 16u, true);
    HRP_CHECK_EQ(rs.prepare(2, 256), true);
    HRP_CHECK_EQ(rs.channels() == 2, true);
    HRP_CHECK_EQ(rs.prepare(0, 256), false);
    HRP_CHECK_EQ(rs.prepare(2, 0), false);
    // 表长 = phases × taps_per_phase
    HRP_CHECK_EQ(rs.prototype().size() == 1024u * 16u, true);
}

HRP_TEST(resampler_dc_preservation) {
    // 常量输入必须原样输出（直流增益 1），且与块长无关
    // tpp=8 的插值核只有 8 个输入域抽头，相位和波纹约 -74 dB -> 直流偏差 5e-5。
    // 取 tpp=32（波纹 -140 dB）并给 1e-6 容差：实测偏差 7.9e-08，余量充足。
    hrp::dsp::Resampler rs(make_config(44100.0, 705600.0, 256, 32));
    HRP_CHECK_EQ(rs.prepare(1, 512), true);
    std::vector<double> in(4096, 0.5);
    const std::vector<double> out = run_stream(rs, in, 512);
    HRP_CHECK_EQ(out.size() > 1000, true);
    // 跳过启动瞬态：滤波器的支撑长度是 taps_per_phase 个**输入**样本，
    // 折算到输出域要乘 out/in；再留 4 倍余量。只跳 64 个输出是不够的
    // （tpp=32 时瞬态延续约 512 个输出，会把它误判成直流误差）。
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
    const std::size_t tpp = 8;
    hrp::dsp::Resampler rs(make_config(44100.0, 705600.0, phases, tpp));
    HRP_CHECK_EQ(rs.prepare(1, 1024), true);

    const std::size_t n_in = 512;
    std::vector<double> in = sine(n_in, 0.05);
    const std::vector<double> out = run_stream(rs, in, 1024);
    HRP_CHECK_EQ(out.size() > 100, true);

    const std::vector<double>& proto = rs.prototype();
    const std::size_t half = tpp / 2;
    // 独立公式：y(p) = Σ_q c_k[q]·x[i−q]，c_k[q] = proto[q·L + k]
    double worst = 0.0;
    for (std::size_t n = 0; n < out.size(); ++n) {
        const double p = static_cast<double>(half) + static_cast<double>(n) / 16.0;
        const double ip = std::floor(p);
        const double q = (p - ip) * static_cast<double>(phases);
        const auto k = static_cast<std::size_t>(q + 0.5);  // 应为整数
        const auto i = static_cast<long long>(ip);
        double ref = 0.0;
        for (std::size_t t = 0; t < tpp; ++t) {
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

    hrp::dsp::Resampler a(make_config(44100.0, 705600.0, 256, 8));
    HRP_CHECK_EQ(a.prepare(1, 4096), true);
    const std::vector<double> one_shot = run_stream(a, in, 4096);

    hrp::dsp::Resampler b(make_config(44100.0, 705600.0, 256, 8));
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
    hrp::dsp::Resampler rs(make_config(48000.0, 96000.0, 128, 8));  // 2×
    HRP_CHECK_EQ(rs.prepare(1, 1024), true);
    std::vector<double> in = sine(48000, 0.01);
    const std::vector<double> out = run_stream(rs, in, 1024);
    // 判据用**增量速率**：多喂 M 个输入就应多出 M·ratio 个输出。
    // 绝对条数受"前瞻"和"末次不足一块"影响，不是衡量漂移的好判据。
    const double rate1 =
        static_cast<double>(out.size()) / static_cast<double>(in.size() - rs.lookahead_frames());
    HRP_CHECK_EQ(std::abs(rate1 - 2.0) < 0.01, true);

    // 非整数比也要对：44100 → 48000
    hrp::dsp::Resampler rs2(make_config(44100.0, 48000.0, 128, 8));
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
    hrp::dsp::Resampler rs(make_config(48000.0, 44100.0, 512, 24));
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
    hrp::dsp::Resampler rs(make_config(96000.0, 44100.0, 512, 32));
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
    const std::size_t tpp = 8;

    auto run_with_pool = [&](unsigned pool_size) {
        hrp::ThreadPool pool(pool_size);
        hrp::dsp::Resampler rs(make_config(44100.0, 48000.0, phases, tpp));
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
    hrp::dsp::Resampler rs(make_config(44100.0, 705600.0, 64, 8));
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
