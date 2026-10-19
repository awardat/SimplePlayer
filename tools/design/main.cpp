// hrp-design —— 滤波器设计报告
//
// 为什么需要它：设计器本身只返回系数表，"这组系数到底好不好"必须**测量**才知道。
// 本工具用直接 DFT 实测通带波纹、阻带最差点、过渡带宽度与群延迟，
// 并给出与请求指标的对照结论。这样每次调整设计方法都有可比的数字，
// 而不是靠肉眼看系数。
//
// 用法：
//   hrp-design --taps 8192 --cutoff 0.05 --atten 120
//   hrp-design --ratio 8/1 --taps-per-phase 1024 --atten 140
//   hrp-design --taps 4096 --cutoff 0.05 --atten 120 --sweep   （打印频响曲线）

#include <hrp/console.hpp>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <hrp/filter_design.hpp>

namespace {

struct Options {
    std::size_t taps = 8192;
    double cutoff = 0.05;
    // 通带波纹上限（dB）。★ B4 起 pass 判定**纳入**这一项 —— 见 filter_design.hpp 的 DesignReport。
    double ripple_db = 0.1;
    // ★ 判据钩子 ★（只服务"判据必须能失败"的验证，不进任何正常路径）：
    // 故意把系数与一个 3 抽头凹陷卷积，在通带里造出指定深度的凹坑，用于验证
    // "通带波纹超标 ⇒ 必须报未满足"。与 SP_BOUNDED_CALL_PROBE_MS 同类。
    double inject_dip_db = 0.0;   // 0 = 不注入
    double inject_dip_f = -1.0;   // <0 ⇒ 取 0.5*cutoff
    double atten = 120.0;
    std::size_t ratio_l = 0;  // >0 时改用 design_for_ratio
    std::size_t ratio_m = 1;
    std::size_t taps_per_phase = 1024;
    bool ratio_mode = false;
    bool sweep = false;
    bool polyphase = false;
    std::size_t phases = 8;
};

void usage() {
    std::printf(
        "hrp-design —— 滤波器设计报告\n"
        "  --taps N            抽头数（默认 8192）\n"
        "  --cutoff F          归一化截止频率 0<F<0.5（默认 0.05）\n"
        "  --atten DB          目标阻带衰减（默认 120）\n"
        "  --ripple-db DB      通带波纹上限（默认 0.1）—— pass 判定包含这一项\n"
        "  --inject-dip DB [F] 判据钩子：在通带里注入凹坑（验证「通带超标必须报未满足」）\n"
        "  --ratio L/M         按重采样比设计原型（例如 8/1），需配合 --taps-per-phase\n"
        "  --taps-per-phase N  每相抽头数（默认 1024）\n"
        "  --polyphase N       按 N 相分解并报告各相直流增益\n"
        "  --sweep             打印频响采样点\n");
}

[[nodiscard]] bool parse_size(const char* s, std::size_t& out) {
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s, &end, 10);
    if (end == s || *end != '\0') {
        return false;
    }
    out = static_cast<std::size_t>(v);
    return true;
}

[[nodiscard]] bool parse_double(const char* s, double& out) {
    char* end = nullptr;
    const double v = std::strtod(s, &end);
    if (end == s || *end != '\0') {
        return false;
    }
    out = v;
    return true;
}

// "8/1" → (8, 1)
[[nodiscard]] bool parse_ratio(const char* s, std::size_t& l, std::size_t& m) {
    const char* slash = std::strchr(s, '/');
    if (slash == nullptr) {
        return false;
    }
    const std::string left(s, static_cast<std::size_t>(slash - s));
    const std::string right(slash + 1);
    return parse_size(left.c_str(), l) && parse_size(right.c_str(), m);
}

}  // namespace

