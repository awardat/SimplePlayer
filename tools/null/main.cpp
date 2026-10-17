// sp-null —— 失真判据工具（对应 音响失真-听感描述规范 §4）
//
// 为什么要有这个工具：本轮排查"听起来像 IMD"的失真时，同一个判据用**手写脚本**做了三遍，
// 三遍都错（读错字节宽度 / 混算 L↔R / 非整数周期导致假杂散），其中一次差点得出
// "数据已损坏"的错误结论。判据必须由程序给出，并且本身有单测。
//
// 两种用法：
//   1) 两路对照（null test）
//        sp-null A.raw B.raw [--raw 32 2 48000] [--skip n] [--frames n] [--top k]
//      逐样值相减，给出残余峰值/RMS/null 深度，以及残余频谱的前 k 个峰（看残余"形状"）。
//
//   2) 单音杂散分析
//        sp-null A.raw --spur 1000 [--probes 1500,2500,7300] [--harmonics 6] ...
//      要求所有分析频率在取样长度内为**整数周期**；否则工具会明确拒绝给结论
//      （非整数周期的泄漏会把干净信号抬成 -68 dBc 的假杂散）。
//
// 输入是**原始 PCM**（正是 SP_DUMP_PCM 转储出来的东西），不是 WAV。
//
// ★ 退出码约定（B1，2026-10-16 加）★
//   0 = PASS   判定通过（null 深度 ≥ 门槛；或该模式未要求判定）
//   1 = FAIL   判定不通过（null 深度不足 / 两路长度不等 / 残余可闻）
//   2 = 用法错误，或**拒绝给结论**（参数无效、spur 非整数周期、基频无能量）
//
// 为什么必须有它：判据工具要能**下结论**。曾经的形态是"打印一个数字然后恒 exit 0" ——
// 实测过两路长度不等也照样打印"完全抵消"并退出 0，于是 M1 的判据 1（null 深度 ≥ 门槛）
// 根本无法自动判定。"打印了结论"和"给出了结论"是两件事。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <hrp/analysis.hpp>
#include <hrp/console.hpp>  // 内部会先包含 windows.h
#include <hrp/utf8_path.hpp>
#include <hrp/wav_reader.hpp>
#include <shellapi.h>  // 必须在 windows.h 之后

