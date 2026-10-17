// simpleplayer —— M1：WAV → WASAPI 独占 → 直推（**不做升频**）
//
// 判据与设计条目见 docs/计划.md §1（M1）与 §1.1（M1-a…h）。本文件实现其中：
//   M1-a 重活前置：解析 + 协商 + 首块预读都在播放开始之前
//   M1-b 独占 + 事件驱动 + 大缓冲（--buffer-ms 可调，用于实测取稳定点）
//   M1-c 协商退让必自报（--strict-format 可关掉退让，便于判据 ②）
//   M1-d 格式相关的意外变化 ⇒ 终止报因
//   M1-e 结构化自报（`键 : 值`）+ 节流
//   M1-f 音频线程纪律：**fill 只做内存拷贝**，文件 I/O 放在 tick 里
//        （tick 在 submit 之后调用 —— 此刻设备缓冲已满，I/O 不再威胁它）
//   M1-g 进播放路径前统一格式 + 帧对齐校验
//   M1-h SP_DUMP_PCM 转储（宽字符路径，在 wasapi_pcm.cc 里）
//
// ★ 两条实测得来的硬约束（都曾造成"音频少送一截"）★
//   1. **块的帧数必须是设备缓冲的整数倍**：16384 与设备缓冲 1764 不对齐时，每次跨块都会
//      产生一次部分填充（如 508 帧）；独占模式下按非整块提交会 `GetBuffer` 失败，
//      那些帧就**没送出去**（症状：转储比源少、内容在块边界处错位）。
//      ⇒ 打开设备后立刻 `set_block_frames(buffer_frames × 8)`。
//   2. **`--seconds` 必须按"源侧帧数"判定**，不能交给 renderer 的 max_frames：
//      后者按"提交帧数"累计，而我们为了凑整块会在末尾补零 ⇒ 它会提前满足、
//      源的后段根本没被送出（实测：源 88200 帧只送出 81920）。
//
// 退出码：0 = 播放完成；1 = 失败（格式被拒 / 设备或文件错误）；2 = 用法错误。

#include <hrp/channel_buffer.hpp>
#include <hrp/console.hpp>
#include <hrp/utf8_path.hpp>
#include <hrp/wasapi_pcm.hpp>
#include <hrp/wav_reader.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <shellapi.h>  // 必须在 windows.h 之后

namespace {

struct Options {
    std::string path;
    std::string device_id;
    bool list = false;
    bool json = false;   // --list 的机器可读输出（给 GUI 用）
    bool probe = false;  // 兼容旧命令行；能力探测现在默认就做
    bool dry_run = false;
    bool yes = false;
    bool strict_format = false;
    unsigned buffer_ms = 0;  // 0 = 用 wasapi 层默认（40 ms）
    double seconds = 0.0;    // 0 = 整曲
    unsigned timeout_ms = 2000;
};

// 提交轨迹（诊断用）：固定数组，音频线程里**不分配**。
struct SubmitTrace {
    static constexpr std::size_t kMax = 64;
    std::size_t want[kMax] = {};
    std::size_t got[kMax] = {};
    std::size_t n = 0;
};

void usage() {
    std::printf(
        "用法：\n"
        "  simpleplayer <文件.wav> [选项]      播放（WAV → WASAPI 独占 → 直推，不做升频）\n"
        "  simpleplayer --list                列出渲染端点**与各端点的独占支持格式**\n"
        "  simpleplayer --list --json         同上，机器可读（给 GUI / 脚本用）\n"
        "\n"
        "选项：\n"
        "  --device <id>       指定端点（默认：系统默认渲染端点）\n"
        "  --buffer-ms <n>     独占缓冲时长（默认 40 ms；用于实测缓冲与欠载的关系）\n"
        "  --seconds <n>       只播放 n 秒（按**源侧**帧数判定，便于自动化验证）\n"
        "  --strict-format     **不做位深退让**：设备拒绝请求格式就直接失败（判据 ② 用）\n"
        "  --dry-run           只解析文件并协商格式，不打开设备、不播放\n"
        "  --yes               跳过满幅输出确认（自动化用）\n"
        "  --timeout-ms <n>    等待设备空间的超时（默认 2000）\n"
        "\n"
        "环境变量：\n"
        "  SP_DUMP_PCM=<路径>  把**真正送进设备的字节**转储到该路径（宽字符路径），\n"
        "                      结束后自报写在哪、多少字节；配合 sp-null 可逐字节对照\n"
        "\n"
        "退出码：0 = 播放完成；1 = 失败（格式被拒 / 设备或文件错误）；2 = 用法错误\n");
}

// 播放源：预读一块，fill 从中拷贝；文件 I/O 放在 tick（设备已吃饱）里做。
class WavSource {
public:
    [[nodiscard]] bool open(const std::string& path, std::string* error) {
        if (!reader_.open(path, error)) {
            return false;
        }
        fmt_ = reader_.format();
        if (!fmt_.valid()) {
            if (error != nullptr) {
                *error = "WAV 格式无效（或不是 PCM/float 的常规 WAV）";
            }
            return false;
        }
        if (fmt_.channels == 0 || fmt_.bytes_per_sample() == 0) {
            if (error != nullptr) {
                *error = "WAV 的通道数或位深为 0";
            }
            return false;
        }
        return true;
    }

