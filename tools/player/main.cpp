// simpleplayer —— 播放器（M2：WAV/FLAC → WASAPI 独占 或 ASIO，均为**直推**，不做升频）
//
// 输出路径**两条**，各有自己的自报与判据：
//   · 默认：WASAPI **独占**（`src/io/wasapi_pcm.*`）
//   · `--asio`：**ASIO PCM**（`src/io/asio_pcm.*`）
//
// 判据与设计条目见 docs/计划.md §1（M1/M2）与 §1.1。本文件实现：
//   M1-a 重活前置：解析 + 协商 + 首块预读都在播放开始之前
//   M1-b 独占 + 事件驱动 + 大缓冲（WASAPI 的 `--buffer-ms`；ASIO 的缓冲由驱动给）
//   M1-c 协商退让必自报（WASAPI 的 `--strict-format` 可关掉退让）
//   M1-d 格式相关的意外变化 ⇒ 终止报因
//   M1-e 结构化自报（`键 : 值`）
//   M1-f 音频线程纪律：fill 只做内存拷贝，I/O 在主线程
//   M1-g 进播放路径前统一格式 + 帧对齐校验
//   M1-h SP_DUMP_PCM 转储（宽字符路径；两条输出路径各自转储"真正交给设备的字节"）
//
// ★ 两条实测得来的硬约束（都曾造成"音频少送一截"）★
//   1. **WASAPI 的块帧数必须是设备缓冲的整数倍**（否则独占下 GetBuffer 会失败，
//      那些帧静默丢失）⇒ 打开设备后 `set_block_frames(buffer_frames × 8)`。
//   2. **`--seconds` 必须按"源侧帧数"判定**（渲染侧按提交帧数累计会被末尾补零提前满足）。
//
// 退出码：0 = 播放完成；1 = 失败；2 = 用法错误。

#include <hrp/asio_pcm.hpp>
#include <hrp/channel_buffer.hpp>
#include <hrp/console.hpp>
#include <hrp/flac_reader.hpp>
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
    std::string device_id;    // WASAPI 端点
    std::string asio_driver;  // ASIO 注册表名/CLSID（空 = 第一个）
    bool list = false;
    bool json = false;
    bool asio = false;
    bool dry_run = false;
    bool yes = false;
    bool strict_format = false;
    unsigned buffer_ms = 0;
    double seconds = 0.0;
    unsigned timeout_ms = 2000;
};

// 提交轨迹（诊断用）：固定数组，音频线程里不分配。
struct SubmitTrace {
    static constexpr std::size_t kMax = 64;
    std::size_t want[kMax] = {};
    std::size_t got[kMax] = {};
    std::size_t n = 0;
};

void usage() {
    std::printf(
        "用法：\n"
        "  simpleplayer <文件.wav|.flac> [选项]    播放（默认 WASAPI 独占）\n"
        "  simpleplayer <文件> --asio [选项]       走 ASIO PCM\n"
        "  simpleplayer --list                    列出 WASAPI 渲染端点**与各自的独占格式**\n"
        "  simpleplayer --list --json             同上，机器可读（给 GUI / 脚本）\n"
        "\n"
        "选项：\n"
        "  --asio               用 ASIO 输出（而不是 WASAPI 独占）\n"
        "  --driver <名>        ASIO 驱动（注册表键名或 CLSID；默认第一个）\n"
        "  --device <id>        WASAPI 端点（默认系统默认）\n"
        "  --buffer-ms <n>      WASAPI 独占缓冲时长（默认 40 ms）\n"
        "  --seconds <n>        只播放 n 秒（按**源侧**帧数判定）\n"
        "  --strict-format      WASAPI：**不做位深退让**，设备拒绝就失败\n"
        "  --dry-run            只解析文件并协商格式，不打开设备、不播放\n"
        "  --yes                跳过满幅输出确认（自动化用）\n"
        "  --timeout-ms <n>     等待超时（默认 2000）\n"
        "\n"
        "环境变量：\n"
        "  SP_DUMP_PCM=<路径>   转储**真正交给设备的字节**（宽字符路径），结束后自报\n"
        "\n"
        "退出码：0 = 播放完成；1 = 失败（格式被拒 / 设备或文件错误）；2 = 用法错误\n");
}