namespace {

struct Options {
    std::string path_a;
    std::string path_b;
    unsigned bits = 32;
    unsigned channels = 2;
    double rate = 48000.0;
    std::size_t skip = 0;
    std::size_t frames = 0;  // 0 = 全部
    std::size_t top = 8;
    double spur = 0.0;  // >0 时进入单音杂散模式
    unsigned harmonics = 6;
    std::vector<double> probes;
    int channel = 0;
    bool audibility = false;  // 两路 = (参考信号, 残余) -> 可闻性余量
    double spl = 90.0;        // 0 dBFS 对应声压级
    double masking = 12.0;    // 掩蔽偏移
    // 是否已从 WAV 取过格式（第一个文件决定；第二个必须与之一致）
    bool format_from_wav = false;
    // ---- B1：判定相关 ----
    double null_threshold_db = 100.0;  // null 模式：深度 ≥ 该值才算通过
    bool frames_given = false;         // 是否显式给了 --frames（决定"长度不等"算不算失败）
    bool fail_if_audible = false;      // audibility：显式要求"残余可闻即失败"
};

void usage() {
    std::printf(
        "用法：\n"
        "  sp-null A.raw B.raw [选项]              两路对照（null test，给出判定与退出码）\n"
        "  sp-null A.raw --spur <f0> [选项]        单音杂散分析\n"
        "  sp-null 信号.raw 残余.raw --audibility   可闻性余量（规范 §4.3）\n"
        "\n"
        "选项：\n"
        "  --raw <bits> <ch> <rate>   原始 PCM 参数（默认 32 2 48000；位宽支持 16/24/32）\n"
        "  --skip <frames>            跳过开头（默认 0；用于躲开淡入/半填缓冲）\n"
        "  --frames <n>               分析多少帧（默认全部；显式给出时两路会裁到同一长度）\n"
        "  --channel <n>              分析第几个通道（默认 0）\n"
        "  --top <k>                  null 模式：残余频谱前 k 个峰（默认 8）\n"
        "  --threshold <dB>           null 模式：判定门槛（默认 100；深度 ≥ 该值算通过）\n"
        "  --fail-if-audible          audibility 模式：残余可闻即判失败（默认只报告不判定）\n"
        "  --harmonics <k>            spur 模式：分析到几倍频（默认 6）\n"
        "  --probes a,b,c             spur 模式：额外探测的非谐波频率\n"
        "  --spl <dB>                 audibility：0 dBFS 对应声压级（默认 90）\n"
        "  --masking <dB>             audibility：掩蔽偏移（默认 12）\n"
        "\n"
        "退出码：0 = PASS，1 = FAIL（判定不通过），2 = 用法错误 / 拒绝给结论\n"
        "\n"
        "判据来源：reports/音响失真-听感描述规范.md §4.1（残余/null）、§4.2（电平斜率）、\n"
        "          §4.3（掩蔽余量）。§4.3 为**简化模型**，阈值须本机标定。\n");
}

// 读原始 PCM 的**某一个通道**为 double（-1..1）；
// 若是 .wav 则用 WavReader，**采样率/通道/位深一律从文件本身取**。
//
// 为什么 WAV 不走 --raw：本项目刚因为"用错位宽读转储"做过一次错误分析。
// 既然 WAV 自带格式信息，就不该再让使用者重复声明一遍（声明就可能不符）。
// 两个文件若是不同格式（采样率/通道数不一致），一律拒绝而不是硬比。
[[nodiscard]] bool load_channel(Options& o, const std::string& path, std::vector<double>& out,
                                std::size_t* available_frames, std::string* error) {
    std::string lower = path;
    for (char& c : lower) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    const bool is_wav = lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".wav") == 0;
    if (is_wav) {
        hrp::io::WavReader wav;
        std::string open_error;
        if (!wav.open(path, &open_error)) {
            *error = "打开 WAV 失败：" + open_error;
            return false;
        }
        const hrp::io::WavFormat fmt = wav.format();
        // ★ 第一个文件决定格式 ★（条件必须判"还没有格式"）
        // 原来写成 if (o.format_from_wav)，**条件反了** —— 于是第一个文件永远走 else
        // 分支、格式从未被采用，一直沿用 --raw 的默认（32 位，而源是 16 位）。
        // 后果正是拿 16 位数据当 32 位读：残余 RMS 直接变成 -6 dBFS 的垃圾。
        if (!o.format_from_wav) {
            o.rate = static_cast<double>(fmt.sample_rate);
            o.channels = fmt.channels;
            o.bits = fmt.is_float ? 32u : fmt.bits_per_sample;
        } else if (static_cast<double>(fmt.sample_rate) != o.rate || fmt.channels != o.channels) {
            *error = "两个文件格式不一致：WAV 是 " + std::to_string(fmt.sample_rate) + " Hz / " +
                     std::to_string(fmt.channels) + " 通道，而当前分析格式是 " +
                     std::to_string(static_cast<long>(o.rate)) + " Hz / " +
                     std::to_string(o.channels) + " 通道";
            return false;
        }
        o.format_from_wav = true;
        if (static_cast<unsigned>(o.channel) >= fmt.channels) {
            *error = "WAV 只有 " + std::to_string(fmt.channels) + " 个通道，取不到第 " +
                     std::to_string(o.channel) + " 个";
            return false;
        }
        const std::size_t total = fmt.frame_count;
        *available_frames = total;
        const std::size_t begin = std::min(o.skip, total);
        std::size_t want =
            (o.frames == 0) ? (total - begin) : std::min(o.frames, total - begin);
        if (want == 0) {
            *error = "可用帧数为 0（--skip 太大或文件太小）";
            return false;
        }
        out.assign(want, 0.0);
        hrp::dsp::ChannelBuffer buf(fmt.channels, want);
        if (begin > 0 && !wav.seek_frame(begin)) {
            *error = "WAV 定位到第 " + std::to_string(begin) + " 帧失败";
            return false;
        }
        std::size_t got_total = 0;
        while (got_total < want) {
            const std::size_t got = wav.read_frames(buf, want - got_total);
            if (got == 0) {
                break;
            }
            const double* src = buf.channel(static_cast<unsigned>(o.channel));
            for (std::size_t i = 0; i < got; ++i) {
                out[got_total + i] = src[i];
            }
            got_total += got;
        }
        out.resize(got_total);
        return true;
    }