int main(int argc, char** argv) {
    hrp::core::ConsoleUtf8 console_utf8;  // 让 UTF-8 中文在当前控制台正确显示

    Options opt;
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        auto next = [&](const char*& out) {
            if (i + 1 >= argc) {
                return false;
            }
            out = argv[++i];
            return true;
        };
        const char* v = nullptr;
        if (std::strcmp(a, "--help") == 0) {
            usage();
            return 0;
        } else if (std::strcmp(a, "--taps") == 0 && next(v)) {
            if (!parse_size(v, opt.taps)) { return 2; }
        } else if (std::strcmp(a, "--ripple-db") == 0 && next(v)) {
            if (!parse_double(v, opt.ripple_db)) { return 2; }
        } else if (std::strcmp(a, "--inject-dip") == 0 && next(v)) {
            if (!parse_double(v, opt.inject_dip_db)) { return 2; }
            if (next(v)) { if (!parse_double(v, opt.inject_dip_f)) { return 2; } }
        } else if (std::strcmp(a, "--cutoff") == 0 && next(v)) {
            if (!parse_double(v, opt.cutoff)) { return 2; }
        } else if (std::strcmp(a, "--atten") == 0 && next(v)) {
            if (!parse_double(v, opt.atten)) { return 2; }
        } else if (std::strcmp(a, "--ratio") == 0 && next(v)) {
            if (!parse_ratio(v, opt.ratio_l, opt.ratio_m)) { return 2; }
            opt.ratio_mode = true;
        } else if (std::strcmp(a, "--taps-per-phase") == 0 && next(v)) {
            if (!parse_size(v, opt.taps_per_phase)) { return 2; }
        } else if (std::strcmp(a, "--polyphase") == 0 && next(v)) {
            if (!parse_size(v, opt.phases)) { return 2; }
            opt.polyphase = true;
        } else if (std::strcmp(a, "--sweep") == 0) {
            opt.sweep = true;
        } else {
            std::fprintf(stderr, "未知参数：%s\n", a);
            usage();
            return 2;
        }
    }

    if (opt.cutoff <= 0.0 || opt.cutoff >= 0.5) {
        std::fprintf(stderr, "--cutoff 必须在 (0, 0.5) 内\n");
        return 2;
    }

    std::vector<double> h;
    double cutoff_used = opt.cutoff;
    if (opt.ratio_mode) {
        if (opt.ratio_l == 0 || opt.ratio_m == 0 || opt.taps_per_phase == 0) {
            std::fprintf(stderr, "--ratio 与 --taps-per-phase 必须为正\n");
            return 2;
        }
        h = hrp::dsp::design_for_ratio(opt.ratio_l, opt.ratio_m, opt.taps_per_phase, opt.atten);
        const double in_band = 0.5 / static_cast<double>(opt.ratio_l);
        const double out_band = 0.5 / static_cast<double>(opt.ratio_m);
        cutoff_used = (in_band < out_band ? in_band : out_band);
    } else {
        h = hrp::dsp::design_lowpass(opt.taps, opt.cutoff, opt.atten);
    }
    if (h.empty()) {
        std::fprintf(stderr, "设计失败（参数非法）\n");
        return 2;
    }

    // ---- 判据钩子：故意在通带里注入凹坑（B4 的"有牙"验证）----
    // 做法：把 h 与 3 抽头凹陷 g = [1, -2a·cos(2πf), a²] 卷积，再除以 sum(g) 把直流增益拉回 1。
    // 结果：直流增益仍然通过，通带在 f 处出现凹坑，阻带被**加深**（两侧都利好判据的隔离）。
    if (opt.inject_dip_db != 0.0) {
        const double f = (opt.inject_dip_f >= 0.0) ? opt.inject_dip_f : (0.5 * cutoff_used);
        if (f <= 0.0 || f >= 0.5) {
            std::fprintf(stderr, "--inject-dip 的频率必须在 (0,0.5) 内\n");
            return 2;
        }
        const std::size_t before = h.size();
        h = hrp::dsp::inject_passband_dip(h, opt.inject_dip_db, f);
        std::printf("  ★ 判据钩子  : 已在 %.4f 处注入凹坑 %.2f dB（系数 %zu → %zu）\n", f,
                    opt.inject_dip_db, before, h.size());
    }

    // ---- 设计验收（逻辑在库里：src/dsp/filter_design.cc 的 evaluate_design）----
    // ★ B4 ★：通带验收上界**不再**写死 0.4*cutoff（那会把 20 kHz 附近的真实通带漏在扫描之外），
    // 且 pass 判定**包含通带波纹**。两件缺陷都记在 计划.md §3 的 B4 行。
    const hrp::dsp::DesignReport rep =
        hrp::dsp::evaluate_design(h, cutoff_used, opt.atten, opt.ripple_db);

    std::printf("===== 设计报告 =====\n");
    if (opt.ratio_mode) {
        std::printf("  模式        : 重采样原型  L/M = %zu/%zu，每相 %zu 抽头\n",
                    opt.ratio_l, opt.ratio_m, opt.taps_per_phase);
    } else {
        std::printf("  模式        : 线性相位低通\n");
    }
    std::printf("  抽头数      : %zu\n", h.size());
    std::printf("  截止频率    : %.6f（归一化到采样率）\n", cutoff_used);
    std::printf("  目标衰减    : %.1f dB\n", opt.atten);
    std::printf("  直流增益    : %.17g（应为 1）\n", rep.dc);
    std::printf("  通带验收上界: %.6f   ← ★ B4 修正（不再是 0.4*cutoff）\n", rep.pass_edge);
    std::printf("  通带波纹    : %.6f dB（扫描 0..%.6f；上限 %.3f dB）\n", rep.passband_ripple_db,
                rep.pass_edge, rep.passband_ripple_limit_db);
    if (rep.stopband_reached) {
        std::printf("  过渡带宽度  : %.6f（到 -%.0f dB 处）\n", rep.transition_width, opt.atten);
    } else {
        std::printf("  过渡带宽度  : 未在 0..0.5 内达到 -%.0f dB\n", opt.atten);
    }
    std::printf("  阻带最差点  : %.2f dB @ %.4f\n", rep.worst_stop_db, rep.worst_stop_at);
    std::printf("  群延迟      : %.1f 采样（线性相位）\n", rep.group_delay);
    if (rep.pass) {
        std::printf("  结论        : 满足请求指标\n");
    } else {
        std::printf("  结论        : 未满足（%s）\n", rep.fail_reason.c_str());
    }
    const bool pass = rep.pass;

    if (opt.polyphase) {
        const hrp::dsp::PolyphaseFilter pf =
            hrp::dsp::PolyphaseFilter::from_prototype(h, opt.phases);
        if (pf.empty()) {
            std::printf("  多相分解    : 失败（长度 %zu 不是 %zu 的整数倍）\n", h.size(), opt.phases);
        } else {
            std::printf("  多相分解    : %zu 相 × %zu 抽头（每相连续存放）\n", pf.phases(),
                        pf.taps_per_phase());
            double total = 0.0;
            for (std::size_t p = 0; p < pf.phases(); ++p) {
                const double* ph = pf.phase(p);
                double s = 0.0;
                for (std::size_t k = 0; k < pf.taps_per_phase(); ++k) { s += ph[k]; }
                total += s;
                std::printf("    相 %2zu 直流增益 %.9f\n", p, s);
            }
            std::printf("    合计 %.17g（应为 1）\n", total);
        }
    }

    if (opt.sweep) {
        std::printf("\n===== 频响采样（dB）=====\n");
        for (double f = 0.0; f <= 0.5; f += 0.005) {
            std::printf("  %.4f  %9.2f\n", f, hrp::dsp::response_db(h, f));
        }
    }
    return pass ? 0 : 1;
}
