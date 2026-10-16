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

    // ---- 实测 ----
    double dc = 0.0;
    for (const double x : h) { dc += x; }

    // 通带波纹：0 .. 0.4*cutoff（远离过渡带）
    double ripple = 0.0;
    const double pass_edge = 0.4 * cutoff_used;
    for (double f = 0.0; f <= pass_edge + 1e-12; f += pass_edge / 64.0 + 1e-9) {
        const double db = hrp::dsp::response_db(h, f);
        if (std::abs(db) > ripple) { ripple = std::abs(db); }
    }

    // 过渡带终点：从 cutoff 起扫到首次低于 -atten 的位置
    double stop_start = 0.0;
    bool found_stop = false;
    const double step = 1.0 / (static_cast<double>(h.size()) * 4.0);
    for (double f = cutoff_used; f < 0.5; f += step) {
        if (hrp::dsp::response_db(h, f) <= -opt.atten) { stop_start = f; found_stop = true; break; }
    }

    // 阻带最差点：从过渡带终点（或 1.5*cutoff）到 0.5
    const double scan_from = found_stop ? stop_start : (1.5 * cutoff_used);
    double worst_stop = -1000.0;
    double worst_at = 0.0;
    for (double f = scan_from; f <= 0.5; f += (0.5 - scan_from) / 2000.0) {
        const double db = hrp::dsp::response_db(h, f);
        if (db > worst_stop) { worst_stop = db; worst_at = f; }
    }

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
    std::printf("  直流增益    : %.17g（应为 1）\n", dc);
    std::printf("  通带波纹    : %.6f dB（0..%.4f）\n", ripple, pass_edge);
    if (found_stop) {
        std::printf("  过渡带宽度  : %.6f（到 -%.0f dB 处）\n", stop_start - cutoff_used, opt.atten);
    } else {
        std::printf("  过渡带宽度  : 未在 0..0.5 内达到 -%.0f dB\n", opt.atten);
    }
    std::printf("  阻带最差点  : %.2f dB @ %.4f\n", worst_stop, worst_at);
    std::printf("  群延迟      : %.1f 采样（线性相位）\n",
                static_cast<double>(h.size() - 1) / 2.0);
    const bool pass = (std::abs(dc - 1.0) < 1e-9) && (worst_stop <= -opt.atten);
    std::printf("  结论        : %s\n", pass ? "满足请求指标" : "未满足（见上）");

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