    // UTF-8 感知打开：非 ASCII 路径（中文/日文素材名）在 ANSI 页下会"打不开"
    std::FILE* f = hrp::core::open_utf8_read(path);
    if (f == nullptr) {
        // ★ 打开失败必须给出**可执行的下一步**，而不是一句"打不开" ★
        // 起因（用户实测）：他先跑了 `sp-null 源.wav out.raw`，而 out.raw **还没产生** ——
        // 转储需要**一次真实播放**（要送到设备上才谈得上"送给设备的字节"）。
        // 原先只报"打不开：.\out.raw"，看不出是"路径写错"还是"根本没转储"。
        *error = "打不开：" + path +
                 "\n  这个文件是**原始 PCM 转储**，需要先由一次真实播放产生：\n"
                 "     $env:SP_DUMP_PCM = \"$PWD\\out.raw\"\n"
                 "     .\\simpleplayer.exe <源文件> --seconds 2      # 必须真的播放（要设备）\n"
                 "     Remove-Item Env:\\SP_DUMP_PCM\n"
                 "  播放结束时后端会自报「内容转储 : <路径>（N 字节；格式 x 位/y ch/z Hz）」，\n"
                 "  照它给的命令行再跑本工具即可（格式会自动取源文件的，不需要 --raw）。";
        return false;
    }
    // ★ 64 位定位（B3 的同类问题：这里先按 64 位读，不再用 32 位 long）★
#if defined(_WIN32)
    _fseeki64(f, 0, SEEK_END);
    const long long size_ll = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
#else
    std::fseek(f, 0, SEEK_END);
    const long long size_ll = static_cast<long long>(std::ftell(f));
    std::fseek(f, 0, SEEK_SET);
#endif
    if (size_ll <= 0) {
        std::fclose(f);
        *error = "空文件：" + path;
        return false;
    }
    const std::size_t size = static_cast<std::size_t>(size_ll);
    const std::size_t bytes_per_sample = o.bits / 8u;
    const std::size_t bytes_per_frame = bytes_per_sample * o.channels;
    // ★ 结构性防线 ★：长度必须能被帧长整除。
    // 本项目曾用错位宽读转储并基于它做分析；不能整除时只能说明格式参数不对，
    // 这时**必须拒绝**而不是"忠实地分析垃圾"。
    if (bytes_per_frame == 0 || (size % bytes_per_frame) != 0u) {
        *error = "文件长度 " + std::to_string(size) + " 不是帧长 " +
                 std::to_string(bytes_per_frame) + " 的整数倍 —— --raw 的位宽/声道数很可能不对";
        std::fclose(f);
        return false;
    }
    const std::size_t total_frames = size / bytes_per_frame;
    *available_frames = total_frames;
    // 原始 PCM 与 WAV 混用时，格式是从 WAV 那边继承过来的 —— 必须说出来。
    // 否则"WAV + 转储"这种比较会在格式不符时静默拿垃圾相比（本项目踩过同类错）。
    if (o.format_from_wav) {
        std::printf("  提示     : %s 是原始 PCM，正按前一个文件的格式（%u 位 / %u 通道 / %.0f Hz）"
                    "解释；若实际不符请显式给 --raw\n",
                    path.c_str(), o.bits, o.channels, o.rate);
    }
    // 位宽歧义自检：把"同样能整除的其它解释"摆到台面上。
    // 长度整除**不足以**保证位宽选对（16 位文件的长度常常也能被 8 整除），
    // 所以要主动暴露歧义，而不是指望使用者猜对。
    if (path == o.path_a) {
        const auto fc =
            hrp::dsp::check_format(size, o.bits, o.channels, o.rate);
        std::printf("  格式自检 : %u 位 / %u 通道 -> %zu 帧（%.3f 秒）", o.bits, o.channels,
                    fc.frames, fc.seconds);
        if (!fc.alternatives.empty()) {
            std::printf("；其它同样整除的解释:");
            for (const auto& alt : fc.alternatives) {
                std::printf(" %u位=%zu帧", alt.first, alt.second);
            }
            std::printf("（若时长与预期不符，先核对 --raw）");
        }
        std::printf("\n");
    }

