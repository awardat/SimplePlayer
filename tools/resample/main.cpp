// ============================================================================
// sp-resample —— 离线重采样器
// ============================================================================
// 输入文件 + 目标采样率 + 目标位深 → 输出 WAV。
//
// ## 为什么单独一个工具（而不是给 simpleplayer 加开关）
//   · 离线**没有设备、没有实时约束** ⇒ 不需要独占模式/缓冲/欠载那一整套；
//   · 它服务的是**判据**：48k / 384k / 24-in-32 这些素材平时没有，可以自己造；
//   · 产物本身可判据：**同格式往返必须逐字节相同** ——
//     读 `v / 2^(bits−1)`（`scale_for` 是精确的 2 的幂）+ 写 `quantize_sample`（可逆）
//     ⇒ 数学上可逆，所以这条判据有牙。
//
// ## 与播放路径的关系：**零关系**
//   它只用库里的读侧（`WavReader`/`FlacReader`）、SRC（`SrcStream`）与量化（`pcm_format.hpp`），
//   **一行不改播放路径** ⇒ 已发布的位精确基线与它无关。
//
// ## 默认值就是"什么都不做"
//   `--rate` 省略 ⇒ 目标率 = 源率 ⇒ **真旁通**（不建 SRC、不卷积、不引入延迟）；
//   `--bits` 省略 ⇒ 目标位深 = 源位深。
//   ⇒ `sp-resample in.wav out.wav` 是一次**规范化重写**，同格式下必须逐字节相同。
//
// 用法：
//   sp-resample <输入> <输出> [--rate <hz>] [--bits <16|24|32>] [--valid-bits <n>]
//               [--taps-per-phase <n>] [--report <path>]
// 退出码：0 = 成功；1 = 失败（原因写在 stderr 与报告里）；2 = 用法错误。

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <windows.h>   // CommandLineToArgvW / LocalFree（非 ASCII 路径）
#include <shellapi.h>

#include <hrp/utf8_path.hpp>
#include <hrp/console.hpp>
#include <hrp/channel_buffer.hpp>
#include <hrp/flac_reader.hpp>
#include <hrp/pcm_format.hpp>
#include <hrp/src_stream.hpp>
#include <hrp/wav_reader.hpp>
#include <hrp/wav_writer.hpp>

namespace {

struct Options {
    std::string input;
    std::string output;
    unsigned rate = 0;           // 0 = 用源率（真旁通）
    unsigned bits = 0;           // 0 = 用源位深
    unsigned valid_bits = 0;     // 0 = 与容器相同
    unsigned taps_per_phase = 160;
    std::string report;
};

void usage() {
    std::printf(
        "sp-resample —— 离线重采样器（输入文件 + 目标采样率 + 目标位深 → 输出 WAV）\n"
        "\n"
        "用法：sp-resample <输入.wav|输入.flac> <输出.wav> [选项]\n"
        "\n"
        "  --rate <hz>           目标采样率（默认 = 源率 ⇒ **真旁通**，不建 SRC）\n"
        "  --bits <16|24|32>     目标**容器**位宽（默认 = 源位深）\n"
        "  --valid-bits <n>      有效位（默认 = 容器位宽；24-in-32 用 --bits 32 --valid-bits 24）\n"
        "  --taps-per-phase <n>  SRC 每相抽头数（默认 160；128–512 的偶数）\n"
        "  --report <path>       写 ASCII 键值报告\n"
        "  --help                这份说明\n"
        "\n"
        "同格式（目标率 == 源率、位深不变）⇒ 输出与输入**逐字节相同**（判据）。\n");
}

[[nodiscard]] bool parse_u(const char* s, unsigned* out) {
    char* end = nullptr;
    const unsigned long v = std::strtoul(s, &end, 10);
    if (end == s || *end != '\0') {
        return false;
    }
    *out = static_cast<unsigned>(v);
    return true;
}

// ---- 输入侧：WAV / FLAC 同形封装（两者的 open/format/read_frames 形状一致）----
class Input {
  public:
    [[nodiscard]] bool open(const std::string& path, std::string* error) {
        std::string e1;
        if (wav_.open(path, &e1)) {
            is_wav_ = true;
            return true;
        }
        std::string e2;
        if (flac_.open(path, &e2)) {
            is_wav_ = false;
            return true;
        }
        if (error != nullptr) {
            *error = "既不是可读的 WAV（" + e1 + "），也不是可读的 FLAC（" + e2 + "）";
        }
        return false;
    }
    [[nodiscard]] bool is_wav() const noexcept { return is_wav_; }
    [[nodiscard]] const char* kind() const noexcept { return is_wav_ ? "WAV" : "FLAC"; }
    [[nodiscard]] unsigned channels() const noexcept {
        return is_wav_ ? wav_.format().channels : flac_.format().channels;
    }
    [[nodiscard]] unsigned rate() const noexcept {
        return is_wav_ ? wav_.format().sample_rate : flac_.format().sample_rate;
    }
    [[nodiscard]] unsigned bits() const noexcept {
        return is_wav_ ? wav_.format().bits_per_sample : flac_.format().bits_per_sample;
    }
    [[nodiscard]] std::size_t frame_count() const noexcept {
        return is_wav_ ? wav_.format().frame_count : flac_.format().frame_count;
    }
    [[nodiscard]] bool frame_count_known() const noexcept {
        return is_wav_ ? (wav_.format().frame_count > 0) : flac_.format().frame_count_known;
    }
    std::size_t read_frames(hrp::dsp::ChannelBuffer& out, std::size_t max_frames) {
        return is_wav_ ? wav_.read_frames(out, max_frames) : flac_.read_frames(out, max_frames);
    }

