// 滤波器设计器测试
//
// 这套测试的重点是**用频域实测来校验设计结果**，而不是自我验证：
// response_db() 是直接 DFT，所以"阻带真的压下去了吗"这类问题是真的在被测，
// 而不是在对比两份相同的代码。

#include "test_framework.hpp"

#include <cmath>
#include <cstdio>
#include <cstddef>
#include <vector>

#include <hrp/filter_design.hpp>

namespace {

using hrp::dsp::PolyphaseFilter;

[[nodiscard]] double sum_of(const std::vector<double>& v) {
    double s = 0.0;
    for (const double x : v) {
        s += x;
    }
    return s;
}

}  // namespace

HRP_TEST(kaiser_beta_matches_formula) {
    HRP_CHECK_EQ(hrp::dsp::kaiser_beta(20.0) == 0.0, true);  // <21 → 0
    HRP_CHECK_EQ(hrp::dsp::kaiser_beta(60.0) > 5.6 && hrp::dsp::kaiser_beta(60.0) < 5.7, true);
    HRP_CHECK_EQ(hrp::dsp::kaiser_beta(30.0) > 2.1 && hrp::dsp::kaiser_beta(30.0) < 2.2, true);
    // 单调：衰减要求越高，β 越大
    HRP_CHECK_EQ(hrp::dsp::kaiser_beta(120.0) > hrp::dsp::kaiser_beta(60.0), true);
}

HRP_TEST(bessel_i0_known_values) {
    HRP_CHECK_EQ(std::abs(hrp::dsp::bessel_i0(0.0) - 1.0) < 1e-15, true);
    HRP_CHECK_EQ(std::abs(hrp::dsp::bessel_i0(1.0) - 1.2660658777520084) < 1e-12, true);
    HRP_CHECK_EQ(std::abs(hrp::dsp::bessel_i0(5.0) - 27.239871823604442) < 1e-9, true);
    // 级数在两端都应单调增
    HRP_CHECK_EQ(hrp::dsp::bessel_i0(8.0) > hrp::dsp::bessel_i0(5.0), true);
}

HRP_TEST(kaiser_window_shape) {
    const std::vector<double> w = hrp::dsp::kaiser_window(101, 100.0);
    HRP_CHECK_EQ(w.size() == 101, true);
    // 峰值在中心
    std::size_t peak = 0;
    for (std::size_t i = 1; i < w.size(); ++i) {
        if (w[i] > w[peak]) {
            peak = i;
        }
    }
    HRP_CHECK_EQ(peak == 50, true);
    // 中心接近 1，两端相等且明显更小
    HRP_CHECK_EQ(std::abs(w[50] - 1.0) < 1e-12, true);
    HRP_CHECK_EQ(std::abs(w[0] - w[100]) < 1e-15, true);
    HRP_CHECK_EQ(w[0] < 0.1, true);
    // 对称
    bool symmetric = true;
    for (std::size_t i = 0; i < w.size(); ++i) {
        if (std::abs(w[i] - w[w.size() - 1 - i]) > 1e-15) {
            symmetric = false;
        }
    }
    HRP_CHECK_EQ(symmetric, true);
    // taps<=1 的边界
    HRP_CHECK_EQ(hrp::dsp::kaiser_window(1, 100.0).size() == 1, true);
    HRP_CHECK_EQ(hrp::dsp::kaiser_window(1, 100.0)[0] == 1.0, true);
}

HRP_TEST(lowpass_is_symmetric_with_unity_dc) {
    const std::vector<double> h = hrp::dsp::design_lowpass(257, 0.1, 100.0);
    HRP_CHECK_EQ(h.size() == 257, true);
    HRP_CHECK_EQ(std::abs(sum_of(h) - 1.0) < 1e-12, true);
    bool symmetric = true;
    for (std::size_t i = 0; i < h.size(); ++i) {
        if (std::abs(h[i] - h[h.size() - 1 - i]) > 1e-15) {
            symmetric = false;
        }
    }
    HRP_CHECK_EQ(symmetric, true);
    // 直流响应应为 0 dB
    HRP_CHECK_EQ(std::abs(hrp::dsp::response_db(h, 0.0)) < 1e-9, true);
}