    const std::size_t begin = std::min(o.skip, total_frames);
    std::size_t want = (o.frames == 0) ? (total_frames - begin) : std::min(o.frames, total_frames - begin);
    if (want == 0) {
        std::fclose(f);
        *error = "可用帧数为 0（--skip 太大或文件太小）";
        return false;
    }
    out.assign(want, 0.0);
    std::vector<std::uint8_t> buf(bytes_per_frame * want);
#if defined(_WIN32)
    _fseeki64(f, static_cast<long long>(begin) * static_cast<long long>(bytes_per_frame), SEEK_SET);
#else
    std::fseek(f, static_cast<long>(begin * bytes_per_frame), SEEK_SET);
#endif
    const std::size_t got = std::fread(buf.data(), 1, buf.size(), f);
    std::fclose(f);
    want = got / bytes_per_frame;
    out.resize(want);
    // 满幅：16 位是 2^15；24 位左对齐进 32 位容器后满幅同样是 2^31（与 32 位一致）
    const double full = (o.bits == 16) ? 32768.0 : 2147483648.0;
    for (std::size_t i = 0; i < want; ++i) {
        const std::uint8_t* p =
            buf.data() + i * bytes_per_frame + static_cast<std::size_t>(o.channel) * bytes_per_sample;
        if (o.bits == 16) {
            std::int16_t v = 0;
            std::memcpy(&v, p, 2);
            out[i] = static_cast<double>(v) / full;
        } else if (o.bits == 24) {
            // ★ 24 位（B1 补）★：小端 3 字节有符号，**左对齐**进 32 位容器（低 8 位为 0）。
            // 以前这里落到 else 分支按 4 字节读 —— 那是静默错读，而本工具存在的意义就是
            // 不靠"读错字节宽度"的结论。用 uint32 组装再转，避免有符号左移的未定义行为。
            const std::uint32_t u = (static_cast<std::uint32_t>(p[2]) << 24) |
                                    (static_cast<std::uint32_t>(p[1]) << 16) |
                                    (static_cast<std::uint32_t>(p[0]) << 8);
            out[i] = static_cast<double>(static_cast<std::int32_t>(u)) / full;
        } else {
            std::int32_t v = 0;
            std::memcpy(&v, p, 4);
            out[i] = static_cast<double>(v) / full;
        }
    }
    return true;
}