    [[nodiscard]] const hrp::io::WavFormat& format() const noexcept { return fmt_; }

    // ★ 块大小必须是设备缓冲的整数倍 ★（打开设备后调用；见文件头第 1 条约束）
    void set_block_frames(std::size_t n) {
        if (n == 0) {
            return;
        }
        block_frames_ = n;
        buf_ = hrp::dsp::ChannelBuffer(fmt_.channels, block_frames_);
        frames_ = 0;
        pos_ = 0;
        eof_ = false;
    }

    bool prefetch() {
        if (pos_ < frames_) {
            return true;
        }
        if (eof_) {
            return true;
        }
        if (buf_.capacity() < kMinBlockFrames) {
            buf_ = hrp::dsp::ChannelBuffer(fmt_.channels, kMinBlockFrames);
            block_frames_ = kMinBlockFrames;
        }
        const std::size_t got = reader_.read_frames(buf_, block_frames_);
        if (got == 0) {
            eof_ = true;
        }
        frames_ = got;
        pos_ = 0;
        return true;
    }

    std::size_t take(hrp::dsp::ChannelBuffer& out, std::size_t frames) {
        if (pos_ >= frames_) {
            prefetch();
            if (pos_ >= frames_) {
                return 0;
            }
        }
        const std::size_t avail = frames_ - pos_;
        const std::size_t n = std::min(frames, avail);
        for (unsigned ch = 0; ch < fmt_.channels; ++ch) {
            std::memcpy(out.channel(ch), buf_.channel(ch) + pos_, n * sizeof(double));
        }
        pos_ += n;
        produced_ += n;
        return n;
    }

    [[nodiscard]] std::uint64_t produced() const noexcept { return produced_; }
    [[nodiscard]] bool at_end() const noexcept { return eof_ && pos_ >= frames_; }

    void top_up() {
        if (pos_ < frames_ && (frames_ - pos_) < block_frames_ / 2) {
            prefetch();
        }
    }

private:
    static constexpr std::size_t kMinBlockFrames = 4096;
    hrp::io::WavReader reader_;
    hrp::io::WavFormat fmt_{};
    hrp::dsp::ChannelBuffer buf_;
    std::size_t block_frames_ = kMinBlockFrames;
    std::size_t frames_ = 0;
    std::size_t pos_ = 0;
    bool eof_ = false;
    std::uint64_t produced_ = 0;
    std::string error_;
};

[[nodiscard]] const char* yes_no(bool b) { return b ? "是" : "否"; }

// ---- --list 输出（人读 + JSON）--------------------------------------------
//
// 为什么要有 JSON：GUI 启动时要**读**设备清单与各端点的独占支持格式（SRC 选择界面
// 只显示设备支持的规格）。解析中文文本既脆弱又难维护，所以给一份稳定的机器可读输出。

void print_json_string(const std::string& s) {
    std::putchar('"');
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"':
                std::printf("\\\"");
                break;
            case '\\':
                std::printf("\\\\");
                break;
            case '\n':
                std::printf("\\n");
                break;
            case '\r':
                std::printf("\\r");
                break;
            case '\t':
                std::printf("\\t");
                break;
            default:
                if (c < 0x20u) {
                    std::printf("\\u%04x", static_cast<unsigned>(c));
                } else {
                    std::putchar(ch);  // UTF-8 字节直接输出（JSON 允许）
                }
        }
    }
    std::putchar('"');
}