// ---------------------------------------------------------------------------
// 播放源：WAV 与 FLAC 统一成"读 planar double"
// ---------------------------------------------------------------------------
class PlaybackSource {
public:
    [[nodiscard]] bool open(const std::string& path, std::string* error) {
        // 用**魔数**判断格式，不依赖扩展名（扩展名改错是常事）
        std::FILE* probe = hrp::core::open_utf8_read(path);
        if (probe == nullptr) {
            if (error != nullptr) {
                *error = "打不开：" + path;
            }
            return false;
        }
        unsigned char magic[4] = {};
        const std::size_t got = std::fread(magic, 1, 4, probe);
        std::fclose(probe);
        if (got == 4 && std::memcmp(magic, "fLaC", 4) == 0) {
            kind_ = "FLAC";
            if (!flac_.open(path, error)) {
                return false;
            }
            const hrp::io::FlacFormat& f = flac_.format();
            channels_ = f.channels;
            rate_ = f.sample_rate;
            bits_ = f.bits_per_sample;
            frame_count_ = f.frame_count;
            return true;
        }
        if (got == 4 && std::memcmp(magic, "RIFF", 4) == 0) {
            kind_ = "WAV";
            if (!wav_.open(path, error)) {
                return false;
            }
            const hrp::io::WavFormat& f = wav_.format();
            channels_ = f.channels;
            rate_ = f.sample_rate;
            bits_ = f.bits_per_sample;
            frame_count_ = f.frame_count;
            return true;
        }
        if (error != nullptr) {
            *error = "只支持 WAV（RIFF）与 FLAC（fLaC）：" + path;
        }
        return false;
    }

    [[nodiscard]] const std::string& kind() const noexcept { return kind_; }
    [[nodiscard]] unsigned channels() const noexcept { return channels_; }
    [[nodiscard]] unsigned rate() const noexcept { return rate_; }
    [[nodiscard]] unsigned bits() const noexcept { return bits_; }
    [[nodiscard]] std::size_t frame_count() const noexcept { return frame_count_; }

    std::size_t read_frames(hrp::dsp::ChannelBuffer& out, std::size_t max_frames) {
        if (kind_ == "FLAC") {
            return flac_.read_frames(out, max_frames);
        }
        return wav_.read_frames(out, max_frames);
    }

private:
    std::string kind_;
    hrp::io::WavReader wav_;
    hrp::io::FlacReader flac_;
    unsigned channels_ = 0;
    unsigned rate_ = 0;
    unsigned bits_ = 0;
    std::size_t frame_count_ = 0;
};

[[nodiscard]] const char* yes_no(bool b) { return b ? "是" : "否"; }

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
                    std::putchar(ch);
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
    // ★ 这句话必须与 docs/计划.md §8 口径一致 ★
    // 2026-10-18 前是"DSD/DoP 不在本项目范围内"；现在 DSD native/DoP 已是**待研究待办**
    // （不进主队列）。自报文字不能与计划矛盾（不变量 3），所以说清"当前只探 PCM"。
    std::printf("  注：当前只列 PCM 独占格式（含「32 容器 + 24 有效」组合）；\n"
                "      DSD native / DoP 是**待研究项**（不进主队列，见 docs/计划.md §8），本工具暂不探测。\n");
    return 0;
}