int run_null(Options& o) {
    std::string err;
    std::vector<double> a;
    std::vector<double> b;
    std::size_t fa = 0;
    std::size_t fb = 0;
    if (!load_channel(o, o.path_a, a, &fa, &err) || !load_channel(o, o.path_b, b, &fb, &err)) {
        std::fprintf(stderr, "  %s\n", err.c_str());
        return 2;
    }
    const std::size_t n = std::min(a.size(), b.size());
    std::printf("===== sp-null：两路对照 =====\n");
    std::printf("  A : %s（%zu 帧）\n", o.path_a.c_str(), fa);
    std::printf("  B : %s（%zu 帧）\n", o.path_b.c_str(), fb);
    std::printf("  格式 : %u 位 / %u 通道 / %.0f Hz，通道 %d，skip %zu\n", o.bits, o.channels, o.rate,
                o.channel, o.skip);
    const hrp::dsp::Residual r = hrp::dsp::compare(a.data(), b.data(), n);
    std::printf("  比较 : %zu 帧（取较小者）\n", r.frames);
    std::printf("  参考 : RMS %.6f（%.2f dBFS）\n", r.ref_rms,
                20.0 * std::log10(std::max(r.ref_rms, 1e-30)));
    std::printf("  残余 : 峰值 %.9f（%.1f dBFS）在第 %zu 帧，RMS %.3e（%.1f dBFS）\n", r.max_abs,
                20.0 * std::log10(std::max(r.max_abs, 1e-30)), r.max_at, r.rms,
                20.0 * std::log10(std::max(r.rms, 1e-30)));
    std::printf("  null 深度 : %.2f dB%s\n", r.null_depth_db(),
                r.rms <= 0.0 ? "（数值上完全抵消）" : "");
    // 残余频谱：看"形状"以分类残余类型（规范 §4.1 的残余波形表按形状判机制）
    std::vector<double> d(n);
    for (std::size_t i = 0; i < n; ++i) {
        d[i] = a[i] - b[i];
    }
    const auto peaks = hrp::dsp::top_peaks(d, o.rate, o.top);
    if (!peaks.empty()) {
        std::printf("  残余频谱前 %zu 个峰（Hann；用于看形状，定量判据请用整数周期模式）:\n",
                    peaks.size());
        for (const auto& p : peaks) {
            std::printf("      %10.1f Hz  %8.2f dBFS\n", p.freq, p.dbfs);
        }
    }

    // ★ B1 判定 ★
    // 两条独立判据，缺一不可：
    //   ① 结构性：两路**可用帧数**必须一致（除非显式 --frames 裁到同一长度）。
    //      曾实测："长度不等"时残余恰好为 0（短的是长的前缀），于是打印"数值上完全抵消"
    //      并退出 0 —— 这正是"打印了结论但没有结论"的典型。
    //   ② 数值：null 深度 ≥ 门槛。
    bool pass = true;
    std::string reason;
    if (a.size() != b.size() && !o.frames_given) {
        pass = false;
        reason = "两路长度不等（A " + std::to_string(a.size()) + " 帧 vs B " +
                 std::to_string(b.size()) +
                 " 帧）—— 用 --frames 裁到共同长度，或检查转储/素材是否完整";
    } else if (!(r.null_depth_db() >= o.null_threshold_db)) {
        pass = false;
        reason = "null 深度 " + std::to_string(r.null_depth_db()) + " dB < 门槛 " +
                 std::to_string(o.null_threshold_db) + " dB";
    }
    std::printf("  门槛 : null 深度 ≥ %.2f dB（--threshold 可改）\n", o.null_threshold_db);
    std::printf("  判定 : %s\n", pass ? "PASS" : "FAIL");
    if (!pass) {
        std::printf("  原因 : %s\n", reason.c_str());
    }
    return pass ? 0 : 1;
}