HRP_TEST(lowpass_meets_passband_and_stopband) {
    // 4096 抽头、截止 0.05、要求 120 dB。
    // Kaiser 经验式下过渡带约 0.0003（归一化），所以从 0.06 起应已深入阻带。
    const std::vector<double> h = hrp::dsp::design_lowpass(4096, 0.05, 120.0);
    HRP_CHECK_EQ(h.size() == 4096, true);

    // 通带：0..0.04 应接近 0 dB（Kaiser 120 dB 对应波纹约 1e-6，留很大余量）
    bool passband_ok = true;
    for (double f = 0.0; f <= 0.0400001; f += 0.005) {
        if (std::abs(hrp::dsp::response_db(h, f)) > 0.1) {
            passband_ok = false;
        }
    }
    HRP_CHECK_EQ(passband_ok, true);

    // 阻带：0.06..0.49 应低于 -100 dB
    bool stopband_ok = true;
    double worst_db = -1000.0;
    for (double f = 0.06; f <= 0.49; f += 0.01) {
        const double db = hrp::dsp::response_db(h, f);
        if (db > worst_db) {
            worst_db = db;
        }
        if (db > -100.0) {
            stopband_ok = false;
        }
    }
    HRP_CHECK_EQ(worst_db < -100.0, true);
    HRP_CHECK_EQ(stopband_ok, true);
}

HRP_TEST(lowpass_richer_spec_gives_deeper_stopband) {
    // 同一截止、同一长度：要求更高的衰减应换得更深的阻带（β 更大→旁瓣更低）
    const std::vector<double> soft = hrp::dsp::design_lowpass(1024, 0.1, 60.0);
    const std::vector<double> hard = hrp::dsp::design_lowpass(1024, 0.1, 120.0);
    double soft_worst = -1000.0;
    double hard_worst = -1000.0;
    for (double f = 0.15; f <= 0.49; f += 0.01) {
        soft_worst = std::max(soft_worst, hrp::dsp::response_db(soft, f));
        hard_worst = std::max(hard_worst, hrp::dsp::response_db(hard, f));
    }
    HRP_CHECK_EQ(hard_worst < soft_worst, true);
}

HRP_TEST(design_for_ratio_band_edges) {
    // L=8 上采样：输入带宽折算到上采样域是 0.5/8 = 0.0625
    const std::vector<double> p = hrp::dsp::design_for_ratio(8, 1, 512, 120.0);
    HRP_CHECK_EQ(p.size() == 8u * 512u, true);
    HRP_CHECK_EQ(std::abs(sum_of(p) - 1.0) < 1e-12, true);
    HRP_CHECK_EQ(std::abs(hrp::dsp::response_db(p, 0.0)) < 1e-9, true);
    // 通带内（0.05 < 0.0625）应基本平坦
    HRP_CHECK_EQ(std::abs(hrp::dsp::response_db(p, 0.05)) < 0.1, true);
    // 镜像频段应被压住：0.2 远在过渡带之外
    HRP_CHECK_EQ(hrp::dsp::response_db(p, 0.2) < -100.0, true);

    // L=1、M=8 下采样：截止取 min(0.5/1, 0.5/8)=0.0625，与上式相同
    const std::vector<double> q = hrp::dsp::design_for_ratio(1, 8, 512, 120.0);
    HRP_CHECK_EQ(q.size() == 512u, true);
    HRP_CHECK_EQ(std::abs(sum_of(q) - 1.0) < 1e-12, true);

    // 非法参数返回空
    HRP_CHECK_EQ(hrp::dsp::design_for_ratio(0, 1, 512, 120.0).empty(), true);
    HRP_CHECK_EQ(hrp::dsp::design_for_ratio(8, 1, 0, 120.0).empty(), true);
}