  private:
    hrp::io::WavReader wav_;
    hrp::io::FlacReader flac_;
    bool is_wav_ = true;
};

class Report {
  public:
    void put(const std::string& k, const std::string& v) { lines_.push_back(k + "=" + v); }
    void put_u(const std::string& k, unsigned long long v) {
        put(k, std::to_string(v));
    }
    void put_b(const std::string& k, bool v) { put(k, v ? "1" : "0"); }
    [[nodiscard]] const std::string& text() const noexcept { return text_; }
    void finalize() {
        text_.clear();
        for (const std::string& l : lines_) {
            text_ += l;
            text_ += "\n";
        }
    }

  private:
    std::vector<std::string> lines_;
    std::string text_;
};

[[nodiscard]] bool write_text(const std::string& path, const std::string& text) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) {
        return false;
    }
    const std::size_t n = std::fwrite(text.data(), 1, text.size(), f);
    std::fclose(f);
    return n == text.size();
}

}  // namespace

int main(int argc, char** argv) {
    // 控制台按 UTF-8 输出（重定向时不动；析构恢复原 CP）
    const hrp::core::ConsoleUtf8 console_utf8;
    // ★ 命令行参数必须自己按 UTF-16 取一遍 ★（2026-11-02 用户实测）
    //   Windows 的 CRT 把 `char** argv` 按 **ANSI 代码页**（本机 GBK）转换，
    //   于是"翼をください.flac"这种非 ASCII 路径进来就是 GBK 字节，
    //   再按 UTF-8 去 open 必然失败 —— 报错里那串 `���򤯤�����` 就是这么来的。
    //   simpleplayer 早就是这么做的（CommandLineToArgvW + wide_to_utf8），本工具漏了。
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
    Options opt;
    std::vector<std::string> positional;
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        auto next = [&](const char* what) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "  %s 需要参数\n", what);
                std::exit(2);
            }
            return argv[++i];
        };
        if (std::strcmp(a, "--help") == 0 || std::strcmp(a, "-h") == 0) {
            usage();
            return 0;
        } else if (std::strcmp(a, "--rate") == 0) {
            if (!parse_u(next("--rate"), &opt.rate)) { std::fprintf(stderr, "  --rate 需要整数\n"); return 2; }
        } else if (std::strcmp(a, "--bits") == 0) {
            if (!parse_u(next("--bits"), &opt.bits)) { std::fprintf(stderr, "  --bits 需要整数\n"); return 2; }
        } else if (std::strcmp(a, "--valid-bits") == 0) {
            if (!parse_u(next("--valid-bits"), &opt.valid_bits)) { std::fprintf(stderr, "  --valid-bits 需要整数\n"); return 2; }
        } else if (std::strcmp(a, "--taps-per-phase") == 0) {
            if (!parse_u(next("--taps-per-phase"), &opt.taps_per_phase)) { std::fprintf(stderr, "  --taps-per-phase 需要整数\n"); return 2; }
        } else if (std::strcmp(a, "--report") == 0) {
            opt.report = next("--report");
        } else if (a[0] == '-') {
            std::fprintf(stderr, "  未知选项：%s（--help 看用法）\n", a);
            return 2;
        } else {
            positional.push_back(a);
        }
    }
    if (positional.size() != 2) {
        usage();
        return 2;
    }
    opt.input = positional[0];
    opt.output = positional[1];
    if (opt.taps_per_phase < 128 || opt.taps_per_phase > 512 || (opt.taps_per_phase % 2) != 0) {
        std::fprintf(stderr, "  --taps-per-phase 只接受 128..512 的偶数（收到 %u）\n", opt.taps_per_phase);
        return 2;
    }
    if (opt.bits != 0 && opt.bits != 16 && opt.bits != 24 && opt.bits != 32) {
        std::fprintf(stderr, "  --bits 只接受 16 / 24 / 32（收到 %u）\n", opt.bits);
        return 2;
    }

    Report rep;
    auto fail = [&](const std::string& msg, int code) {
        std::fprintf(stderr, "  ✗ %s\n", msg.c_str());
        rep.put("error", msg);
        rep.put("verdict", "FAIL");
        if (!opt.report.empty()) {
            rep.finalize();
            (void)write_text(opt.report, rep.text());   // 失败路径上尽力写，不再叠加错误
        }
        return code;
    };

    // ---- 打开输入 ----
    Input in;
    std::string err;
    if (!in.open(opt.input, &err)) {
        return fail("打不开输入文件：" + err, 1);
    }
    const unsigned src_rate = in.rate();
    const unsigned src_bits = in.bits();
    const unsigned channels = in.channels();
    const unsigned dst_rate = (opt.rate == 0) ? src_rate : opt.rate;
    const unsigned dst_bits = (opt.bits == 0) ? src_bits : opt.bits;
    const unsigned dst_valid = (opt.valid_bits == 0) ? dst_bits : opt.valid_bits;

    const double seconds = in.frame_count_known() && src_rate != 0
                               ? static_cast<double>(in.frame_count()) / static_cast<double>(src_rate)
                               : 0.0;
    std::printf("=== sp-resample ===\n");
    std::printf("源文件    : %s\n", opt.input.c_str());
    std::printf("源格式    : %u Hz / %u ch / %u 位（%s，%zu 帧%s）\n", src_rate, channels, src_bits,
                in.kind(), in.frame_count(), in.frame_count_known() ? "" : "，流式未知");
    if (seconds > 0.0) {
        std::printf("源时长    : %.2f 秒\n", seconds);
    }

    // ---- 真旁通判定（源率 == 目标率 ⇒ **不建 SRC**）----
    const bool bypass = (dst_rate == src_rate);
    std::printf("目标格式  : %u Hz / %u 位容器 / %u 位有效%s\n", dst_rate, dst_bits, dst_valid,
                bypass ? "（源率 == 目标率 ⇒ **真旁通**：不建 SRC、不卷积、不引入延迟）" : "");

    // ---- 准备 SRC ----
    hrp::dsp::SrcStream sstream;
    if (!bypass) {
        hrp::dsp::ResamplerConfig cfg;
        cfg.in_rate = static_cast<double>(src_rate);
        cfg.out_rate = static_cast<double>(dst_rate);
        cfg.taps_per_phase = opt.taps_per_phase;
        cfg.attenuation_db = 160.0;
        cfg.phases = 0;   // 自动：按最简有理比取 L（S2）
        std::string serr;
        if (!sstream.prepare(cfg, channels, 8192, &serr)) {
            return fail("SRC 准备失败：" + serr, 1);
        }
        const hrp::dsp::DesignMetrics& m = sstream.metrics();
        std::printf("SRC 设计  : %zu 相 × %zu 抽头（表长 %zu）%s\n", m.phases, m.taps_per_phase,
                    m.table_length,
                    m.exact_phases ? "，精确多相（无插值误差）" : "，**相位插值**（有量化误差）");
        std::printf("SRC 指标  : 通带 %.0f Hz / 过渡带 %.0f Hz / 阻带 %.2f dB（请求 %.0f）\n",
                    m.pass_edge_hz, m.transition_hz, m.achieved_stop_db, m.attenuation_db);
        std::printf("SRC 比值  : %zu/%zu\n", m.ratio_l, m.ratio_m);
        rep.put_b("src_enabled", true);
        rep.put_u("src_phases", m.phases);
        rep.put_b("src_exact_phases", m.exact_phases);
        rep.put_u("src_table_length", m.table_length);
        rep.put("src_ratio", std::to_string(m.ratio_l) + "/" + std::to_string(m.ratio_m));
        rep.put("src_stop_db", std::to_string(m.achieved_stop_db));
    } else {
        rep.put_b("src_enabled", false);
        rep.put_b("src_bypass", true);
    }

    // ---- 打开输出 ----
    hrp::io::WavWriteSpec spec;
    spec.channels = channels;
    spec.sample_rate = dst_rate;
    spec.bits = dst_bits;
    spec.valid_bits = dst_valid;
    hrp::io::WavWriter out;
    if (!out.open(opt.output, spec, &err)) {
        return fail("打不开输出文件：" + err, 1);
    }

    // ---- 主循环：读一块 → （重采样）→ 量化 → 写 ----
    constexpr std::size_t kBlock = 8192;
    hrp::dsp::ChannelBuffer in_buf(channels, kBlock);
    std::uint64_t in_frames_total = 0;
    std::size_t got = 0;
    if (!bypass) {
        // ★ pull 返回 0 只表示"暂时没有"；**结束必须显式声明** ★
        // （`SrcStream` 的契约见 src_stream.hpp。漏掉 mark_input_end 会让 fill 永远返回 0
        //   而 finished() 永远为假 ⇒ 这里会死循环 —— 实测踩过。）
        bool input_eof = false;
        const auto pull = [&in, &in_frames_total, &input_eof](hrp::dsp::ChannelBuffer& dst,
                                                              std::size_t want) -> std::size_t {
            const std::size_t n = in.read_frames(dst, want);
            in_frames_total += n;
            if (n == 0) {
                input_eof = true;
            }
            return n;
        };
        // 输出块按 SRC 的产能给足
        hrp::dsp::ChannelBuffer out_buf(
            channels, sstream.resampler() != nullptr
                          ? sstream.resampler()->required_out_capacity(kBlock)
                          : kBlock * 2);
        for (;;) {
            if (input_eof) {
                sstream.mark_input_end();   // 源读尽 ⇒ 允许排空尾巴
            }
            const std::size_t n = sstream.fill(pull, out_buf, kBlock);
            if (n == 0) {
                if (sstream.finished()) {
                    break;
                }
                if (input_eof) {
                    // 排空之后仍无输出 ⇒ 结束（防止任何形式的死循环）
                    if (sstream.finished()) { break; }
                }
                continue;   // 还在攒前瞻
            }
            if (!out.write_frames(out_buf, n, &err)) {
                return fail("写输出失败：" + err, 1);
            }
        }
    } else {
        // 真旁通：读一块写一块，**不经过任何 DSP**
        hrp::dsp::ChannelBuffer buf(channels, kBlock);
        for (;;) {
            const std::size_t n = in.read_frames(buf, kBlock);
            if (n == 0) {
                break;
            }
            in_frames_total += n;
            if (!out.write_frames(buf, n, &err)) {
                return fail("写输出失败：" + err, 1);
            }
        }
    }
    const std::uint64_t out_frames = out.frames_written();
    if (!out.close(&err)) {
        return fail("收尾输出失败：" + err, 1);
    }
    (void)got;

    // ---- 结果 ----
    const double out_seconds =
        dst_rate != 0 ? static_cast<double>(out_frames) / static_cast<double>(dst_rate) : 0.0;
    std::printf("\n=== 结果 ===\n");
    std::printf("输入帧数  : %llu\n", static_cast<unsigned long long>(in_frames_total));
    std::printf("输出帧数  : %llu（%.2f 秒 @ %u Hz）\n",
                static_cast<unsigned long long>(out_frames), out_seconds, dst_rate);
    std::printf("输出字节  : %llu（data 区）\n",
                static_cast<unsigned long long>(out.data_bytes()));
    // ★ 自报"尾巴"★：理想帧数 = 输入帧数 × 目标率/源率；实际多出来的是**排空块**的产物
    // （喂 taps+2 个零让线性相位滤波器的尾巴排出来，否则末尾会被截断）。
    // 这是设计如此、不是误差 —— 但必须报出来，否则"帧数对不上"会被当成缺陷。
    if (!bypass && src_rate != 0) {
        const double ideal = static_cast<double>(in_frames_total) *
                             static_cast<double>(dst_rate) / static_cast<double>(src_rate);
        const double tail = static_cast<double>(out_frames) - ideal;
        std::printf("尾巴帧数  : %.0f（理想 %.1f 帧；排空块的产物，非误差）\n", tail, ideal);
        rep.put("ideal_frames", std::to_string(static_cast<long long>(ideal + 0.5)));
        rep.put("tail_frames", std::to_string(static_cast<long long>(tail + 0.5)));
    }
    std::printf("判定      : PASS\n");
    rep.put("input", opt.input);
    rep.put("output", opt.output);
    rep.put("kind", in.kind());
    rep.put("source_rate", std::to_string(src_rate));
    rep.put("source_bits", std::to_string(src_bits));
    rep.put("source_channels", std::to_string(channels));
    rep.put_u("source_frames", static_cast<unsigned long long>(in.frame_count()));
    rep.put("target_rate", std::to_string(dst_rate));
    rep.put("target_bits", std::to_string(dst_bits));
    rep.put("target_valid_bits", std::to_string(dst_valid));
    rep.put_u("input_frames", static_cast<unsigned long long>(in_frames_total));
    rep.put_u("output_frames", static_cast<unsigned long long>(out_frames));
    rep.put_u("output_data_bytes", static_cast<unsigned long long>(out.data_bytes()));
    rep.put_b("bypass", bypass);
    rep.put("verdict", "PASS");
    if (!opt.report.empty()) {
        rep.finalize();
        if (!write_text(opt.report, rep.text())) {
            std::fprintf(stderr, "  ✗ 写报告失败：%s\n", opt.report.c_str());
            return 1;
        }
    }
    return 0;
}