// 可闻性余量：A = 参考信号，B = 残余。按 1/3 倍频带给"残余相对掩蔽阈的余量"。
// 规范 §4.3 要求给余量而不是 THD%；§6.2 要求阈值本机标定，所以参数全部可覆盖。
int run_audibility(Options& o) {
    std::string err;
    std::vector<double> sig;
    std::vector<double> res;
    std::size_t fa = 0;
    std::size_t fb = 0;
    if (!load_channel(o, o.path_a, sig, &fa, &err) || !load_channel(o, o.path_b, res, &fb, &err)) {
        std::fprintf(stderr, "  %s\n", err.c_str());
        return 2;
    }
    const std::size_t n = std::min(sig.size(), res.size());
    sig.resize(n);
    res.resize(n);
    std::printf("===== sp-null：可闻性余量（规范 §4.3，简化模型）=====\n");
    std::printf("  参考信号 : %s（%zu 帧）\n", o.path_a.c_str(), fa);
    std::printf("  残余     : %s（%zu 帧）\n", o.path_b.c_str(), fb);
    std::printf("  条件     : 0 dBFS = %.1f dB SPL，掩蔽偏移 %.1f dB，比较 %zu 帧\n", o.spl, o.masking,
                n);
    hrp::dsp::AudibilityConfig cfg;
    cfg.spl_at_full_scale = o.spl;
    cfg.masking_offset_db = o.masking;
    const auto r = hrp::dsp::audibility(sig, res, o.rate, cfg);
    std::printf("  带中心       信号dBFS    残余dBFS      阈值dBFS    余量dB\n");
    for (const auto& b : r.bands) {
        if (b.margin_db < -40.0 && b.signal_db < -80.0) {
            continue;  // 又弱又被掩蔽的带不必刷屏
        }
        std::printf("  %8.0f Hz %10.1f %11.1f %12.1f %9.1f%s\n", b.center_hz, b.signal_db,
                    b.residual_db, b.threshold_db, b.margin_db,
                    b.margin_db > 0.0 ? "  <- 可闻" : "");
    }
    std::printf("  最差带   : %.0f Hz，余量 %.1f dB\n", r.worst_center_hz, r.worst_margin_db);
    std::printf("  结论     : %s\n", r.verdict);
    std::printf("  注意     : 简化模型（Terhardt 听阈 + 同带掩蔽偏移）；阈值须按 §6.2 本机标定。\n");
    // ★ B1 ★：默认**不判定**（模型是简化的、阈值要本机标定，自动判失败会误导）；
    // 只有显式 --fail-if-audible 才把它变成有退出码的判据。
    if (!o.fail_if_audible) {
        std::printf("  判定 : 未判定（这是报告模式；要判定请加 --fail-if-audible）\n");
        return 0;
    }
    const bool audible = r.worst_margin_db > 0.0;
    std::printf("  判定 : %s（最差带 %.0f Hz，余量 %+.1f dB）\n", audible ? "FAIL（残余可闻）" : "PASS",
                r.worst_center_hz, r.worst_margin_db);
    return audible ? 1 : 0;
}