HRP_TEST(polyphase_layout_and_roundtrip) {
    const std::vector<double> proto = hrp::dsp::design_for_ratio(8, 1, 128, 100.0);
    const PolyphaseFilter pf = PolyphaseFilter::from_prototype(proto, 8);
    HRP_CHECK_EQ(pf.empty(), false);
    HRP_CHECK_EQ(pf.phases() == 8, true);
    HRP_CHECK_EQ(pf.taps_per_phase() == 128, true);
    HRP_CHECK_EQ(pf.prototype_length() == proto.size(), true);

    // 每相是连续内存，且第 p 相第 k 个 = 原型第 k*8+p 个
    bool layout_ok = true;
    for (std::size_t p = 0; p < 8; ++p) {
        const double* ph = pf.phase(p);
        for (std::size_t k = 0; k < 128; ++k) {
            if (ph[k] != proto[k * 8 + p]) {
                layout_ok = false;
            }
        }
    }
    HRP_CHECK_EQ(layout_ok, true);

    // 还原应**逐位相等**（这只是重排，不涉及算术）
    const std::vector<double> back = pf.to_prototype();
    bool same = (back.size() == proto.size());
    for (std::size_t i = 0; same && i < proto.size(); ++i) {
        if (back[i] != proto[i]) {
            same = false;
        }
    }
    HRP_CHECK_EQ(same, true);

    // 重排不得改变总直流增益
    HRP_CHECK_EQ(std::abs(sum_of(back) - 1.0) < 1e-12, true);

    // 越界与非法相数
    HRP_CHECK_EQ(pf.phase(8) == nullptr, true);
    HRP_CHECK_EQ(hrp::dsp::design_for_ratio(8, 1, 128, 100.0).size() % 7 != 0, true);
    const PolyphaseFilter bad =
        PolyphaseFilter::from_prototype(hrp::dsp::design_for_ratio(8, 1, 128, 100.0), 7);
    HRP_CHECK_EQ(bad.empty(), true);
    HRP_CHECK_EQ(PolyphaseFilter::from_prototype(proto, 0).empty(), true);
    HRP_CHECK_EQ(PolyphaseFilter::from_prototype({}, 4).empty(), true);
}

HRP_TEST(polyphase_phases_sum_to_prototype_dc) {
    // 多相分解的物理含义：把 L 个相位的输出交织起来就是原型。
    // 因此"所有系数之和"（= 直流增益）必须守恒。
    const std::vector<double> proto = hrp::dsp::design_for_ratio(6, 1, 64, 110.0);
    const PolyphaseFilter pf = PolyphaseFilter::from_prototype(proto, 6);
    double total = 0.0;
    for (std::size_t p = 0; p < pf.phases(); ++p) {
        const double* ph = pf.phase(p);
        for (std::size_t k = 0; k < pf.taps_per_phase(); ++k) {
            total += ph[k];
        }
    }
    HRP_CHECK_EQ(std::abs(total - 1.0) < 1e-12, true);
    // 各相直流增益之和 = 1（用于重采样器的增益校验）
    double phase_dc = 0.0;
    for (std::size_t p = 0; p < pf.phases(); ++p) {
        const double* ph = pf.phase(p);
        for (std::size_t k = 0; k < pf.taps_per_phase(); ++k) {
            phase_dc += ph[k];
        }
    }
    HRP_CHECK_EQ(std::abs(phase_dc - 1.0) < 1e-12, true);
}

HRP_TEST(response_db_sanity) {
    // 单位冲激：全频段 0 dB
    std::vector<double> delta(8, 0.0);
    delta[0] = 1.0;
    HRP_CHECK_EQ(std::abs(hrp::dsp::response_db(delta, 0.0)) < 1e-12, true);
    HRP_CHECK_EQ(std::abs(hrp::dsp::response_db(delta, 0.25)) < 1e-12, true);
    // 纯延迟一个采样：幅度仍为 1，只是相位变化
    std::vector<double> delay(8, 0.0);
    delay[1] = 1.0;
    HRP_CHECK_EQ(std::abs(hrp::dsp::response_db(delay, 0.37)) < 1e-12, true);
    // 正负交替：在奈奎斯特处为 +6 dB
    std::vector<double> alt = {1.0, -1.0};
    HRP_CHECK_EQ(std::abs(hrp::dsp::response_db(alt, 0.5) - 6.020599913279624) < 1e-9, true);
    HRP_CHECK_EQ(hrp::dsp::response_db(alt, 0.0) < -100.0, true);
}

// ---------------------------------------------------------------------------
// B4：设计验收（evaluate_design）—— 通带盲区与"判据要有牙"
// ---------------------------------------------------------------------------
// 这一组判据存在的原因（计划 §3 B4）：验收逻辑原来留在 tools/design/main.cpp 里，
// **没有单元判据**，于是"只扫 0..0.4*cutoff + pass 判定不含通带项"这两处缺陷静默存在了很久 ——
// 8× 下 0.4*cutoff 只有 0..8.8 kHz，而真正的通带边缘在 ≈20.5 kHz。
// 把逻辑搬进库之后，下面每条都能直接测。