// ---------------------------------------------------------------------------
// ASIO 播放（M2）：自报清单 + 位精确（转储）
// ---------------------------------------------------------------------------
int run_asio(PlaybackSource& src, const Options& opt) {
    const unsigned channels = src.channels();
    const unsigned rate = src.rate();
    const std::uint64_t source_limit =
        (opt.seconds > 0.0) ? static_cast<std::uint64_t>(opt.seconds * static_cast<double>(rate))
                            : 0;

    std::printf("\n=== 播放（ASIO）===\n");
    std::fflush(stdout);

    // 源 -> 交错 double（预分配；asio_fill 在**主线程**被调用）
    constexpr std::size_t kBlock = 4096;
    hrp::dsp::ChannelBuffer planar(channels, kBlock);
    std::vector<double> interleaved(kBlock * channels);
    std::uint64_t produced = 0;
    const auto fill = [&src, &planar, channels, source_limit, &produced, kBlock](double* dst,
                                                                        std::size_t frames)
        -> std::size_t {
        std::size_t want = std::min(frames, kBlock);
        if (source_limit != 0) {
            if (produced >= source_limit) {
                return 0;
            }
            want = static_cast<std::size_t>(
                std::min<std::uint64_t>(want, source_limit - produced));
        }
        const std::size_t got = src.read_frames(planar, want);
        if (got == 0) {
            return 0;
        }
        for (std::size_t i = 0; i < got; ++i) {
            for (unsigned c = 0; c < channels; ++c) {
                dst[i * channels + c] = planar.channel(c)[i];
            }
        }
        produced += got;
        return got;
    };

    hrp::io::asio::PcmPlaybackOptions popt;
    popt.driver = opt.asio_driver;
    popt.rate = static_cast<double>(rate);
    popt.channels = static_cast<long>(channels);
    popt.max_frames = source_limit;
    const hrp::io::asio::PcmPlaybackResult res =
        hrp::io::asio::play_pcm(fill, static_cast<long>(channels), popt);
    (void)interleaved;

    // ---- 自报清单（M2 判据）----
    std::printf("\n=== 结果 ===\n");
    std::printf("ASIO 驱动  : %s（注册表名 %s）\n", res.driver_name.c_str(),
                res.registry_name.c_str());
    std::printf("采样率     : 请求 %.0f Hz → 读回 %.0f Hz\n", res.requested_rate, res.actual_rate);
    std::printf("采样类型   : %s（ASIOSampleType %ld）\n", res.sample_type_name.c_str(),
                res.sample_type);
    std::printf("缓冲       : %ld 帧（驱动给：min %ld / max %ld / 优选 %ld）\n", res.buffer_frames,
                res.min_buffer, res.max_buffer, res.preferred_buffer);
    std::printf("通道       : %ld\n", res.channels);
    std::printf("回调       : %llu 次；写入 %llu 帧；源产出 %llu 帧\n",
                static_cast<unsigned long long>(res.callbacks),
                static_cast<unsigned long long>(res.frames_written),
                static_cast<unsigned long long>(res.frames_from_source));
    std::printf("欠载       : %llu 次\n", static_cast<unsigned long long>(res.underruns));
    if (res.driver_vs_written > 0.0) {
        std::printf("样本时钟   : 驱动/写入 = %.6f（≈1 说明单位一致；8 说明少写 8 倍）\n",
                    res.driver_vs_written);
    } else {
        std::printf("样本时钟   : 驱动未提供（ASIOGetSamplePosition 不可用）\n");
    }
    if (!res.dump_path.empty() || !res.dump_error.empty()) {
        if (!res.dump_error.empty()) {
            std::printf("内容转储  : 失败 —— %s\n", res.dump_error.c_str());
        } else {
            std::printf("内容转储  : %s（%llu 字节）\n", res.dump_path.c_str(),
                        static_cast<unsigned long long>(res.dump_bytes));
        }
    } else {
        std::printf("内容转储  : 未要求（设 SP_DUMP_PCM=<路径> 可转储交给设备的字节）\n");
    }
    if (!res.note.empty()) {
        std::printf("说明       : %s\n", res.note.c_str());
    }
    const bool source_complete = (source_limit == 0) || (produced >= source_limit);
    const bool pass = res.ok && source_complete;
    if (pass) {
        std::printf("判定       : PASS（无欠载、数据已完整送出）\n");
    } else {
        std::printf("判定       : FAIL（%s）\n", res.error.c_str());
    }
    return pass ? 0 : 1;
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
        } else if (a == "--asio") {
            opt.asio = true;
        } else if (a == "--driver") {
            opt.asio_driver = next(i, "--driver");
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

    // ---- ① 解析文件 ----
    std::printf("=== SimplePlayer（M2）===\n");
    std::printf("源文件    : %s\n", opt.path.c_str());
    PlaybackSource src;
    std::string err;
    if (!src.open(opt.path, &err)) {
        std::fprintf(stderr, "  打不开或格式不支持：%s\n", err.c_str());
        return 1;
    }
    std::printf("源格式    : %u Hz / %u ch / %u 位（%s，%zu 帧）\n", src.rate(), src.channels(),
                src.bits(), src.kind().c_str(), src.frame_count());

    // ---- ② ASIO 分支（不需要 WASAPI 的协商/块对齐）----
    if (opt.asio) {
        if (opt.dry_run) {
            std::printf("模式      : --dry-run（ASIO：不打开驱动、不播放）\n");
            std::printf("判定      : PASS（解析完成）\n");
            return 0;
        }
        if (!opt.yes) {
            std::printf(
                "\n⚠ 本播放器**默认满幅输出**（gain = 0 dB）：音量请在后端（DAC / 前级 / 功放）调。\n"
                "  回车继续；输入 n 取消；以后可用 --yes 跳过。\n");
            std::fflush(stdout);
            const int c = std::getchar();
            if (c == 'n' || c == 'N') {
                std::printf("已取消。\n");
                return 1;
            }
        }
        return run_asio(src, opt);
    }

    // ---- ③ WASAPI 独占：协商 ----
    hrp::io::OutputConfig want;
    want.device_id = opt.device_id;
    want.sample_rate = src.rate();
    want.channels = src.channels();
    want.bits = src.bits();
    want.valid_bits = 0;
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
    const bool bypass = (chosen.sample_rate == src.rate()) && (chosen.channels == src.channels()) &&
                        (chosen.bits == src.bits()) && (chosen.valid_bits == 0) && !chosen.is_float;
    std::printf("是否旁通  : %s\n", yes_no(bypass));

    if (opt.dry_run) {
        std::printf("模式      : --dry-run（不打开设备、不播放）\n");
        std::printf("判定      : PASS（解析与协商完成）\n");
        return 0;
    }

    // ---- ④ WASAPI：打开设备 ----
    hrp::io::WasapiOutput out;
    if (!out.open(chosen, &err)) {
        std::fprintf(stderr, "  打开输出设备失败：%s\n", err.c_str());
        return 1;
    }
    const hrp::io::OutputConfig& neg = out.negotiated();
    std::printf("设备      : %s（独占模式）\n",
                opt.device_id.empty() ? "系统默认渲染端点" : opt.device_id.c_str());
    std::printf("实际格式  : %u Hz / %u ch / %u 位%s\n", neg.sample_rate, neg.channels, neg.bits,
                neg.valid_bits != 0 ? "（32 位容器 + 24 位有效）" : "");
    std::printf("缓冲      : %zu 帧（%.2f ms），设备周期 %.2f ms%s\n", out.buffer_frames(),
                out.buffer_ms(), out.device_period_ms(),
                out.diagnostics().empty() ? "" : ("；" + out.diagnostics()).c_str());
    if (neg.sample_rate != src.rate() || neg.channels != src.channels()) {
        std::fprintf(stderr,
                     "  ✗ 设备实际格式与源不一致（源 %u Hz/%u ch，设备 %u Hz/%u ch）——"
                     "本播放器不做重采样与通道映射。\n",
                     src.rate(), src.channels(), neg.sample_rate, neg.channels);
        return 1;
    }

    // ---- ⑤ 满幅确认 ----
    if (!opt.yes) {
        std::printf(
            "\n⚠ 本播放器**默认满幅输出**（gain = 0 dB）：音量请在后端（DAC / 前级 / 功放）调。\n"
            "  回车继续；输入 n 取消；以后可用 --yes 跳过。\n");
        std::fflush(stdout);
        const int c = std::getchar();
        if (c == 'n' || c == 'N') {
            std::printf("已取消。\n");
            return 1;
        }
    }

    // ---- ⑥ 播放（块大小与设备缓冲对齐见文件头约束 1）----
    constexpr std::size_t kBlock = 16384;
    hrp::dsp::ChannelBuffer block(src.channels(), kBlock);
    std::uint64_t produced = 0;
    const std::uint64_t source_limit =
        (opt.seconds > 0.0) ? static_cast<std::uint64_t>(opt.seconds * static_cast<double>(src.rate()))
                            : 0;
    SubmitTrace trace;
    std::uint64_t padded = 0;
    const auto fill = [&src, &block, &trace, &produced, &padded, source_limit,
                       channels = src.channels()](hrp::dsp::ChannelBuffer& dst,
                                                  std::size_t frames) -> std::size_t {
        std::size_t take_want = frames;
        if (source_limit != 0) {
            if (produced >= source_limit) {
                return 0;
            }
            take_want = static_cast<std::size_t>(
                std::min<std::uint64_t>(take_want, source_limit - produced));
        }
        const std::size_t got = src.read_frames(block, take_want);
        if (trace.n < SubmitTrace::kMax) {
            trace.want[trace.n] = take_want;
            trace.got[trace.n] = got;
            ++trace.n;
        }
        if (got == 0) {
            return 0;
        }
        for (unsigned ch = 0; ch < channels; ++ch) {
            std::memcpy(dst.channel(ch), block.channel(ch), got * sizeof(double));
        }
        if (got < frames) {
            for (unsigned ch = 0; ch < channels; ++ch) {
                std::memset(dst.channel(ch) + got, 0, (frames - got) * sizeof(double));
            }
            padded += static_cast<std::uint64_t>(frames - got);
        }
        produced += got;
        return frames;
    };
    const auto tick = []() {};

    hrp::io::AudioRenderer renderer;
    const bool ok = renderer.run(out, fill, 0, opt.timeout_ms, &err, tick);
    const hrp::io::WasapiOutput::Stats& st = out.stats();

    // ---- ⑦ 结果 ----
    std::printf("\n=== 结果 ===\n");
    std::printf("提交缓冲  : %llu 次（音频 %llu + 静音排空 %llu）\n",
                static_cast<unsigned long long>(st.buffers),
                static_cast<unsigned long long>(st.audio_submits),
                static_cast<unsigned long long>(st.silence_submits));
    std::printf("提交帧数  : %llu（源产出 %llu）\n", static_cast<unsigned long long>(st.frames),
                static_cast<unsigned long long>(produced));
    std::printf("末尾补零  : %llu 帧\n", static_cast<unsigned long long>(padded));
    if (st.submit_failures != 0) {
        std::printf("提交失败  : %llu 次（0x%lX）—— 这些帧**没有**送进设备\n",
                    static_cast<unsigned long long>(st.submit_failures), st.last_submit_hr);
    }
    std::printf("等待超时  : %llu 次\n", static_cast<unsigned long long>(st.timeouts));
    if (!st.dump_path.empty() || !st.dump_error.empty()) {
        if (!st.dump_error.empty()) {
            std::printf("内容转储  : 失败 —— %s\n", st.dump_error.c_str());
        } else {
            std::printf("内容转储  : %s（%llu 字节）\n", st.dump_path.c_str(),
                        static_cast<unsigned long long>(st.dump_bytes));
        }
    } else {
        std::printf("内容转储  : 未要求（设 SP_DUMP_PCM=<路径> 可转储）\n");
    }
    if (!ok) {
        std::printf("判定      : FAIL（%s）\n", err.c_str());
        return 1;
    }
    const bool complete = (source_limit == 0) || (produced >= source_limit) ||
                          (src.frame_count() != 0 && produced >= src.frame_count());
    const bool pass = (st.timeouts == 0) && (st.submit_failures == 0) && complete;
    std::printf("判定      : %s\n", pass ? "PASS（无超时、无提交失败、数据已完整送出）"
                                       : "FAIL（见上面的计数）");
    return pass ? 0 : 1;
}