int run_spur(Options& o) {
    std::string err;
    std::vector<double> a;
    std::size_t fa = 0;
    if (!load_channel(o, o.path_a, a, &fa, &err)) {
        std::fprintf(stderr, "  %s\n", err.c_str());
        return 2;
    }
    std::printf("===== sp-null：单音杂散分析 =====\n");
    std::printf("  A : %s（%zu 帧，分析 %zu）\n", o.path_a.c_str(), fa, a.size());
    std::printf("  格式 : %u 位 / %u 通道 / %.0f Hz，通道 %d\n", o.bits, o.channels, o.rate,
                o.channel);
    std::printf("  基频 : %.1f Hz\n", o.spur);
    const auto r = hrp::dsp::spurs(a.data(), a.size(), o.rate, o.spur, o.probes, o.harmonics);
    if (!r.integer_cycle_ok) {
        std::printf("  ✗ 拒绝给结论：有分析频率在当前长度内不是整数周期\n");
        std::printf("    非整数周期的频谱泄漏会把干净信号抬成假杂散（本轮实测过 -68 dBc 的假值）。\n");
        std::printf("    请调整 --frames，使 频率×帧数/采样率 为整数（例如 1 kHz @48k 用 48000 帧）。\n");
        return 2;
    }
    if (r.fundamental <= 0.0) {
        std::printf("  ✗ 基频处没有能量，无法做相对判据\n");
        return 2;
    }
    std::printf("  基频幅度 : %.9f（实数正弦的一半，即幅度 %.6f）\n", r.fundamental,
                2.0 * r.fundamental);
    std::printf("  谐波:\n");
    for (const auto& s : r.harmonics) {
        std::printf("      %10.1f Hz  %9.1f dBc\n", s.freq, s.dbc);
    }
    if (!r.probes.empty()) {
        std::printf("  非谐波探针:\n");
        for (const auto& s : r.probes) {
            std::printf("      %10.1f Hz  %9.1f dBc\n", s.freq, s.dbc);
        }
    }
    std::printf("  最差杂散 : %.1f dBc @ %.1f Hz\n", r.worst_dbc, r.worst_freq);
    // ★ 结构性防线 ★：位宽/声道数疑似选错
    // 本项目曾用错位宽读转储并基于它做分析；那时的现象正是"能量跑到 2 倍频率上"。
    // 这里把那个现象变成一条自动警告，而不是再一次靠人发现。
    const auto hint = hrp::dsp::hint_wrong_width(a.data(), a.size(), o.rate, o.spur);
    if (hint.suspicious) {
        std::printf("  ⚠ 疑似位宽/声道数选错：%.1f Hz 处几乎没有能量（相对最强 %.1f dB），"
                    "而 %.1f Hz 处有（%.1f dB）\n",
                    o.spur, hint.fundamental_dbc, hint.found_hz, hint.found_dbc);
        std::printf("    这种「能量搬到倍频/半频」最常见于用错位宽读数据。"
                    "请核对 --raw <bits> <ch> <rate> 与产生该转储时的设置是否一致。\n");
        std::printf("  判定 : FAIL（疑似位宽/声道数选错，结论不可信）\n");
        return 1;
    }
    std::printf("  结论 : %s\n",
                r.clean(-200.0) ? "≤ -200 dBc（双精度噪声底，数字域无可测杂散）"
                                : "存在高于噪声底的杂散，请按规范 §4.1 分类残余形状");
    std::printf("  判定 : %s\n",
                r.clean(-200.0) ? "PASS（无可测杂散）" : "未判定（报告模式：杂散电平已给出，阈值由使用者定）");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    hrp::core::ConsoleUtf8 console_utf8;
    // Windows 下窄 argv 是按 ANSI 代码页转换的，非 ASCII 文件名会变乱码
    //（本项目在另一个工具上踩过：日文文件名被读成 ? 后直接"打不开"）。
#ifdef _WIN32
    std::vector<std::string> arg_storage;
    std::vector<char*> arg_ptrs;
    {
        int wargc = 0;
        wchar_t** wargv = ::CommandLineToArgvW(::GetCommandLineW(), &wargc);
        if (wargv != nullptr) {
            for (int i = 0; i < wargc; ++i) {
                arg_storage.push_back(hrp::core::wide_to_utf8(wargv[i]));
            }
            ::LocalFree(wargv);
            for (std::string& a : arg_storage) {
                arg_ptrs.push_back(a.data());
            }
            argc = static_cast<int>(arg_ptrs.size());
            argv = arg_ptrs.data();
        }
    }
#endif
    Options o;
    std::vector<std::string> positional;
    auto next = [&](int& i, const char* what) -> std::string {
        if (i + 1 >= argc) {
            std::fprintf(stderr, "  %s 缺少参数\n", what);
            std::exit(2);
        }
        return argv[++i];
    };
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            usage();
            return 0;
        } else if (a == "--raw") {
            o.bits = static_cast<unsigned>(std::strtoul(next(i, "--raw").c_str(), nullptr, 10));
            o.channels = static_cast<unsigned>(std::strtoul(next(i, "--raw").c_str(), nullptr, 10));
            o.rate = std::atof(next(i, "--raw").c_str());
        } else if (a == "--skip") {
            o.skip = static_cast<std::size_t>(std::strtoull(next(i, "--skip").c_str(), nullptr, 10));
        } else if (a == "--frames") {
            o.frames =
                static_cast<std::size_t>(std::strtoull(next(i, "--frames").c_str(), nullptr, 10));
            o.frames_given = true;
        } else if (a == "--threshold") {
            o.null_threshold_db = std::atof(next(i, "--threshold").c_str());
        } else if (a == "--fail-if-audible") {
            o.fail_if_audible = true;
        } else if (a == "--top") {
            o.top = static_cast<std::size_t>(std::strtoul(next(i, "--top").c_str(), nullptr, 10));
        } else if (a == "--channel") {
            o.channel = std::atoi(next(i, "--channel").c_str());
        } else if (a == "--harmonics") {
            o.harmonics =
                static_cast<unsigned>(std::strtoul(next(i, "--harmonics").c_str(), nullptr, 10));
        } else if (a == "--spur") {
            o.spur = std::atof(next(i, "--spur").c_str());
        } else if (a == "--audibility") {
            o.audibility = true;
        } else if (a == "--spl") {
            o.spl = std::atof(next(i, "--spl").c_str());
        } else if (a == "--masking") {
            o.masking = std::atof(next(i, "--masking").c_str());
        } else if (a == "--probes") {
            const std::string list = next(i, "--probes");
            std::size_t pos = 0;
            while (pos <= list.size()) {
                const std::size_t comma = list.find(',', pos);
                const std::string item =
                    list.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                if (!item.empty()) {
                    o.probes.push_back(std::atof(item.c_str()));
                }
                if (comma == std::string::npos) {
                    break;
                }
                pos = comma + 1;
            }
        } else if (!a.empty() && a[0] == '-') {
            std::fprintf(stderr, "  无法识别的参数：%s\n", a.c_str());
            return 2;
        } else {
            positional.push_back(a);
        }
    }
    // ★ 参数校验（B1 顺带）★
    // 这些数字直接参与除/取模：以前 `--raw 0 2 48000` 会在 bytes_per_frame 上整数除零
    // （实测 0xC0000094 崩溃），而崩溃不是"判据给出了结论"。
    if (o.bits != 16 && o.bits != 24 && o.bits != 32) {
        std::fprintf(stderr,
                     "  --raw 的位宽只支持 16 / 24 / 32（给的是 %u）。8 位未实现 —— "
                     "宁可直接拒绝，也不静默按别的宽度读。\n",
                     o.bits);
        return 2;
    }
    if (o.channels == 0 || o.channels > 64) {
        std::fprintf(stderr, "  --raw 的通道数必须在 1..64（给的是 %u）\n", o.channels);
        return 2;
    }
    if (!(o.rate > 0.0) || o.rate > 768000.0) {
        std::fprintf(stderr, "  --raw 的采样率必须在 0..768000 Hz（给的是 %.0f）\n", o.rate);
        return 2;
    }
    if (static_cast<unsigned>(o.channel) >= o.channels) {
        std::fprintf(stderr, "  --channel %d 超出通道数 %u\n", o.channel, o.channels);
        return 2;
    }
    if (positional.empty()) {
        usage();
        return 2;
    }
    o.path_a = positional[0];
    if (o.audibility) {
        if (positional.size() < 2) {
            std::fprintf(stderr, "  可闻性模式需要两个文件：参考信号 与 残余\n");
            return 2;
        }
        o.path_b = positional[1];
        return run_audibility(o);
    }
    if (o.spur > 0.0) {
        return run_spur(o);
    }
    if (positional.size() < 2) {
        std::fprintf(stderr, "  两路对照需要两个文件；单音杂散分析请加 --spur <f0>\n");
        usage();
        return 2;
    }
    o.path_b = positional[1];
    return run_null(o);
}