HRP_TEST(design_report_passband_covers_whole_band) {
    // 8×/160 抽头：验收上界必须远超过旧的 0.4*cutoff（= 0.025），且确实通过
    const std::vector<double> h = hrp::dsp::design_for_ratio(8, 1, 160, 160.0);
    HRP_CHECK_EQ(h.size(), static_cast<std::size_t>(1280));
    const hrp::dsp::DesignReport r = hrp::dsp::evaluate_design(h, 0.5 / 8.0, 160.0);
    HRP_CHECK_EQ(r.pass, true);
    HRP_CHECK_EQ(r.pass_edge > 0.055, true);      // 旧口径是 0.025
    HRP_CHECK_EQ(r.stopband_reached, true);
    HRP_CHECK_EQ(r.worst_stop_db <= -160.0, true);
    // 折算到输入域：pass_edge × L × 44100 应落在 20 kHz 量级（文献给的是 ≈20.4 kHz）
    const double pass_edge_hz = r.pass_edge * 8.0 * 44100.0;
    HRP_CHECK_EQ(pass_edge_hz > 20000.0, true);
    HRP_CHECK_EQ(pass_edge_hz < 21000.0, true);
}

HRP_TEST(design_report_rejects_passband_dip) {
    // ★ 有牙 ★：在通带里注入凹坑 ⇒ 必须**失败**，且原因里必须出现「通带波纹」
    const std::vector<double> good = hrp::dsp::design_for_ratio(8, 1, 160, 160.0);
    const std::vector<double> bad = hrp::dsp::inject_passband_dip(good, -1.0, 0.04);
    HRP_CHECK_EQ(bad.size(), good.size() + 2);
    const hrp::dsp::DesignReport r = hrp::dsp::evaluate_design(bad, 0.5 / 8.0, 160.0);
    HRP_CHECK_EQ(r.pass, false);
    HRP_CHECK_EQ(r.fail_reason.find("通带波纹") != std::string::npos, true);
    HRP_CHECK_EQ(r.passband_ripple_db > 0.1, true);
}

HRP_TEST(design_report_passband_dip_is_what_the_limit_catches) {
    // 同一份注入系数，把通带波纹上限放松 ⇒ 原因里**不再**出现「通带波纹」
    // ⇒ 证明"是通带这一项在拦"，而不是别的判据碰巧也失败（判据的因果被钉住）
    const std::vector<double> good = hrp::dsp::design_for_ratio(8, 1, 160, 160.0);
    const std::vector<double> bad = hrp::dsp::inject_passband_dip(good, -1.0, 0.04);
    const hrp::dsp::DesignReport strict = hrp::dsp::evaluate_design(bad, 0.5 / 8.0, 160.0, 0.1);
    const hrp::dsp::DesignReport loose = hrp::dsp::evaluate_design(bad, 0.5 / 8.0, 160.0, 100.0);
    HRP_CHECK_EQ(strict.fail_reason.find("通带波纹") != std::string::npos, true);
    HRP_CHECK_EQ(loose.fail_reason.find("通带波纹") == std::string::npos, true);
    // 两次测到的波纹是同一个数（上限只影响判定，不影响测量）
    HRP_CHECK_EQ(strict.passband_ripple_db, loose.passband_ripple_db);
}

HRP_TEST(design_report_rejects_inconsistent_taps_and_attenuation) {
    // S1 的典型不自洽：32 抽头（每相）配 160 dB ⇒ 阻带达不到，必须失败并指名阻带
    const std::vector<double> h = hrp::dsp::design_for_ratio(8, 1, 32, 160.0);
    const hrp::dsp::DesignReport r = hrp::dsp::evaluate_design(h, 0.5 / 8.0, 160.0);
    HRP_CHECK_EQ(r.pass, false);
    HRP_CHECK_EQ(r.fail_reason.find("阻带") != std::string::npos, true);
}

HRP_TEST(design_report_flags_degenerate_transition) {
    // 过渡带宽到把通带吃掉 ⇒ 必须失败，并给出"无可用通带"这个原因（不是沉默通过）
    const std::vector<double> h = hrp::dsp::design_for_ratio(2, 1, 4, 160.0);
    HRP_CHECK_EQ(h.empty(), false);
    const hrp::dsp::DesignReport r = hrp::dsp::evaluate_design(h, 0.5 / 2.0, 160.0);
    HRP_CHECK_EQ(r.pass, false);
    HRP_CHECK_EQ(r.fail_reason.find("无可用通带") != std::string::npos, true);
}

HRP_TEST(design_report_rejects_empty_coefficients) {
    const hrp::dsp::DesignReport r = hrp::dsp::evaluate_design({}, 0.05, 120.0);
    HRP_CHECK_EQ(r.pass, false);
    HRP_CHECK_EQ(r.fail_reason.empty(), false);
}