int do_list(const Options& opt) {
    std::string err;
    const std::vector<hrp::io::AudioEndpointInfo> eps = hrp::io::enumerate_endpoints(&err);
    if (eps.empty()) {
        if (opt.json) {
            std::printf("{\"default_endpoint_id\":\"\",\"endpoints\":[],\"error\":");
            print_json_string(err.empty() ? "没有活动的渲染端点" : err);
            std::printf("}\n");
            return 1;
        }
        std::fprintf(stderr, "  未找到活动的渲染端点");
        if (!err.empty()) {
            std::fprintf(stderr, "：%s", err.c_str());
        }
        std::fprintf(stderr, "\n");
        return 1;
    }
    // 能力探测走**唯一一份**实现（wasapi_pcm 的 probe_endpoint_capabilities）：
    // 一次 COM 会话 + 一个 IAudioClient 把候选格式问完。
    std::vector<hrp::io::EndpointCapabilities> caps;
    caps.reserve(eps.size());
    for (const hrp::io::AudioEndpointInfo& e : eps) {
        caps.push_back(hrp::io::probe_endpoint_capabilities(e.id));
    }

    if (opt.json) {
        std::string default_id;
        for (const hrp::io::AudioEndpointInfo& e : eps) {
            if (e.is_default) {
                default_id = e.id;
            }
        }
        std::printf("{\"default_endpoint_id\":");
        print_json_string(default_id);
        std::printf(",\"endpoints\":[");
        for (std::size_t i = 0; i < eps.size(); ++i) {
            const hrp::io::AudioEndpointInfo& e = eps[i];
            if (i != 0) {
                std::printf(",");
            }
            std::printf("{\"index\":%zu,\"id\":", i);
            print_json_string(e.id);
            std::printf(",\"friendly_name\":");
            print_json_string(e.friendly_name);
            std::printf(",\"is_default\":%s", e.is_default ? "true" : "false");
            std::printf(",\"mix\":{\"channels\":%u,\"rate\":%u,\"bits\":%u,\"is_float\":%s}",
                        e.mix_channels, e.mix_rate, e.mix_bits, e.mix_is_float ? "true" : "false");
            std::printf(",\"exclusive_supported\":[");
            const std::vector<hrp::io::ExclusiveFormat>& fs = caps[i].exclusive_supported;
            for (std::size_t k = 0; k < fs.size(); ++k) {
                const hrp::io::ExclusiveFormat& f = fs[k];
                if (k != 0) {
                    std::printf(",");
                }
                std::printf(
                    "{\"rate\":%u,\"channels\":%u,\"bits\":%u,\"valid_bits\":%u,\"is_float\":%s}",
                    f.rate, f.channels, f.bits, f.valid_bits, f.is_float ? "true" : "false");
            }
            std::printf("]");
            if (!caps[i].probed) {
                std::printf(",\"probe_error\":");
                print_json_string(caps[i].error);
            }
            std::printf("}");
        }
        std::printf("]}\n");
        return 0;
    }

    std::printf("===== 渲染端点（%zu 个）=====\n", eps.size());
    for (std::size_t i = 0; i < eps.size(); ++i) {
        const hrp::io::AudioEndpointInfo& e = eps[i];
        std::printf("  [%zu]%s %s\n", i, e.is_default ? "（默认）" : "",
                    e.friendly_name.empty() ? "(无友好名)" : e.friendly_name.c_str());
        std::printf("      混音格式 : %u ch / %u Hz / %u 位 %s（仅供参考；本播放器只做独占）\n",
                    e.mix_channels, e.mix_rate, e.mix_bits, e.mix_is_float ? "float" : "int");
        if (!caps[i].probed) {
            std::printf("      独占支持 : （探测失败：%s）\n", caps[i].error.c_str());
        } else {
            std::printf("      独占支持 : %s\n",
                        hrp::io::format_exclusive_caps(caps[i].exclusive_supported).c_str());
        }
        std::printf("      端点 ID  : %s\n", e.id.c_str());
    }
    std::printf("  注：只列 PCM 独占格式（含「32 容器 + 24 有效」这种组合）；DSD/DoP 不在本项目范围内。\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    hrp::core::ConsoleUtf8 console_utf8;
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
        } else if (a == "--list") {
            opt.list = true;
        } else if (a == "--json") {
            opt.json = true;
        } else if (a == "--probe") {
            opt.probe = true;  // 兼容旧命令行：探测现在默认就做
        } else if (a == "--dry-run") {
            opt.dry_run = true;
        } else if (a == "--yes" || a == "-y") {
            opt.yes = true;
        } else if (a == "--strict-format") {
            opt.strict_format = true;
        } else if (a == "--device") {
            opt.device_id = next(i, "--device");
        } else if (a == "--buffer-ms") {
            opt.buffer_ms =
                static_cast<unsigned>(std::strtoul(next(i, "--buffer-ms").c_str(), nullptr, 10));
        } else if (a == "--seconds") {
            opt.seconds = std::atof(next(i, "--seconds").c_str());
        } else if (a == "--timeout-ms") {
            opt.timeout_ms =
                static_cast<unsigned>(std::strtoul(next(i, "--timeout-ms").c_str(), nullptr, 10));
        } else if (!a.empty() && a[0] == '-') {
            std::fprintf(stderr, "  无法识别的参数：%s\n", a.c_str());
            return 2;
        } else {
            positional.push_back(a);
        }
    }
    if (opt.list) {
        return do_list(opt);
    }
    if (positional.empty()) {
        usage();
        return 2;
    }
    opt.path = positional[0];
    if (opt.buffer_ms > 1000) {
        std::fprintf(stderr, "  --buffer-ms 不合理（%u；上限 1000）\n", opt.buffer_ms);
        return 2;
    }

    // ---- ① 解析文件（重活前置：M1-a）----
    std::printf("=== SimplePlayer（M1：WAV → WASAPI 独占 → 直推）===\n");
    std::printf("源文件    : %s\n", opt.path.c_str());
    WavSource src;
    std::string err;
    if (!src.open(opt.path, &err)) {
        std::fprintf(stderr, "  打不开或格式不支持：%s\n", err.c_str());
        return 1;
    }
    const hrp::io::WavFormat fmt = src.format();
    std::printf("源格式    : %u Hz / %u ch / %u 位%s（%s）\n", fmt.sample_rate, fmt.channels,
                fmt.bits_per_sample, fmt.is_float ? " float" : "",
                fmt.frame_count_known ? "帧数已知" : "帧数未知（流式）");
    if (fmt.valid_bits != 0 && fmt.valid_bits != fmt.bits_per_sample) {
        std::printf("            : 有效位 %u（容器 %u）\n", fmt.valid_bits, fmt.bits_per_sample);
    }

    // ---- ② 协商格式（M1-c）----
    hrp::io::OutputConfig want;
    want.device_id = opt.device_id;
    want.sample_rate = fmt.sample_rate;
    want.channels = fmt.channels;
    want.bits = fmt.bits_per_sample;
    want.valid_bits = (fmt.valid_bits == fmt.bits_per_sample) ? 0 : fmt.valid_bits;
    want.is_float = false;
    want.buffer_ms = opt.buffer_ms;

    hrp::io::OutputConfig chosen = want;
    std::string note;
    if (opt.strict_format) {
        std::printf("请求格式  : %u Hz / %u ch / %u 位（--strict-format：不做退让）\n",
                    want.sample_rate, want.channels, want.bits);
    } else {
        const hrp::io::ChosenOutput c = hrp::io::choose_output_format(want);
        if (!c.ok) {
            std::fprintf(stderr, "  格式协商失败：%s\n", c.error.c_str());
            std::fprintf(stderr,
                         "  （没有做退让之外的事情：不改采样率、不改通道数、不退回共享模式）\n");
            return 1;
        }
        chosen = c.config;
        note = c.note;
        std::printf("请求格式  : %u Hz / %u ch / %u 位%s\n", want.sample_rate, want.channels,
                    want.bits, want.valid_bits != 0 ? "（32 位容器 + 24 位有效）" : "");
        std::printf("协商结果  : %u Hz / %u ch / %u 位%s%s\n", chosen.sample_rate, chosen.channels,
                    chosen.bits, chosen.valid_bits != 0 ? "（32 位容器 + 24 位有效）" : "",
                    note.empty() ? "   ← 与请求一致" : "");
        if (!note.empty()) {
            std::printf("退让说明  : %s\n", note.c_str());
        }
    }
    const bool bypass = (chosen.sample_rate == fmt.sample_rate) &&
                        (chosen.channels == fmt.channels) &&
                        (chosen.bits == fmt.bits_per_sample) &&
                        (chosen.valid_bits == want.valid_bits) && !chosen.is_float;
    std::printf("是否旁通  : %s（%s）\n", yes_no(bypass),
                bypass ? "未做任何处理：采样率/通道数/位深与源一致"
                       : "位深已按设备能力调整（见退让说明）");

    if (opt.dry_run) {
        std::printf("模式      : --dry-run（不打开设备、不播放）\n");
        std::printf("判定      : PASS（解析与协商完成）\n");
        return 0;
    }

    // ---- ③ 打开设备（重活前置：M1-a）----
    hrp::io::WasapiOutput out;
    if (!out.open(chosen, &err)) {
        std::fprintf(stderr, "  打开输出设备失败：%s\n", err.c_str());
        return 1;
    }
    const hrp::io::OutputConfig& neg = out.negotiated();
    std::printf("设备      : %s（独占模式）\n",
                opt.device_id.empty() ? "系统默认渲染端点" : opt.device_id.c_str());
    std::printf("实际格式  : %u Hz / %u ch / %u 位%s   ← 设备真正接受的\n", neg.sample_rate,
                neg.channels, neg.bits, neg.valid_bits != 0 ? "（32 位容器 + 24 位有效）" : "");
    std::printf("缓冲      : %zu 帧（%.2f ms），设备周期 %.2f ms%s\n", out.buffer_frames(),
                out.buffer_ms(), out.device_period_ms(),
                out.diagnostics().empty() ? "" : ("；" + out.diagnostics()).c_str());
    if (neg.sample_rate != fmt.sample_rate || neg.channels != fmt.channels) {
        std::fprintf(stderr,
                     "  ✗ 设备的实际格式与源不一致（源 %u Hz/%u ch，设备 %u Hz/%u ch）。\n"
                     "    本播放器不做重采样与通道映射：请换一个支持源格式的端点。\n",
                     fmt.sample_rate, fmt.channels, neg.sample_rate, neg.channels);
        return 1;
    }

    // ---- ④ 满幅输出确认（README 第一段）----
    if (!opt.yes) {
        std::printf(
            "\n⚠ 本播放器**默认满幅输出**（gain = 0 dB）：音量请在后端（DAC / 前级 / 功放）调。\n"
            "  独占模式下系统音量是否生效并不确定。\n"
            "  回车继续；输入 n 取消；以后可用 --yes 跳过。\n");
        std::fflush(stdout);
        const int c = std::getchar();
        if (c == 'n' || c == 'N') {
            std::printf("已取消。\n");
            return 1;
        }
    }

    // ---- ⑤ 预读（块大小先与设备缓冲对齐 —— 见文件头第 1 条约束）----
    src.set_block_frames(std::max<std::size_t>(out.buffer_frames() * 8, 4096));
    std::printf("预读块    : %zu 帧（= 设备缓冲 × 8，**必须**是设备缓冲的整数倍）\n",
                out.buffer_frames() * 8);
    if (!src.prefetch()) {
        std::fprintf(stderr, "  预读失败\n");
        return 1;
    }

    // ---- ⑥ 播放 ----
    const std::uint64_t source_limit =
        (opt.seconds > 0.0)
            ? static_cast<std::uint64_t>(opt.seconds * static_cast<double>(neg.sample_rate))
            : 0;
    std::printf("播放      : %s\n", source_limit != 0 ? "限时播放" : "整曲");
    std::fflush(stdout);

    std::uint64_t padded = 0;
    SubmitTrace trace;
    const auto fill = [&src, &trace, &padded, source_limit](hrp::dsp::ChannelBuffer& block,
                                                           std::size_t frames) -> std::size_t {
        // ★ M1-f：这里**只做内存拷贝**（文件 I/O 在 tick 里）★
        std::size_t take_want = frames;
        if (source_limit != 0) {
            const std::uint64_t done = src.produced();
            if (done >= source_limit) {
                return 0;
            }
            take_want = static_cast<std::size_t>(
                std::min<std::uint64_t>(take_want, source_limit - done));
        }
        const std::size_t got = src.take(block, take_want);
        if (trace.n < SubmitTrace::kMax) {
            trace.want[trace.n] = take_want;
            trace.got[trace.n] = got;
            ++trace.n;
        }
        if (got == 0) {
            return 0;
        }
        if (got < frames) {
            for (unsigned ch = 0; ch < src.format().channels; ++ch) {
                std::memset(block.channel(ch) + got, 0, (frames - got) * sizeof(double));
            }
            padded += static_cast<std::uint64_t>(frames - got);
        }
        return frames;
    };
    const auto tick = [&src]() { src.top_up(); };

    hrp::io::AudioRenderer renderer;
    const bool ok = renderer.run(out, fill, 0, opt.timeout_ms, &err, tick);
    const hrp::io::WasapiOutput::Stats& st = out.stats();

    // ---- ⑦ 自报（M1-e）----
    std::printf("\n=== 结果 ===\n");
    std::printf("提交缓冲  : %llu 次（音频 %llu + 静音排空 %llu）\n",
                static_cast<unsigned long long>(st.buffers),
                static_cast<unsigned long long>(st.audio_submits),
                static_cast<unsigned long long>(st.silence_submits));
    std::printf("提交帧数  : %llu（源产出 %llu）\n", static_cast<unsigned long long>(st.frames),
                static_cast<unsigned long long>(src.produced()));
    std::printf("末尾补零  : %llu 帧（凑整块用；逐字节对照时忽略这一段）\n",
                static_cast<unsigned long long>(padded));
    if (st.submit_failures != 0) {
        std::printf("提交失败  : %llu 次（最近错误码 0x%lX）—— 这些帧**没有**送进设备\n",
                    static_cast<unsigned long long>(st.submit_failures), st.last_submit_hr);
    }
    std::printf("等待超时  : %llu 次\n", static_cast<unsigned long long>(st.timeouts));
    std::printf("被唤醒    : %llu 次（其中无空间 %llu 次）\n",
                static_cast<unsigned long long>(st.wakes),
                static_cast<unsigned long long>(st.no_space));
    if (trace.n != 0) {
        std::printf("fill 轨迹 : ");
        const std::size_t show = (trace.n < 12) ? trace.n : 12;
        for (std::size_t i = 0; i < show; ++i) {
            std::printf("(%zu→%zu) ", trace.want[i], trace.got[i]);
        }
        if (trace.n > show) {
            std::printf("…（共 %zu 次）", trace.n);
        }
        std::printf("\n");
    }
    if (!st.dump_path.empty() || !st.dump_error.empty()) {
        if (!st.dump_error.empty()) {
            std::printf("内容转储  : 失败 —— %s\n", st.dump_error.c_str());
        } else {
            std::printf("内容转储  : %s（%llu 字节）\n", st.dump_path.c_str(),
                        static_cast<unsigned long long>(st.dump_bytes));
        }
    } else {
        std::printf("内容转储  : 未要求（设 SP_DUMP_PCM=<路径> 可转储送进设备的字节）\n");
    }
    if (!ok) {
        std::printf("判定      : FAIL（%s）\n", err.c_str());
        return 1;
    }
    const bool reached_limit = (source_limit != 0) && (src.produced() >= source_limit);
    const bool source_done = src.at_end() && (src.produced() > 0);
    const bool complete = (source_limit == 0) ? source_done : (reached_limit || source_done);
    const bool pass = (st.timeouts == 0) && (st.submit_failures == 0) && complete;
    std::printf("结束方式  : %s\n",
                reached_limit ? "达到 --seconds 限制"
                              : (source_done ? "源已播完（比限制短）" : "提前结束（异常）"));
    std::printf("判定      : %s\n", pass ? "PASS（无等待超时、无提交失败、数据已完整送出）"
                                       : "FAIL（见上面的计数）");
    return pass ? 0 : 1;
}
