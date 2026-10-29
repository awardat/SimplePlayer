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
//   M1-e 结构化自报（`键 : 值`）+ **ASCII 机器可读报告**（`--report`）
//   M1-f 音频线程纪律：**fill 只做内存拷贝**，文件 I/O 放在 `tick`（`StagedSource` 两段式）
//   M1-g 进播放路径前统一格式 + 帧对齐校验
//   M1-h SP_DUMP_PCM 转储（宽字符路径；两条输出路径各自转储"真正交给设备的字节"）
//
// ★ 三条实测得来的硬约束（前两条都曾造成"音频少送一截"）★
//   1. **WASAPI 的块帧数必须是设备缓冲的整数倍**（否则独占下 GetBuffer 会失败，
//      那些帧静默丢失）⇒ 打开设备后 `set_block_frames(buffer_frames × 8)`。
//   2. **`--seconds` 必须按"源侧帧数"判定**（渲染侧按提交帧数累计会被末尾补零提前满足）。
//   3. **必须让人看得见它在播**（2026-10-18 实测教训）：一次 163 秒的播放，
//      旧版在"=== 播放（ASIO）==="之后**什么也不打印**，于是看起来像"参数没生效"，
//      用户中断了进程 —— 而管道下 stdout 是**块缓冲**，中断会把输出全部丢掉。
//      ⇒ 本版三件事一起做：① stdout 关缓冲；② 分步自报 + 节流进度；③ 看门狗（无进展必失败）。
//
// 退出码：0 = 播放完成；1 = 失败；2 = 用法错误。

#include <hrp/dop.hpp>
#include <hrp/player_source.hpp>
#include <hrp/report.hpp>
#include <hrp/gain_stage.hpp>
#include <hrp/dop_stream.hpp>
#include <hrp/dsf_reader.hpp>
#include <hrp/dsf_dop_reader.hpp>
#include <hrp/asio_info.hpp>
#include <hrp/asio_pcm.hpp>
#include <hrp/bounded_call.hpp>
#include <hrp/src_stream.hpp>
#include <hrp/src_target.hpp>
#include <hrp/channel_buffer.hpp>
#include <hrp/console.hpp>
#include <hrp/flac_reader.hpp>
#include <hrp/utf8_path.hpp>
#include <hrp/wasapi_pcm.hpp>
#include <hrp/wav_reader.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <condition_variable>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <shellapi.h>  // 必须在 windows.h 之后

namespace {

// ---------------------------------------------------------------------------
// Ctrl+C：**优雅收尾**（排空设备缓冲 + 给出完整自报），而不是被硬杀掉
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// ★ 两段式源（M1-f）★  —— 实现已搬到 hrp::player::Source（GUI 与 CLI 共用）
//   take()   —— **只做内存拷贝**，可以在实时路径（WASAPI 的 fill）里调用；
//   top_up() —— 才做文件 I/O 与解码，只能在安全点（tick，submit 之后）调用。
// 之前把两者合成一个函数（fill 里直接解码）是对 M1-f 的回归：
// 磁盘抖动与大文件解码会发生在"设备正等数据"的那一刻。
// ---------------------------------------------------------------------------
using StagedSource = hrp::player::Source;

std::atomic<bool> g_interrupted{false};

BOOL WINAPI console_ctrl_handler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        g_interrupted.store(true);
        return TRUE;  // 已处理：别直接杀，让我们把自报打完
    }
    return FALSE;
}

// SRC 的每相抽头数默认值（M3 的推荐档，见 计划 §2.1）。**一处定义**：
// `--taps-per-phase` 的默认值、缓冲检查、SRC 配置都从它取。
// 它是"通带宽度 / 过渡带 / MAC"三者的**唯一**旋钮；`prepare()` 会按 S1 校验并自报实测指标。
constexpr std::size_t kSrcTaps = 160;

struct Options {
    std::string path;
    std::string device_id;    // WASAPI 端点
    std::string asio_driver;  // ASIO 注册表名/CLSID（空 = 第一个）
    // ★ 输出端口（2026-10-29）★ 多路 ASIO 设备里选哪一对：空 = 原路线（通道 0/1）。
    //   可写端口组序号（1 基）或端口名（如 "Analog 3-4"）。
    std::string asio_port;
    void* host_window = nullptr;      // ASIO init 的 sysRef（控制台窗口；GUI 传主窗口）
    int asio_settle_ms = -1;          // 切率后的稳定等待（-1 = 用库默认）
    int asio_lock_ms = -1;            // 预热里等硬件锁时钟（-1 = 用库默认 3000）
    bool asio_register_all = false;   // 排障：注册整条输出总线
    bool asio_no_inputs = false;      // 排障：不注册输入通道
    long first_output_channel = 0;   // 解析后的起始通道（0 = 原路线）
    std::string asio_port_name;      // 解析后的端口名（自报用）
    std::string report_path;  // ASCII 机器可读报告（判据脚本用它，避免控制台编码问题）
    bool list = false;
    // M4：DSF 干跑与 DoP 数字域转储（不需要设备）
    std::string dsf_info;              // --dsf-info <file>：只解析并自报，不播放
    std::string dump_dop;              // --dump-dop <path>：把 DoP 流写出来（数字域判据）
    std::uint64_t dump_frames = 0;     // --dump-frames <n>：只转储前 n 帧（0 = 全部）
    bool json = false;
    bool asio = false;
    // ★ 2026-10-20：`.dsf` 的**默认**改成 native（ASIO），DoP 必须显式 `--dop` ★
    //   实测：同款卡（MUSILAND Monitor 06 PLUS）不识别 DoP 标记 ⇒ 当普通 PCM 解 ⇒ **满幅噪声**；
    //   旧仓库在同款卡上也记录了同一现象（docs/HRPlayer-DSD输出-DoP与ASIO.md）。
    //   把"会出满幅噪声"的路径设成默认，等于违反不变量 2（要么等于源格式，要么明确失败）。
    bool dop = false;
    // ★ 音量（M6）：dB；**0 = 旁通**（真旁通，不进入增益级）★
    double gain_db = 0.0;
    bool dry_run = false;
    bool yes = false;
    bool strict_format = false;
    unsigned buffer_ms = 0;
    double seconds = 0.0;
    unsigned timeout_ms = 2000;
    unsigned stall_ms = 5000;     // 看门狗：多久没有进展就判定卡住
    // ★ 碰设备的操作（枚举/探测/协商/打开）的上限 ★ 见 bounded_call.hpp：
    // 驱动卡住时 IOCTL 不返回，超时后只能靠"结束进程"释放端点。
    unsigned device_timeout_ms = 5000;  // 0 = 不设上限
    // ★ SRC 档位（M3）★ **默认 Off = 直通（真旁通）**：
    // 不变量 1 是"零处理…除用户选择的升频"，用户口径是"关闭即旁通、不指定即旁通"。
    // `auto` = 在「32 位容器 / ≤384 kHz」内取设备接受的最高规格（显式选择）。
    hrp::io::SrcTier src_tier = hrp::io::SrcTier::Off;
    // ★ SRC 每相抽头数（2026-10-19 用户口径：文档里有这个参数，实际还没做 ⇒ 现在做出来）★
    // 它是"通带宽度 / 过渡带 / MAC"三者的**唯一**旋钮（计划 §2.1）。范围 128–512 的偶数。
    unsigned taps_per_phase = static_cast<unsigned>(kSrcTaps);
};

// 提交轨迹（诊断用）：固定数组，实时路径里不分配。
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
        "  simpleplayer <文件.dsf>             播放 DSD：**默认 native（ASIO）**\n"
        "  simpleplayer <文件.dsf> --dop       DoP（装进 176.4k/24 载体）——需设备真的认 DoP 标记\n"
        "  simpleplayer <文件> --asio [选项]       走 ASIO PCM\n"
        "  simpleplayer --list                    列出 WASAPI 渲染端点**与各自的独占格式**\n"
        "  simpleplayer --list --json             同上，机器可读（给 GUI / 脚本）\n"
        "  simpleplayer --version                打印版本与**支持的格式**（分辨新旧二进制用）\n"
        "  simpleplayer --dsf-info <file>       解析 .dsf 并自报（不播放、不需要设备）\n"
        "  simpleplayer --dsf-info <file> --dump-dop <out> [--dump-frames N]\n"
                                          "把 DoP 流写出来（数字域判据，不需设备）\n"
        "\n"
        "选项：\n"
        "  --asio               用 ASIO 输出（而不是 WASAPI 独占）\n"
        "  --gain <dB>          音量（0 = **旁通**：真旁通，不进入增益级；负值衰减）\n"
        "  --dop                对 .dsf 用 DoP（WASAPI）。**默认是 native（ASIO）**；\n"
        "                       DoP 已真机验通（面板显示 176k DoP）\n"
        "  --driver <名>        ASIO 驱动（注册表键名或 CLSID；默认第一个）\n"
        "  --asio-port <n|名字>  多路 ASIO 设备选输出端口：序号（1 基，见 sp-list）或端口名\n"
        "                     （如 \"Analog 3-4\"）；不给 = 原路线（通道 1-2）\n"
        "  --asio-register-all 把整条输出总线都注册给驱动（未选中的通道写静音；排障用）\n"
        "  --asio-no-inputs    不注册输入通道（排障用：对比\"注册输入是不是前提\"）\n"
        "  --asio-lock-ms N    预热里等硬件锁时钟的毫秒数（默认 3000；0 = 不等）\n"
        "  --device <id>        WASAPI 端点（默认系统默认）\n"
        "  --buffer-ms <n>      WASAPI 独占缓冲时长（默认 40 ms）\n"
        "  --seconds <n>        只播放 n 秒（按**源侧**帧数判定；长文件建议用它）\n"
        "  --strict-format      WASAPI：**不做位深退让**，设备拒绝就失败\n"
        "  --report <路径>      写一份 **ASCII 键值** 的机器可读报告（判据脚本用）\n"
        "                       （播放进度**不打印**：库里保留 on_progress 钩子，留给 GUI 订阅）\n"
        "  --stall-ms <n>       看门狗：多久没有进展就判定卡住（默认 5000；0 = 关闭）\n"
        "  --src <档>            SRC 升频档位：off（默认，= 直通/真旁通）| 2x | 4x | 8x | 16x | auto\n"
        "                        auto：WASAPI 走能力枚举；ASIO 走 canSampleRate 逐档探测（16x→2x）\n"
        "  --taps-per-phase <n>  SRC 每相抽头数（默认 160；范围 128-512 的偶数）——\n"
        "                        它是「通带宽度 / 过渡带 / MAC」三者的**唯一**旋钮\n"
        "                       auto = 在「32 位容器 / ≤384 kHz」内取设备接受的最高规格\n"
        "  --device-timeout-ms <n>  碰设备的操作（枚举/探测/协商/打开/ASIO 初始化）上限\n"
        "                       默认 5000；超时即明确失败并立刻退出（释放独占端点）；0 = 不设上限\n"
        "  --dry-run            只解析文件并协商格式，不打开设备、不播放\n"
        "  --yes                跳过满幅输出确认（自动化用）\n"
        "  --timeout-ms <n>     等待超时（默认 2000）\n"
        "\n"
        "环境变量：\n"
        "  SP_DUMP_PCM=<路径>   转储**真正交给设备的字节**（宽字符路径），结束后自报\n"
        "\n"
        "播放中按 Ctrl+C 会**优雅收尾**（排空缓冲后给出完整自报），不是硬中断。\n"
        "用户中断**不算失败**：退出码 0，报告里 interrupted=1（脚本据此区分「播完」与「被停」）。\n"
        "退出码：0 = 播放完成；1 = 失败（格式被拒 / 设备或文件错误）；2 = 用法错误\n");
}

// ---------------------------------------------------------------------------
// ASCII 机器可读报告
// ---------------------------------------------------------------------------
// 为什么需要它：判据脚本原来靠**匹配中文输出**（"等待超时 : 0 次"）。
// 而中文要经过控制台编码才到达脚本 —— 实测（2026-10-18）：父进程用 GBK 解码子进程的
// UTF-8 输出时全部变乱码（`婧愭牸寮?`），于是**所有中文断言一律假失败**，
// 而字节对照那些纯 ASCII 断言照样通过。判据不能取决于控制台的编码。
// ⇒ 程序写一份 key=value 的报告（**键与判定值全 ASCII**），脚本只断言这些键 + 退出码。
// 报告的结构已抽到 hrp::player::Report（src/core/include/hrp/report.hpp）——
// 判据全依赖它的文本形状（`key=value` 逐行、put_b 写 "1"/"0"、put_d 默认 3 位小数）。
using Report = hrp::player::Report;

[[nodiscard]] const char* yes_no(bool b) { return b ? "是" : "否"; }

// ★ 设备调用超时 ⇒ **立即结束进程** ★
// 为什么必须退出而不是继续：卡住的调用在驱动里，无法中断；而它**占着独占端点**，
// 会让之后每次尝试（含 --list、协商、ASIO 初始化）一起阻塞 —— 现象上像"驱动彻底坏了"
// （实测 2026-10-18：gdb 现场主线程阻塞在 ntdll!ZwDeviceIoControlFile ← AUDIOKSE/AudioSes）。
// 用 _Exit 跳过所有析构/atexit，保证立刻释放端点。
[[noreturn]] void device_timeout_abort(const char* what, unsigned ms) {
    std::printf("\n  \u2717 %s 在 %u ms 内没有响应。\n"
                "    典型原因：音频驱动/端点在独占模式下卡住（IOCTL 不返回）。gdb 现场为\n"
                "      ntdll!ZwDeviceIoControlFile \u2190 KERNELBASE!DeviceIoControl \u2190 AUDIOKSE.dll \u2190 AudioSes.dll\n"
                "    \u2605 卡住的进程会**占住独占端点**，让之后每次尝试都跟着阻塞，现象上像\"驱动彻底坏了\"。\n"
                "      所以这里选择**立即失败退出**（进程一结束，端点即释放），而不是静默挂住。\n"
                "    止损：`Get-Process simpleplayer` 查看并杀掉残留进程；必要时重置或重新插拔设备。\n"
                "    上限可用 --device-timeout-ms 调整（0 = 不设上限）。\n",
                what, ms);
    std::fflush(stdout);
    std::_Exit(1);
}

// ---------------------------------------------------------------------------
// 读取层：WAV / FLAC（按**魔数**识别，不看扩展名）
// ---------------------------------------------------------------------------


// 把格式打印成"容器位 + 有效位"的**准确**说法。
// ★ 不要写死 24 ★：原实现用 `valid_bits != 0 ? "（32 位容器 + 24 位有效）"`，
// 会把"32 位容器 + 32 位有效"也印成"24 位有效" —— 那是**误报格式**（不变量 3 要求报准）。
[[nodiscard]] std::string format_desc(unsigned bits, unsigned valid_bits) {
    if (valid_bits == 0 || valid_bits == bits) {
        return std::to_string(bits) + " 位";
    }
    return std::to_string(bits) + " 位容器 + " + std::to_string(valid_bits) + " 位有效";
}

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

// M4：DSF 干跑（--dsf-info）与 DoP 数字域转储（--dump-dop）。**不需要设备**。
// 这是计划 §8.4-补 ① 的数字域判据：转储出的 DoP 流可以再用 dop_unpack 逐位还原。
int do_dsf_info(const Options& opt) {
    hrp::io::DsfReader reader;
    std::string err;
    if (!reader.open(opt.dsf_info, &err)) {
        if (opt.json) {
            std::printf("{\"ok\":false,\"error\":");
            print_json_string(err);
            std::printf("}\n");
        } else {
            std::fprintf(stderr, "  DSF 解析失败：%s\n", err.c_str());
        }
        return 1;
    }
    const hrp::io::DsfFormat& f = reader.format();
    hrp::io::DsfDopStream stream;
    std::string derr;
    const bool dop_ok = stream.open(opt.dsf_info, &derr);

    // 转储（若要求）
    bool dump_ok = true;
    std::uint64_t dumped_frames = 0;
    std::uint64_t marker_bad = 0;
    if (!opt.dump_dop.empty()) {
        if (!dop_ok) {
            dump_ok = false;
        } else {
            std::FILE* out = std::fopen(opt.dump_dop.c_str(), "wb");
            if (out == nullptr) {
                dump_ok = false;
            } else {
                const std::size_t chunk = 8192;
                std::vector<std::uint8_t> buf(chunk * f.channels * 3u, 0);
                const std::uint64_t limit =
                    (opt.dump_frames == 0) ? stream.total_frames() : opt.dump_frames;
                while (dumped_frames < limit) {
                    const std::size_t want = static_cast<std::size_t>(
                        ((limit - dumped_frames) < chunk) ? (limit - dumped_frames) : chunk);
                    const std::size_t got = stream.read(buf.data(), want);
                    if (got == 0) { break; }
                    for (std::size_t k = 0; k < got; ++k) {
                        const std::uint8_t expect = hrp::io::dop_marker_for(
                            static_cast<std::size_t>(dumped_frames + k));
                        for (unsigned c = 0; c < f.channels; ++c) {
                            // ★ 标记在 24 位字的**最高字节**（第 3 个字节）—— DoP v1.1 原文：
                            //   "the 8 most significant bits are used for the DSD marker" ★
                            if (buf[(k * f.channels + c) * 3u + 2u] != expect) { ++marker_bad; }
                        }
                    }
                    std::fwrite(buf.data(), 1, got * f.channels * 3u, out);
                    dumped_frames += got;
                }
                std::fclose(out);
            }
        }
    }

    const char* verdict = (!opt.dump_dop.empty())
                              ? ((dump_ok && marker_bad == 0 && dumped_frames > 0) ? "PASS" : "FAIL")
                              : "PASS";

    if (opt.json) {
        std::printf("{\"ok\":true,\"file\":");
        print_json_string(opt.dsf_info);
        std::printf(",\"dsd_rate\":%u,\"dsd_multiple_of_44k1\":%u,\"channels\":%u",
                    f.dsd_rate, f.dsd_multiple_of_44k1(), f.channels);
        std::printf(",\"sample_count\":%llu,\"data_samples\":%llu,\"sample_count_matches\":%s",
                    static_cast<unsigned long long>(f.sample_count),
                    static_cast<unsigned long long>(f.data_samples),
                    f.sample_count_matches ? "true" : "false");
        std::printf(",\"seconds\":%.6f,\"block_size\":%u,\"blocks\":%llu,\"partial_bytes\":%llu",
                    f.seconds(), f.block_size, static_cast<unsigned long long>(f.blocks),
                    static_cast<unsigned long long>(f.partial_bytes));
        std::printf(",\"data_bytes\":%llu,\"leftover_bytes\":%llu,\"metadata_offset\":%llu",
                    static_cast<unsigned long long>(f.data_bytes),
                    static_cast<unsigned long long>(f.leftover_bytes),
                    static_cast<unsigned long long>(f.metadata_offset));
        std::printf(",\"dop_available\":%s", dop_ok ? "true" : "false");
        // ★ DSD 会**忽略** --gain（真旁通）；这里把它做成机器可读，判据不需要设备 ★
        std::printf(",\"gain_ignored\":%s", (opt.gain_db != 0.0) ? "true" : "false");
        if (dop_ok) {
            std::printf(",\"dop_carrier_rate\":%u,\"dop_total_frames\":%llu",
                        stream.carrier_rate(), static_cast<unsigned long long>(stream.total_frames()));
        } else {
            std::printf(",\"dop_error\":");
            print_json_string(derr);
        }
        if (!opt.dump_dop.empty()) {
            std::printf(",\"dump\":{\"path\":");
            print_json_string(opt.dump_dop);
            std::printf(",\"frames\":%llu,\"bytes\":%llu,\"marker_bad\":%llu,\"verdict\":",
                        static_cast<unsigned long long>(dumped_frames),
                        static_cast<unsigned long long>(dumped_frames * f.channels * 3u),
                        static_cast<unsigned long long>(marker_bad));
            print_json_string(verdict);
            std::printf("}");
        }
        std::printf(",\"verdict\":");
        print_json_string(verdict);
        std::printf("}\n");
        return (verdict[0] == 'P') ? 0 : 1;
    }

    std::printf("=== DSF 干跑（不播放）===\n");
    std::printf("文件      : %s\n", opt.dsf_info.c_str());
    std::printf("DSD 率    : %u Hz（DSD%u，44.1k 族）\n", f.dsd_rate, f.dsd_multiple_of_44k1());
    std::printf("声道      : %u\n", f.channels);
    std::printf("每通道样本: %llu（1 位）\n", static_cast<unsigned long long>(f.sample_count));
    std::printf("数据支撑  : %llu 样本%s\n", static_cast<unsigned long long>(f.data_samples),
                f.sample_count_matches ? "（与头一致 ✓）" : "（★ 与头不一致 ⇒ 以数据为准）");
    std::printf("时长      : %.3f 秒\n", f.seconds());
    std::printf("块        : %u 字节/通道；块数 %llu（末块 %llu 字节）\n", f.block_size,
                static_cast<unsigned long long>(f.blocks),
                static_cast<unsigned long long>(f.partial_bytes));
    std::printf("data 载荷 : %llu 字节；多余尾巴 %llu 字节（跳过）\n",
                static_cast<unsigned long long>(f.data_bytes),
                static_cast<unsigned long long>(f.leftover_bytes));
    if (f.metadata_offset != 0) {
        std::printf("元数据    : 有（偏移 %llu，已按指针止于 data 块）\n",
                    static_cast<unsigned long long>(f.metadata_offset));
    }
    std::printf("DoP 载体  : %s\n", dop_ok ? stream.note().c_str() : ("不可用 —— " + derr).c_str());
    if (opt.gain_db != 0.0) {
        std::printf("音量      : **播放时会被忽略**（%.1f dB）—— DSD 是 1 位流，软件音量需重调制，本项目不做\n",
                    opt.gain_db);
    }
    if (!opt.dump_dop.empty()) {
        std::printf("\n=== DoP 转储 ===\n");
        std::printf("输出      : %s\n", opt.dump_dop.c_str());
        std::printf("帧数      : %llu（%llu 字节，%u 字节/帧）\n",
                    static_cast<unsigned long long>(dumped_frames),
                    static_cast<unsigned long long>(dumped_frames * f.channels * 3u),
                    f.channels * 3u);
        std::printf("标记自检  : %s\n", (dump_ok && marker_bad == 0) ? "全部交替正确 ✓" : "★ 有错 ✗");
        std::printf("判定      : %s\n", verdict);
    }
    return (verdict[0] == 'P') ? 0 : 1;
}


int do_list(const Options& opt) {
    std::string err;
    std::vector<hrp::io::AudioEndpointInfo> eps;
    if (!hrp::core::bounded_call(opt.device_timeout_ms,
                                 [&]() { eps = hrp::io::enumerate_endpoints(&err); })) {
        device_timeout_abort("枚举渲染端点", opt.device_timeout_ms);
    }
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
        hrp::io::EndpointCapabilities cap;
        if (!hrp::core::bounded_call(opt.device_timeout_ms,
                                     [&]() { cap = hrp::io::probe_endpoint_capabilities(e.id); })) {
            device_timeout_abort("探测端点独占能力（IAudioClient::IsFormatSupported）",
                                 opt.device_timeout_ms);
        }
        caps.push_back(cap);
    }

    // ★ ASIO 驱动清单（2026-10-21 加，用户口径：`--list` 要能看到本机存在哪些 ASIO 驱动）★
    //   **只读注册表**（probe_capabilities = false）：探测会对每个驱动 init()+getSampleRate()，
    //   实测会把设备的当前采样率改掉 —— `--list` 绝不能有副作用。
    std::vector<hrp::io::asio::DriverReport> asio_drivers;
    {
        std::string aerr;
        asio_drivers = hrp::io::asio::enumerate_drivers(&aerr, false);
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
        std::printf("]");
        // ASIO 驱动清单（只读注册表；`--driver` 要的就是这里的 registry_name 或 CLSID）
        std::printf(",\"asio_drivers\":[");
        for (std::size_t i = 0; i < asio_drivers.size(); ++i) {
            const hrp::io::asio::DriverReport& d = asio_drivers[i];
            if (i != 0) {
                std::printf(",");
            }
            std::printf("{\"index\":%zu,\"registry_name\":", i);
            print_json_string(d.registry_name);
            std::printf(",\"driver_name\":");
            print_json_string(d.driver_name);
            std::printf(",\"clsid\":");
            print_json_string(d.clsid);
            std::printf(",\"dll_path\":");
            print_json_string(d.dll_path);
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
            // M4/Q-1：把"能不能放 DSD"当场算出来（DoP 走 PCM 载体；native 在 WASAPI 无标准容器）
            const hrp::io::DsdCarrierSupport dsd = hrp::io::evaluate_dsd_carriers(caps[i]);
            std::printf("      DSD 载体 : %s\n", dsd.note.c_str());
        }
        std::printf("      端点 ID  : %s\n", e.id.c_str());
    }
        std::printf("  注：PCM 独占格式含「32 容器 + 24 有效」组合。\n"
                    "      DSD 载体由每行的「DSD 载体」给出：DoP 走 PCM 通路（DoP64 需 176.4k/24 载体）；\n"
                    "      native DSD 在 WASAPI 上无标准容器 ⇒ 只能走 ASIO（见 docs/计划.md §8 与 §8.4-补）。\n");

    // ---- ASIO 驱动清单（只读注册表，不 init、不改采样率）----
    std::printf("\n===== ASIO 驱动（%zu 个，只读注册表）=====\n", asio_drivers.size());
    if (asio_drivers.empty()) {
        std::printf("  未找到已注册的 ASIO 驱动（装了驱动才会出现）\n");
    } else {
        for (std::size_t i = 0; i < asio_drivers.size(); ++i) {
            const hrp::io::asio::DriverReport& d = asio_drivers[i];
            std::printf("  [%zu] %s\n", i, d.registry_name.c_str());
            if (!d.driver_name.empty()) {
                std::printf("      驱动声明名 : %s\n", d.driver_name.c_str());
            }
            if (!d.dll_path.empty()) {
            // 标签用"模块"：MOTU 注册的是 **.DRV**（2026-10-29 用户指出），叫 DLL 会误导
            const bool is_drv =
                d.dll_path.size() > 4 &&
                (d.dll_path.compare(d.dll_path.size() - 4, 4, ".drv") == 0 ||
                 d.dll_path.compare(d.dll_path.size() - 4, 4, ".DRV") == 0);
            std::printf("      模块       : %s%s\n", d.dll_path.c_str(),
                        is_drv ? "  ← .drv 包装模块" : "");
            }
        }
        std::printf("  注：`--driver` 接的是上面**方括号里的注册表键名**（或 CLSID）。\n");
    }
    return 0;
}

[[nodiscard]] bool write_report(const std::string& path, const Report& r, std::string* error) {
    if (path.empty()) {
        return true;
    }
    // 宽字符路径：报告路径也可能在中文目录里
    if (!hrp::core::write_text_file_utf8(path, r.text())) {
        if (error != nullptr) {
            *error = "写报告失败：" + path;
        }
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// ASIO 播放
// ---------------------------------------------------------------------------
// ---- ASIO 输出端口解析（2026-10-29）----
//
// 适用范围：多路 ASIO 设备（MOTU 14 出）。ASIO 里是一台设备，WASAPI 里每对 IO 一个端点 ;
// 用户选"哪一对"在这里就是"从第几个硬件通道开始"。
// 口径：
//   · 空 = **不指定** ⇒ first_output_channel = 0，行为与以前完全一致（原路线）；
//   · 纯数字 ⇒ 按**端口组序号**（1 基，与 sp-list / GUI 下拉里显示的序号一致）；
//   · 其它 ⇒ 按端口名匹配（忽略大小写，允许唯一子串）。
// 失败一定**明确**说清楚（宁可退出，也不要悄悄回退到通道 0 —— 那等于替用户换了输出）。
bool resolve_asio_port(const std::string& spec, Options& opt, std::string* error) {
    if (spec.empty()) {
        opt.first_output_channel = 0;
        return true;
    }
    std::vector<hrp::io::asio::DriverReport> drivers;
    std::string derr;
    drivers = hrp::io::asio::enumerate_drivers(&derr, true);   // 端口名要 init 后才有
    const hrp::io::asio::DriverReport* target = nullptr;
    for (const auto& d : drivers) {
        if (opt.asio_driver.empty() || d.registry_name == opt.asio_driver ||
            d.clsid == opt.asio_driver) {
            target = &d;
            break;
        }
    }
    if (target == nullptr) {
        *error = "找不到 ASIO 驱动：" + opt.asio_driver;
        return false;
    }
    if (!target->error.empty()) {
        *error = "该 ASIO 驱动探测失败（" + target->error + "），无法枚举输出端口";
        return false;
    }
    const std::vector<hrp::io::asio::AsioPortGroup> groups =
        hrp::io::asio::output_port_groups(*target);
    if (groups.empty()) {
        *error = "驱动没有报出任何输出端口";
        return false;
    }
    // 纯数字 ⇒ 1 基序号
    bool all_digits = !spec.empty();
    for (const char c : spec) {
        if (c < '0' || c > '9') {
            all_digits = false;
            break;
        }
    }
    if (all_digits) {
        const long index = std::atol(spec.c_str());
        if (index < 1 || index > static_cast<long>(groups.size())) {
            std::string list;
            for (std::size_t g = 0; g < groups.size(); ++g) {
                list += "\n    " + std::to_string(g + 1) + ") " + groups[g].name + "（ch " +
                        std::to_string(groups[g].first_channel + 1) + "-" +
                        std::to_string(groups[g].first_channel + groups[g].channels) + "）";
            }
            *error = "端口序号越界：" + spec + "（共 " + std::to_string(groups.size()) +
                     " 个）" + list;
            return false;
        }
        const hrp::io::asio::AsioPortGroup& g = groups[static_cast<std::size_t>(index - 1)];
        opt.first_output_channel = g.first_channel;
        opt.asio_port_name = g.name;
        return true;
    }
    // 名字（忽略大小写，唯一子串）
    std::vector<const hrp::io::asio::AsioPortGroup*> hits;
    std::string lower_spec = spec;
    for (char& c : lower_spec) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    for (const auto& g : groups) {
        std::string lower_name = g.name;
        for (char& c : lower_name) {
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        if (lower_name.find(lower_spec) != std::string::npos) {
            hits.push_back(&g);
        }
    }
    if (hits.size() == 1) {
        opt.first_output_channel = hits[0]->first_channel;
        opt.asio_port_name = hits[0]->name;
        return true;
    }
    std::string list;
    for (std::size_t g = 0; g < groups.size(); ++g) {
        list += "\n    " + std::to_string(g + 1) + ") " + groups[g].name;
    }
    if (hits.empty()) {
        *error = "没有匹配的端口名：" + spec + list;
    } else {
        *error = "端口名有歧义（匹配到 " + std::to_string(hits.size()) + " 个）：" + spec + list;
    }
    return false;
}

int run_asio(StagedSource& src, const Options& opt, Report& rep) {
    const unsigned channels = src.channels();
    const unsigned rate = src.rate();

    // ---- SRC（ASIO 路径：显式档 + auto）----
    // 显式档（2×/4×/8×/16×）：目标率 = 源率 × 倍数，直接交给驱动；驱动不接受就明确失败。
    // ★ 2026-10-21 口径变更 ★ 旧口径（2026-10-19）是"ASIO 不支持 auto，作为保留项"，
    //   理由是"驱动支持的率不可枚举"。但 `canSampleRate()` 可以**逐个问** ⇒ auto 已接起来：
    //   按 16× → 2× 逐档探测，取第一个被接受的整数倍；都不可用则**源率 = 真旁通**并说明。
    const bool src_auto = (opt.src_tier == hrp::io::SrcTier::Auto);
    unsigned src_target_rate = 0;
    // ★ 2026-10-21：ASIO 的 auto **已接起来**（用户口径变更）★
    //   旧口径是"ASIO 不支持 auto，作为保留项"，理由"驱动支持的率不可枚举"。
    //   但 `canSampleRate()` 能**逐个问** ⇒ 现在按 16× → 2× 逐档探测，取**第一个被接受**的整数倍。
    //   仍然不静默降级：一个整数倍都不接受时，退到"源率 = 真旁通"并**说明原因**。
    if (src_auto) {
        std::vector<double> arates;
        std::string perr;
        if (!hrp::io::asio::probe_driver_rates(opt.asio_driver, &arates, &perr)) {
            std::fprintf(stderr, "  ASIO auto 探测失败：%s\n", perr.c_str());
            rep.put("error", perr);
            rep.put("src_tier", hrp::io::src_tier_name(opt.src_tier));
            rep.put_b("src_enabled", false);
            return 1;
        }
        std::printf("ASIO 采样率 : 驱动接受 %zu 个（", arates.size());
        for (std::size_t k = 0; k < arates.size(); ++k) {
            std::printf("%s%.0f", (k == 0 ? "" : " "), arates[k]);
        }
        std::printf("）\n");
        const unsigned k = hrp::io::auto_integer_multiple(rate, arates);
        if (k != 0) {
            src_target_rate = rate * k;
            std::printf("ASIO auto   : 选 **%u×**（%u Hz）—— 16×→2× 中第一个**真的落上**的整数倍\n",
                        k, src_target_rate);
        }
        if (src_target_rate == 0) {
            std::printf("ASIO auto   : 16×/8×/4×/2× 都不被驱动接受 ⇒ 解析为**源率**（%u Hz）= **真旁通**\n",
                        rate);
        }
    } else {
        (void)hrp::io::src_manual_target_rate(rate, opt.src_tier, &src_target_rate);
    }
    const bool src_on = (src_target_rate != 0);
    hrp::dsp::SrcStream sstream;
    if (src_on) {
        hrp::dsp::ResamplerConfig scfg;
        scfg.in_rate = static_cast<double>(rate);
        scfg.out_rate = static_cast<double>(src_target_rate);
        scfg.taps_per_phase = opt.taps_per_phase;
        scfg.attenuation_db = 160.0;
        scfg.phases = 0;   // 自动：按最简有理比取 L（S2）
        std::string serr;
        if (!sstream.prepare(scfg, channels, 8192, &serr)) {
            std::fprintf(stderr, "  SRC 准备失败：%s\n", serr.c_str());
            rep.put("error", serr);
            return 1;
        }
        const hrp::dsp::DesignMetrics& m = sstream.metrics();
        std::printf("SRC 档位  : %s（ASIO 路径：显式档 + auto）\n",
                    hrp::io::src_tier_name(opt.src_tier));
        std::printf("SRC 目标  : %u Hz（比值 %zu/%zu）\n", src_target_rate, m.ratio_l, m.ratio_m);
        std::printf("SRC 设计  : %zu 相 × %zu 抽头（表长 %zu）%s\n", m.phases, m.taps_per_phase,
                    m.table_length,
                    m.exact_phases ? "，精确多相（无插值误差）" : "，**相位插值**（有量化误差）");
        std::printf("SRC 指标  : 通带 %.0f Hz / 过渡带 %.0f Hz / 阻带 %.2f dB（请求 %.0f）\n",
                    m.pass_edge_hz, m.transition_hz, m.achieved_stop_db, m.attenuation_db);
        rep.put_b("src_enabled", true);
        rep.put("src_tier", hrp::io::src_tier_name(opt.src_tier));
        rep.put_u("src_target_rate", src_target_rate);
        rep.put("src_ratio", std::to_string(m.ratio_l) + "/" + std::to_string(m.ratio_m));
        rep.put_u("src_phases", m.phases);
        rep.put_b("src_exact_phases", m.exact_phases);
        rep.put_u("src_table_length", m.table_length);
        rep.put_u("src_taps_per_phase", m.taps_per_phase);
        rep.put("src_pass_edge_hz", std::to_string(static_cast<long long>(m.pass_edge_hz + 0.5)));
        rep.put("src_transition_hz", std::to_string(static_cast<long long>(m.transition_hz + 0.5)));
        rep.put("src_stop_db", std::to_string(m.achieved_stop_db));
        rep.put("src_latency_fraction_us", std::to_string(m.latency_fraction_us));
        if (const hrp::dsp::Resampler* rs = sstream.resampler()) {
            rep.put_u("src_lookahead_frames", rs->lookahead_frames());
        }
    } else {
        rep.put_b("src_enabled", false);
        rep.put("src_tier", hrp::io::src_tier_name(opt.src_tier));
    }
    // ASIO 的 `max_frames` 是**输出**帧数 ⇒ 开了 SRC 要按比值放大
    const unsigned out_rate = src_on ? src_target_rate : rate;
    const std::uint64_t source_limit =
        (opt.seconds > 0.0) ? static_cast<std::uint64_t>(opt.seconds * static_cast<double>(rate))
                            : 0;

    const std::uint64_t out_limit =
        (src_on && source_limit != 0)
            ? static_cast<std::uint64_t>(static_cast<double>(source_limit) *
                                         static_cast<double>(out_rate) / static_cast<double>(rate))
            : source_limit;

    constexpr std::size_t kBlock = 8192;
    src.set_block_frames(kBlock);
    src.prefetch();
    hrp::dsp::ChannelBuffer planar(channels, kBlock);
    // ★ 音量（M6）：0 dB ⇒ **旁通**（enabled() 为假，process() 根本不会被调用）★
    hrp::dsp::GainStage gain;
    gain.configure(opt.gain_db);
    if (gain.enabled()) {
        std::printf("音量      : %.1f dB（启用；有效位损失 ≈ %.1f 位 —— 本项目不做抖动/整形，这个损失是真实的）\n",
                    gain.gain_db(), gain.bits_lost());
    } else {
        std::printf("音量      : 0 dB（**旁通**：不进入增益级，样值逐位不变）\n");
    }
    // ★ 自检正弦（2026-10-29）★ 环境变量 SP_ASIO_TONE_HZ=440 ⇒ **忽略文件内容**，
    //   直接送 440 Hz 正弦。用来分清"我们写进设备的数据对不对"与"设备/路由"：
    //   ① 探针（也写正弦）有声、我们正弦无声 ⇒ 我们的写入格式/时机有问题；
    //   ② 我们正弦有声、播放素材无声 ⇒ 问题在解码/取数，不在 ASIO。
    double tone_hz = 0.0;
    if (const char* th = std::getenv("SP_ASIO_TONE_HZ"); th != nullptr && th[0] != 0) {
        tone_hz = std::atof(th);
        std::printf("自检音    : %.0f Hz 正弦（忽略文件内容，仅用于判定 ASIO 写入）\n", tone_hz);
    }
    double tone_phase = 0.0;
    const auto fill = [&src, &planar, &sstream, channels, src_on, &gain,
                          source_limit, tone_hz, out_rate, &tone_phase](double* dst,
                                                                     std::size_t frames)
                          -> std::size_t {
        if (tone_hz > 0.0) {
            const double inc = 2.0 * 3.14159265358979323846 * tone_hz /
                               ((out_rate > 0) ? static_cast<double>(out_rate) : 48000.0);
            for (std::size_t i = 0; i < frames; ++i) {
                const double v = 0.20 * std::sin(tone_phase);   // -14 dB 左右，安全
                tone_phase += inc;
                if (tone_phase > 2.0 * 3.14159265358979323846) {
                    tone_phase -= 2.0 * 3.14159265358979323846;
                }
                for (unsigned c = 0; c < channels; ++c) { dst[i * channels + c] = v; }
            }
            return frames;
        }
        src.top_up();  // I/O 在这里做（ASIO 的生产侧不是实时线程）
        // pull：只做内存拷贝；返回 0 只表示"暂时饿死"，不代表结束
        const auto pull = [&src, source_limit](hrp::dsp::ChannelBuffer& d,
                                               std::size_t need) -> std::size_t {
            std::size_t take_want = need;
            if (source_limit != 0) {
                if (src.produced() >= source_limit) {
                    return 0;
                }
                take_want = static_cast<std::size_t>(
                    std::min<std::uint64_t>(take_want, source_limit - src.produced()));
            }
            return src.take(d, take_want);
        };
        std::size_t got = 0;
        if (src_on) {
            if (src.at_end() || (source_limit != 0 && src.produced() >= source_limit)) {
                sstream.mark_input_end();
            }
            got = sstream.fill(pull, planar, frames);
        } else {
            got = pull(planar, frames);
        }
        if (got == 0) {
            return 0;
        }
        // ★ 真旁通：0 dB 时这一行**不进**（不是乘 1.0）★
        if (gain.enabled()) {
            gain.process(planar, got);
        }
        for (std::size_t i = 0; i < got; ++i) {
            for (unsigned c = 0; c < channels; ++c) {
                dst[i * channels + c] = planar.channel(c)[i];
            }
        }
        return got;
    };

    hrp::io::asio::PcmPlaybackOptions popt;
    popt.driver = opt.asio_driver;
    popt.rate = static_cast<double>(out_rate);   // 开了 SRC ⇒ 请求**目标**率
    popt.channels = static_cast<long>(channels);
    popt.first_output_channel = opt.first_output_channel;   // 0 = 原路线
    popt.register_all_outputs = opt.asio_register_all;
    popt.register_inputs = !opt.asio_no_inputs;
    // sysRef：控制台宿主传自己的控制台窗口（参考探针就是这么传的）
    popt.host_window = opt.host_window;
    if (opt.asio_settle_ms >= 0) { popt.settle_ms = static_cast<unsigned>(opt.asio_settle_ms); }
    if (opt.asio_lock_ms >= 0) { popt.prewarm_lock_ms = static_cast<unsigned>(opt.asio_lock_ms); }
    popt.max_frames = out_limit;
    popt.stall_ms = opt.stall_ms;
    // ★ 2026-10-23：这里原来设 `popt.dsd_probe`（"只探测不送流"）—— 那是**死设置**：
    //   `.dsf + --asio`（不带 --dop）在下面几十行处就走 play_dsd_native() 并 return，
    //   play_pcm 里那段探测分支永远走不到。字段与分支已一并删除。
    // ★ M4：.dsf + --asio ⇒ 走 native DSD（类型 33 = MSB-first，本实现按此写；不是 33 会明确失败）★
    // ★ 2026-10-21：`.dsf + --dop + --asio` **不进** native 分支 —— 它走的是普通 ASIO PCM，
    //   把 DoP 字当 176.4k/24 位 PCM 发出去。加这条路是因为用户反馈 **HQPlayer 在这张卡上 DoP 正常**，
    //   而我们的 WASAPI DoP 出满幅噪声 ⇒ 需要一条"同一台设备、换一个 API"的对照实验来定位责任方 ★
    if (src.kind() == "DSF/DoP" && !opt.dop) {
        hrp::io::DsfReader dsf;
        std::string derr;
        if (!dsf.open(opt.path, &derr)) {
            std::fprintf(stderr, "  DSF 打开失败：%s\n", derr.c_str());
            return 1;
        }
        // ★ 数字域判据（§8.4-补 ①）：SP_DUMP_DSD=<路径> 转储**真正交给驱动的字节** ★
        std::FILE* dsd_dump = nullptr;
        if (const char* dp = std::getenv("SP_DUMP_DSD"); dp != nullptr && dp[0] != '\0') {
            dsd_dump = std::fopen(dp, "wb");
            if (dsd_dump != nullptr) {
                std::printf("  内容转储  : %s（仅通道 0，便于逐字节比对）\n", dp);
            }
        }

        const unsigned ch = dsf.format().channels;
        hrp::io::asio::DsdNativeOptions dopts;
        dopts.driver = opt.asio_driver;
        dopts.rate = 176400.0;                       // 载体率（真机答案）
        dopts.channels = static_cast<long>(ch);
        dopts.first_output_channel = opt.first_output_channel;
        dopts.host_window = opt.host_window;
        // ★ 单位换算（2026-10-21 修）：`rate` 是**载体率** 176,400，而 pull 的 `frames` 是**每通道字节数**。
        //   1 个载体样本 = 16 个 DSD 位 = **2 字节** ⇒ 每秒每通道 = rate × 2 = 352,800 字节（DSD64）。
        //   原来写成 `seconds × rate` ⇒ 只放了**请求时长的一半**（实测：--seconds 1 只写了 176,400 字节/通道）。
        dopts.max_frames = (opt.seconds > 0.0)
                               ? static_cast<std::uint64_t>(opt.seconds * dopts.rate * 2.0)
                               : 0;
        std::vector<std::uint8_t> raw(static_cast<std::size_t>(ch) * 65536, 0);
        dopts.pull = [&](std::uint8_t* const* dst, std::size_t frames) -> std::size_t {
            const std::size_t got = dsf.read(raw.data(), frames);   // 每通道 frames 字节（已去交错）
            // ★ 步长必须是**本次实读**的 got，不是请求的 frames ★（2026-10-26 审核 C1）
            //   `DsfReader::read` 的布局是 `[ch0: got 字节][ch1: got 字节]…`（它按 own 的 want 写，
            //   而不是按调用方的请求写）。用 frames 当步长时，只要尾部 got < frames，
            //   通道 1 就会读到 raw 里**上一块残留**的位置 ⇒ 每首 DSD 曲尾右声道错一段。
            //   同一仓库里 dop_stream.hpp 早就这么写了并留了注释，这里是漏改的两个点之一。
            hrp::io::dsf_scatter_channels(dst, raw.data(), got, ch);   // 步长 = got（见 dsf_reader.hpp 契约）
            for (unsigned c = 0; c < ch; ++c) {
                // 位序**不在这里做**（2026-10-26 审核 C2）：驱动采样类型要等 start() 后才知道，
                // 由 hrp::io::play_dsd_native 按类型映射（32 原样 / 33 反转 / 40 拒绝）。
                if (dsd_dump != nullptr && c == 0) {   // 只转通道 0（与参考实现一致，便于逐字节比对）
                    std::fwrite(dst[c], 1, got, dsd_dump);
                }
            }
            return got;
        };
        dopts.on_step = [](const std::string& s) { std::printf("  [步骤] %s\n", s.c_str()); };
        dopts.should_stop = []() { return g_interrupted.load(); };
        // ★ 收尾要恢复到哪：用**默认端点的混音率**（实测值，不是猜的）★
        //   只信"切前驱动报的值"不够：上一次会话可能把驱动留在 2.8244M（旧版本不恢复）。
        {
            std::string eerr;
            const std::vector<hrp::io::AudioEndpointInfo> eps = hrp::io::enumerate_endpoints(&eerr);
            for (const hrp::io::AudioEndpointInfo& e : eps) {
                if (e.is_default && e.mix_rate != 0) {
                    dopts.restore_rate = static_cast<double>(e.mix_rate);
                    std::printf("  收尾目标  : %u Hz（默认端点的混音率，实测）\n", e.mix_rate);
                    break;
                }
            }
            if (dopts.restore_rate == 0.0) {
                std::printf("  收尾目标  : 未知（读不到默认端点的混音率）⇒ 回退到「切前的采样率」\n");
            }
        }
        // ★ 判据钩子（2026-10-20）★ `SP_INTERRUPT_AFTER_MS=<ms>` 在播放中途把中断标志置上，
        //   用来**无人值守地**验证"native 路径能接受中断并优雅收尾"（真 Ctrl+C 由人工再验一次）。
        if (const char* iv = std::getenv("SP_INTERRUPT_AFTER_MS"); iv != nullptr && iv[0] != '\0') {
            const unsigned ms = static_cast<unsigned>(std::atoi(iv));
            std::printf("  [判据] SP_INTERRUPT_AFTER_MS=%u ⇒ %u ms 后置中断标志\n", ms, ms);
            std::thread([ms]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                g_interrupted.store(true);
            }).detach();
        }
        const hrp::io::asio::DsdNativeResult res = hrp::io::asio::play_dsd_native(dopts);
        if (dsd_dump != nullptr) { std::fclose(dsd_dump); }   // ★ 必须在 play 之后 ★
        std::printf("\n=== 结果（ASIO native DSD）===\n");
        std::printf("驱动        : %s\n", res.driver_name.c_str());
        std::printf("DSD 率      : %.0f Hz（请求 2822400 = 载体率 176400 × 16）\n", res.actual_rate);
        std::printf("采样类型    : %s（ASIOSampleType %ld）\n", res.sample_type_name.c_str(), res.sample_type);
        std::printf("缓冲        : %ld 字节/通道\n", res.buffer_frames);
        std::printf("回调/写出   : %llu 次 / %llu 字节（每通道合计）\n",
                    static_cast<unsigned long long>(res.callbacks),
                    static_cast<unsigned long long>(res.frames_written));
        // ★ D-2 实测：驱动时钟 vs 我们送出的位率（两条都要 ≈ 2.8224 Mbit/s 才是满速 DSD64）★
        //   驱动在 DSD 模式下把**1 个样本算成 1 个 DSD 位** ⇒ 样本/秒 直接就是 bit/s（不要再 ×8）。
        std::printf("样本时钟    : 驱动 %.3f Mbit/s；我们 %.3f Mbit/s ⇒ %s\n",
                    res.driver_rate / 1.0e6, res.our_rate / 1.0e6,
                    (res.driver_vs_written > 0.9 && res.driver_vs_written < 1.1) ? "一致（1 样本 = 1 DSD 位）"
                                                                                : "★ 不一致 ★");
        std::printf("             驱动/写入 = %.3f（应为 ≈1；≈2 说明只喂了一半；DSD64 = 2.8224 Mbit/s）\n",
                    res.driver_vs_written);
        if (res.interrupted) {
            std::printf("结束方式   : 用户中断（Ctrl+C；中断点之前的数据是完整的）\n");
        }
        // ★ 收尾见证（不变量 3）：设备必须被还回去，否则系统停在 DSD 上 ★
        std::printf("收尾        : IO 格式回读 = %s、采样率回读 = %.0f Hz（切前 %.0f Hz、目标 %.0f Hz）⇒ %s\n",
                    res.io_format_name_after.c_str(), res.rate_after, res.rate_before, res.restore_target,
                    res.restored ? "已释放" : "★ 未恢复 ★");
        const bool ok = res.ok && res.restored;
        std::printf("判定        : %s\n", ok ? "PASS" : "FAIL");
        if (!res.note.empty()) {
            std::printf("说明        : %s\n", res.note.c_str());
        }
        if (!res.ok) { std::printf("原因        : %s\n", res.error.c_str()); }
        else if (!res.restored) {
            std::printf("原因        : 收尾没有把驱动还回 PCM（不变量 2/3：不能把设备留在 DSD 状态）\n");
        }
        return ok ? 0 : 1;
    }

    popt.should_stop = []() { return g_interrupted.load(); };
    popt.on_step = [](const std::string& s) {
        std::printf("  [步骤] %s\n", s.c_str());
        std::fflush(stdout);
    };

    // ★ 整段 ASIO 会话放在**一个工作线程**里跑，主线程只给"打开"阶段设上限 ★
    //   （2026-10-23，计划 §1.3 的 E 条落地）
    //   为什么不能只给 init() 套 bounded_call：ASIO 驱动是 COM 对象，
    //   CoCreateInstance / init / createBuffers / start 必须在**同一个线程**里完成；
    //   bounded_call 是"另开一个线程跑一次"，那样反而是跨线程用驱动。
    //   所以正确做法是反过来：会话整体在一个线程，主线程只等 on_opened 这个里程碑。
    //   超时 ⇒ 明确失败并说明卡在**哪一步**（on_step 最后一次的文本），而不是无声卡死。
    struct OpenGate {
        std::mutex mu;
        std::condition_variable cv;
        bool opened = false;
        bool finished = false;
    };
    auto gate = std::make_shared<OpenGate>();
    std::string last_step;
    popt.on_opened = [gate]() {
        std::lock_guard<std::mutex> lk(gate->mu);
        gate->opened = true;
        gate->cv.notify_all();
    };
    auto last_step_mu = std::make_shared<std::mutex>();
    popt.on_step = [gate, last_step_mu, &last_step](const std::string& s) {
        {
            std::lock_guard<std::mutex> lk(*last_step_mu);
            last_step = s;
        }
        std::printf("  [步骤] %s\n", s.c_str());
        std::fflush(stdout);
    };

    hrp::io::asio::PcmPlaybackResult res;
    std::thread session([&]() {
        res = hrp::io::asio::play_pcm(fill, static_cast<long>(channels), popt);
        std::lock_guard<std::mutex> lk(gate->mu);
        gate->finished = true;
        gate->cv.notify_all();
    });

    bool open_timed_out = false;
    {
        std::unique_lock<std::mutex> lk(gate->mu);
        if (opt.device_timeout_ms != 0) {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(opt.device_timeout_ms);
            while (!gate->opened && !gate->finished) {
                if (gate->cv.wait_until(lk, deadline) == std::cv_status::timeout) { break; }
            }
            open_timed_out = (!gate->opened && !gate->finished);
        } else {
            gate->cv.wait(lk, [&]() { return gate->opened || gate->finished; });
        }
    }
    if (open_timed_out) {
        std::string where;
        {
            std::lock_guard<std::mutex> lk(*last_step_mu);
            where = last_step;
        }
        std::printf("\n=== 明确失败：ASIO 打开阶段超时 ===\n");
        std::printf("卡在       : %s\n", where.empty() ? "（驱动连第一步都没回报）" : where.c_str());
        std::printf("上限       : %u ms（--device-timeout-ms 可调，0 = 不设上限）\n", opt.device_timeout_ms);
        std::printf("处置       : 会话线程留在驱动里无法安全中断（COM 对象不能跨线程释放），"
                    "进程退出时一并结束\n");
        // ★ 不能 detach 后正常返回（2026-10-26 审核 C5）★
        //   会话线程是 `[&]` 捕获：`res`、`fill` 捕获的 `&buf`/`&planar`/`last_step` 都在
        //   `run_asio` 的栈帧上。detach 之后函数返回，栈帧销毁；若驱动稍后从打开调用
        //   里返回，线程会继续写这些已销毁的对象 ⇒ use-after-free。
        //   而 main 在退出前还要 finish() 写报告、跑析构，这段时间足够长。
        //   处置：与其它"设备超时"路径一致 —— 打印原因后 _Exit（进程一结束端点即释放，
        //   栈帧不会被任何线程再碰到）。
        device_timeout_abort("ASIO 打开阶段", opt.device_timeout_ms);
        return 1;
    }
    session.join();

    std::printf("\n=== 结果（ASIO）===\n");
    std::printf("ASIO 驱动  : %s（注册表名 %s）\n", res.driver_name.c_str(),
                res.registry_name.c_str());
    std::printf("采样率     : 请求 %.0f Hz → 读回 %.0f Hz\n", res.requested_rate, res.actual_rate);
    std::printf("采样类型   : %s（ASIOSampleType %ld）\n", res.sample_type_name.c_str(),
                res.sample_type);
    const double rate_streaming = res.actual_rate_streaming;
    const bool rate_checked = (rate_streaming > 0.0);
    const bool rate_ok = (!rate_checked) || (rate_streaming == res.requested_rate);
    if (res.io_format_query_ok) {
        std::printf("总线 IO 格式: %s（驱动回读 ASIOFuture(kAsioGetIoFormat) = %ld）%s\n",
                    res.io_format_name.c_str(), res.io_format_type,
                    res.io_format_type == 0
                        ? "   ← 本项目只发 PCM（不做 DSD/DoP/SDM），所以不请求切换格式"
                        : "");
    } else {
        std::printf("总线 IO 格式: 无法回读（%s）\n", res.io_format_error.c_str());
    }
    std::printf("采样率回读 : 设置后 %.0f Hz；**流运行后 %.0f Hz**%s\n", res.actual_rate,
                rate_streaming,
                rate_checked ? (rate_ok ? "   ← 与请求一致" : "   ← ★与请求不符★") : "（驱动未提供）");
    if (!rate_ok) {
        std::printf(
            "  ★ 驱动把采样率停在 %.0f Hz，而源是 %.0f Hz ⇒ 源样值会被按错误速率播放（变调）。\n"
            "    本项目**不做重采样**（那是 M3 升频的事），所以这属于「要么等于源格式，要么明确失败」"
            "里的后者。\n",
            rate_streaming, res.requested_rate);
    }
    std::printf("缓冲       : %ld 帧（驱动给：min %ld / max %ld / 优选 %ld）\n", res.buffer_frames,
                res.min_buffer, res.max_buffer, res.preferred_buffer);
    std::printf("通道       : %ld\n", res.channels);
    std::printf("回调       : %llu 次；写入 %llu 帧；源产出 %llu 帧\n",
                static_cast<unsigned long long>(res.callbacks),
                static_cast<unsigned long long>(res.frames_written),
                static_cast<unsigned long long>(res.frames_from_source));
    std::printf("欠载       : %llu 次\n", static_cast<unsigned long long>(res.underruns));
    // ★ 传输"点着"过程与通道注册数（2026-10-29）★ 0 回调时这两项是唯一线索：
    //   注册输入 0 个 / outputReady 一次没成功 ⇒ 驱动侧传输前提没满足（MOTU 就是这样）。
    std::printf("注册输入   : %ld 个（只注册不使用）\n", res.input_channels_registered);
    std::printf("outputReady : 成功 %ld 次，失败 %ld 次%s\n", res.output_ready_ok,
                res.output_ready_err,
                (res.output_ready_ok == 0 && res.output_ready_err == 0)
                    ? "（start 后没轮到调用 —— 一上来就收到回调，正常）"
                    : "");
    if (res.driver_vs_written > 0.0) {
        std::printf("样本时钟   : 驱动/写入 = %.6f（≈1 说明单位一致；8 说明少写 8 倍）\n",
                    res.driver_vs_written);
    } else {
        std::printf("样本时钟   : 驱动未提供（ASIOGetSamplePosition 不可用）\n");
    }
    if (!res.dump_path.empty() || !res.dump_error.empty()) {
        if (!res.dump_error.empty()) {
            std::printf("内容转储   : 失败 —— %s\n", res.dump_error.c_str());
        } else {
            std::printf("内容转储   : %s（%llu 字节）\n", res.dump_path.c_str(),
                        static_cast<unsigned long long>(res.dump_bytes));
        }
    } else {
        std::printf("内容转储  : 未要求 —— 它是**环境变量**（不是命令行参数）。要转储请：PowerShell `$env:SP_DUMP_PCM=<路径>`；cmd `set SP_DUMP_PCM=<路径>`\n");
    }
    if (!res.note.empty()) {
        std::printf("说明       : %s\n", res.note.c_str());
    }
    const bool source_complete =
        res.interrupted || (source_limit == 0) || (src.produced() >= source_limit) ||
        (src.frame_count_known() && src.produced() >= src.frame_count());
    const bool pass = res.ok && source_complete && rate_ok;
    if (!rate_ok) {
        std::printf("结束方式   : 采样率不符（驱动 %.0f Hz / 请求 %.0f Hz）\n", rate_streaming,
                    res.requested_rate);
    }
    if (res.stalled) {
        std::printf("结束方式   : 看门狗触发（驱动没有回调，流没有真正跑起来）\n");
    } else if (res.interrupted) {
        std::printf("结束方式   : 用户中断（Ctrl+C；中断点之前的数据是完整的）\n");
    } else {
        // ★ 区分"截断/损坏"与"正常结束"（2026-10-26 审核 C4）★ FLAC 中途坏帧时
        //   dr_flac 会静默跳过，只表现为**变短** ⇒ 这里必须把"少读"说成可能损坏。
        const bool short_src = src.ended_short();
        std::printf("结束方式   : %s\n",
                    short_src ? "源提前结束（★ 可能损坏：声明帧数没读满）"
                              : (source_complete ? "已播完" : "提前结束（异常）"));
    }
    std::printf("判定       : %s\n", pass ? "PASS（无欠载、数据已完整送出）" : "FAIL");
    if (!pass && !res.error.empty()) {
        std::printf("原因       : %s\n", res.error.c_str());
    }

    rep.put("mode", "asio");
    rep.put("kind", src.kind());
    rep.put("source_rate", std::to_string(rate));
    rep.put("source_channels", std::to_string(channels));
    rep.put("source_bits", std::to_string(src.bits()));
    rep.put_u("source_frames", static_cast<unsigned long long>(src.frame_count()));
    rep.put("driver_name", res.driver_name);
    rep.put("registry_name", res.registry_name);
    rep.put_d("requested_rate", res.requested_rate, 0);
    rep.put_d("actual_rate", res.actual_rate, 0);
    rep.put_d("actual_rate_streaming", res.actual_rate_streaming, 0);
    rep.put_b("rate_checked", rate_checked);
    rep.put_b("rate_ok", rate_ok);
    rep.put_i("can_sample_rate_result", res.can_sample_rate_result);
    rep.put_i("set_sample_rate_result", res.set_sample_rate_result);
    rep.put_b("set_sample_rate_called", res.set_sample_rate_called);
    rep.put_i("sample_type", res.sample_type);
    rep.put("sample_type_name", res.sample_type_name);
    rep.put_b("io_format_query_ok", res.io_format_query_ok);
    rep.put_i("io_format_type", res.io_format_type);
    rep.put("io_format_name", res.io_format_name);
    if (!res.io_format_error.empty()) {
        rep.put("io_format_error", res.io_format_error);
    }
    rep.put_i("buffer_frames", res.buffer_frames);
    rep.put_i("channels", res.channels);
    rep.put_u("callbacks", res.callbacks);
    rep.put_u("frames_written", res.frames_written);
    rep.put_u("frames_from_source", res.frames_from_source);
    rep.put_u("source_produced", static_cast<unsigned long long>(src.produced()));
    rep.put_u("underruns", res.underruns);
    rep.put_d("driver_vs_written", res.driver_vs_written, 6);
    rep.put_b("interrupted", res.interrupted);
    rep.put_b("stalled", res.stalled);
    // ★ 零回调的现场证据（2026-10-29）★ 用 ASCII 键：脚本不必依赖中文输出、不受控制台编码影响
    rep.put_i("inputs_registered", res.input_channels_registered);
    rep.put_i("outputs_registered", res.output_channels_registered);
    rep.put_i("output_ready_ok", res.output_ready_ok);
    rep.put_i("output_ready_err", res.output_ready_err);
    rep.put_i("asio_message_total", res.asio_message_total);
    rep.put_i("asio_message_timeinfo", res.asio_message_timeinfo);
    rep.put_i("asio_message_timecode", res.asio_message_timecode);
    rep.put_i("first_output_channel", res.first_output_channel);
    rep.put_i("clock_sources", res.clock_sources);
    rep.put_i("clock_query_result", res.clock_query_result);
    rep.put_i("settle_ms_used", res.settle_ms_used);
    rep.put_b("prewarm_used", res.prewarm_used);
    rep.put_i("prewarm_rate", static_cast<long>(res.prewarm_rate));
    rep.put_i("prewarm_lock_ms_used", res.prewarm_lock_ms_used);
    rep.put_u("underruns", res.underruns);
    rep.put("dump_path", res.dump_path);
    rep.put_u("dump_bytes", res.dump_bytes);
    return pass ? 0 : 1;
}

}  // namespace

// ★ 版本号来自构建系统（2026-10-26 审核 C12）★ 唯一来源是 CMakeLists 的 SP_VERSION_MAJOR/MINOR；
//   以前这里写死 "v0.4"，与发布包（v0.8-…）对不上，二进制自报的版本没法用来确认身份。
#ifndef SP_VERSION_STR
#define SP_VERSION_STR "v0.0"   // 只用 cmake 构建；直接编译单文件时才落到这里
#endif
constexpr const char* kVersionStr = SP_VERSION_STR;

int main(int argc, char** argv) {
    // ★ stdout 关缓冲 ★：管道/重定向下默认是块缓冲，进程被中断会把输出整段丢掉
    // （实测教训：一次 163 秒的 ASIO 播放被中断后，控制台上只剩一行"=== 播放（ASIO）==="）。
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    ::SetConsoleCtrlHandler(&console_ctrl_handler, TRUE);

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
    // ★ ASIO 的 sysRef 用控制台窗口（2026-10-29）★ 参考探针传的就是 GetConsoleWindow()。
    //   重定向到管道时仍返回控制台句柄；无控制台（服务/计划任务）时是 0 = nullptr，与以前一致。
    opt.host_window = ::GetConsoleWindow();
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
        } else if (a == "--version" || a == "-V") {
            // ★ 二进制自证身份（2026-10-21 加）★ 目的：一眼分清"这是不是支持 .dsf 的那一版"。
            std::printf("SimplePlayer %s\n", kVersionStr);
            std::printf("  支持格式    : WAV（RIFF）、FLAC（fLaC）、DSF（DSD ）\n");
            std::printf("  DSD 路径    : 默认 native（ASIO）；DoP 需 --dop（DoP over ASIO 用 --dop --asio）\n");
            std::printf("  构建        : %s %s\n", __DATE__, __TIME__);
            std::printf("  二进制大小  : 见文件属性；与包内 SHA256SUMS.txt 对照即可确认是不是同一个包\n");
            return 0;
        } else if (a == "--list") {
            opt.list = true;
} else if (a == "--dsf-info" && i + 1 < argc) {
            opt.dsf_info = argv[++i];
        } else if (a == "--dump-dop" && i + 1 < argc) {
            opt.dump_dop = argv[++i];
        } else if (a == "--dump-frames" && i + 1 < argc) {
            opt.dump_frames = std::strtoull(argv[++i], nullptr, 10);
        } else if (a == "--json") {
            opt.json = true;
        } else if (a == "--asio") {
            opt.asio = true;
        } else if (a == "--gain") {
            opt.gain_db = std::atof(next(i, "--gain").c_str());
        } else if (a == "--dop") {
            opt.dop = true;
        } else if (a == "--asio-lock-ms") {
            // 预热里等硬件锁时钟的毫秒数（MOTU 实测约 3 秒；0 = 不等）
            opt.asio_lock_ms = std::atoi(next(i, "--asio-lock-ms").c_str());
        } else if (a == "--asio-settle-ms") {
            // 切率后等设备稳定的毫秒数（MOTU 实测约 3 秒；0 = 不等，排障用）
            opt.asio_settle_ms = std::atoi(next(i, "--asio-settle-ms").c_str());
        } else if (a == "--asio-register-all") {
            // 排障用：把整条输出总线都注册给驱动（未选中的通道写静音）
            opt.asio_register_all = true;
        } else if (a == "--asio-no-inputs") {
            // 排障用：不注册输入通道（A/B 对比）
            opt.asio_no_inputs = true;
        } else if (a == "--asio-port" || a == "--port") {
            opt.asio_port = next(i, "--asio-port");
        } else if (a == "--driver") {
            opt.asio_driver = next(i, "--driver");
        } else if (a == "--report") {
            opt.report_path = next(i, "--report");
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
        } else if (a == "--stall-ms") {
            opt.stall_ms =
                static_cast<unsigned>(std::strtoul(next(i, "--stall-ms").c_str(), nullptr, 10));
        } else if (a == "--taps-per-phase") {
            const std::string v = next(i, "--taps-per-phase");
            const unsigned n = static_cast<unsigned>(std::strtoul(v.c_str(), nullptr, 10));
            if (n < 128 || n > 512 || (n % 2) != 0) {
                std::fprintf(stderr,
                             "  --taps-per-phase 只接受 128..512 的偶数（收到：%s）——\n"
                             "  它是通带宽度/过渡带/MAC 的唯一旋钮；太小会让通带被砍（S1 会拒绝）\n",
                             v.c_str());
                return 2;
            }
            opt.taps_per_phase = n;
        } else if (a == "--src") {
            const std::string v = next(i, "--src");
            if (!hrp::io::parse_src_tier(v, &opt.src_tier)) {
                std::fprintf(stderr, "  --src 只接受 off|2x|4x|8x|16x|auto（收到：%s）\n", v.c_str());
                return 2;
            }
        } else if (a == "--device-timeout-ms") {
            opt.device_timeout_ms = static_cast<unsigned>(
                std::strtoul(next(i, "--device-timeout-ms").c_str(), nullptr, 10));
        } else if (!a.empty() && a[0] == '-') {
            std::fprintf(stderr, "  无法识别的参数：%s\n", a.c_str());
            return 2;
        } else {
            positional.push_back(a);
        }
    }
    if (!opt.dsf_info.empty()) {
        return do_dsf_info(opt);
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

    Report rep;
    rep.put("tool", "simpleplayer");
    rep.put("report_version", "1");
    rep.put("mode", "wasapi");
    // 统一收尾：**任何**退出路径都写报告 —— 判据脚本因此总能拿到机器可读的结论
    // （否则"被拒"这种失败路径反而没有报告，脚本只能回去匹配中文，等于白改）。
    // 设备调用超时：能写报告就写，然后立刻退出（见 device_timeout_abort 的说明）
    auto abort_device_timeout = [&](const char* what) {
        rep.put_b("device_timeout", true);
        rep.put("verdict", "FAIL");
        rep.put("exit_code", "1");
        rep.put("error", std::string("设备/引擎在 ") + std::to_string(opt.device_timeout_ms) +
                             " ms 内没有响应（" + what + "）");
        std::string werr;
        (void)write_report(opt.report_path, rep, &werr);
        device_timeout_abort(what, opt.device_timeout_ms);
    };
    auto finish = [&](int code, const std::string& why) {
        if (!why.empty()) {
            rep.put("error", why);
        }
        rep.put("verdict", code == 0 ? "PASS" : "FAIL");
        rep.put("exit_code", std::to_string(code));
        std::string werr;
        if (!write_report(opt.report_path, rep, &werr)) {
            std::fprintf(stderr, "  %s\n", werr.c_str());
        }
        return code;
    };

    // ---- ① 解析文件（重活前置）----
    // ★ 横幅要能自证身份（2026-10-21 修）★ 原来这里写死 "M2"，于是**M4 之后的二进制**
    //   和旧二进制在输出上分不出来 —— 用户把旧 exe 拷到另一台机器，看到的还是"M2"。
    //   现在写出：支持哪些格式 + 构建日期。进一步确认用 `--version`。
    std::printf("=== SimplePlayer %s（WAV/FLAC/DSF；DSD 默认 native）===\n", kVersionStr);
    std::printf("构建      : %s %s\n", __DATE__, __TIME__);
    std::printf("源文件    : %s\n", opt.path.c_str());
    std::fflush(stdout);
    StagedSource src;
    std::string err;
    if (!src.open(opt.path, &err)) {
        std::fprintf(stderr, "  打不开或格式不支持：%s\n", err.c_str());
        return finish(1, err);
    }

    // ★ M4：DoP 流不是音频，**绝不能被重采样** ⇒ 明确失败（不静默忽略用户请求）★
    if (src.kind() == "DSF/DoP" && opt.src_tier != hrp::io::SrcTier::Off) {
        std::fprintf(stderr,
                     "  ★ 拒绝：.dsf 走 DoP（装成 24 位 PCM 的 1 位流），不能重采样 ✗\n"
                     "    DoP 的 16 个 1 位样本/帧被当成音频升频后会毁掉流 ⇒ 请用 --src off（或直接去掉 --src）\n");
        return 2;
    }

    // ★ DSD 上**忽略**软件音量（2026-10-21 口径变更：直接退出不友好）★
    //   为什么不能"顺手乘一下"：DSD 是 **1 位流** —— native 的"样值"是 1 位（改密度等于重调制），
    //   DoP 的"样值"是**打包后的 24 位字**（最高字节是标记 + 低 16 位是载荷）。
    //   乘任何增益都会：
    //     · native：改变 1 位流密度 ⇒ 等价于重调制（SDM 的事，本项目明确不做）；
    //     · DoP：**毁掉标记与载荷** ⇒ DAC 立刻掉出 DoP 锁 ⇒ 听感"间隔的蜂鸣/噪声"（已实测）。
    //   ⇒ 现在**不退出**，而是把增益置 0（真旁通）+ **明确自报**（不变量 3：忽略也要说出来）。
    if (src.kind() == "DSF/DoP" && opt.gain_db != 0.0) {
        std::printf(
            "音量      : **已忽略** --gain %.1f dB —— DSD 是 1 位流，软件音量必须重调制（SDM），"
            "本项目不做。\n"
            "            保持**直出**（与源逐位相同）。要调音量请在后端（DAC / 前级 / 功放）。\n",
            opt.gain_db);
        opt.gain_db = 0.0;   // 真旁通：GainStage 不会被启用
    }

    // ★ 2026-10-20：`.dsf` 的**默认路径改成 native（ASIO）** ★
    //   理由（实测，不是偏好）：本机同款卡不识别 DoP 标记 ⇒ DoP 当普通 PCM 解 ⇒ 满幅噪声。
    //   把这条会出噪声的路径设成默认，等于违反不变量 2。DoP 仍可用，但要显式 `--dop`。
    if (src.kind() == "DSF/DoP" && !opt.dop && !opt.asio) {
        std::printf(
            "默认路径  : native DSD（ASIO）—— 少一层封装、直推 DSD。（DoP 也可用：显式 --dop）\n"
            "            2026-10-21 真机实测：按 DoP v1.1 规范打包后，面板显示 \"176k DoP\" ⇒ 设备认 DoP。\n");
        opt.asio = true;
    }
    std::printf("源格式    : %u Hz / %u ch / %u 位（%s，%zu 帧%s）\n", src.rate(), src.channels(),
                src.bits(), src.kind().c_str(), src.frame_count(),
                src.frame_count_known() ? "" : "，流式未知");

    // ★ `--dop` 的实情自报（不变量 3）★
    //   软件**无法**判断设备是否真的识别 DoP 标记 —— 这一点旧仓库在同款卡上已经确认过。
    if (src.kind() == "DSF/DoP" && opt.dop) {
        std::printf(
            "DoP 布局  : DoP v1.1 规范 —— 24 位字 = [标记(最高 8 位) | DSD 16 位]，0x05/0xFA 逐帧交替。\n"
            "            判据看 DAC 面板：显示 DoP/DSD 即识别成功；仍停在 176.4k PCM 说明该设备不做 DoP。\n");
    }
    const double file_seconds =
        (src.frame_count_known() && src.rate() > 0)
            ? static_cast<double>(src.frame_count()) / static_cast<double>(src.rate())
            : 0.0;
    if (file_seconds > 0.0) {
        std::printf("文件时长  : %.1f 秒（整曲播放需要这么久；--seconds 可限时）\n", file_seconds);
    }

    // ---- ② ASIO 分支 ----
    if (opt.asio) {
        if (opt.dry_run) {
            std::printf("模式      : --dry-run（ASIO：不打开驱动、不播放）\n");
            std::printf("判定      : PASS（解析完成）\n");
            rep.put("mode", "asio-dry-run");
            return finish(0, "");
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
        // ★ 输出端口解析（2026-10-29）★ 必须在播放之前：解析失败要**明确退出**，
        //   不能悄悄回退到通道 0（那等于替用户换了输出）。
        {
            std::string perr;
            if (!resolve_asio_port(opt.asio_port, opt, &perr)) {
                std::fprintf(stderr, "  端口解析失败：%s\n", perr.c_str());
                return 2;
            }
            if (!opt.asio_port_name.empty()) {
                std::printf("  输出端口  : %s（ch %ld 起）\n", opt.asio_port_name.c_str(),
                            opt.first_output_channel + 1);
                std::fflush(stdout);
            }
        }
        std::printf("\n=== 播放（ASIO）===\n");
        std::fflush(stdout);
        return finish(run_asio(src, opt, rep), err);
    }

    // ---- ③-a SRC 目标选择（M3）----
    // 档位不是 Off 时，先按**设备能力**决定升到哪个率、用什么容器，再去协商。
    // 探测是自包含的 COM 调用 ⇒ 用 bounded_call 设上限（见 README §6 的设备卡死一条）。
    hrp::io::SrcTarget target;
    const bool src_on = (opt.src_tier != hrp::io::SrcTier::Off);
    bool src_active = false;   // 档位启用**且**目标率 != 源率（否则是真旁通）
    if (src_on) {
        hrp::io::EndpointCapabilities caps;
        if (!hrp::core::bounded_call(opt.device_timeout_ms, [&]() {
                caps = hrp::io::probe_endpoint_capabilities(opt.device_id);
            })) {
            abort_device_timeout("探测端点独占能力（--src 需要它来定目标率）");
        }
        if (!caps.probed) {
            std::fprintf(stderr, "  探测端点能力失败：%s\n", caps.error.c_str());
            return finish(1, caps.error);
        }
        target = hrp::io::choose_src_target(caps.exclusive_supported, src.rate(), opt.src_tier);
        if (!target.ok) {
            std::fprintf(stderr, "  SRC 目标选择失败：%s\n", target.error.c_str());
            return finish(1, target.error);
        }
        // ★ 真旁通 ★：档位选了，但目标率 == 源率 ⇒ **不进入 SRC 级**（不建滤波器、不卷积、不延迟）。
        // 规范见 README §0「关闭 = 真旁通」；`SrcStream` 也会在 ratio == 1 时自行旁通，
        // 这里是**上层**的同一判断（自报里必须能看出"档位选了但实际是旁通"）。
        src_active = (target.rate != src.rate());
        std::printf("SRC 档位  : %s\n", hrp::io::src_tier_name(opt.src_tier));
        std::printf("SRC 目标  : %u Hz / %u 位容器 / %u 位有效（比值 %u/%u）\n", target.rate,
                    target.bits, target.valid_bits, target.ratio_l, target.ratio_m);
        if (!target.note.empty()) {
            std::printf("SRC 说明  : %s\n", target.note.c_str());
        }
        if (!src_active) {
            std::printf("SRC 旁通  : 目标率 == 源率（%u Hz）⇒ **真旁通**：不建滤波器、不卷积、不引入延迟\n",
                        src.rate());
        }
    }

    // ---- ③-a-2 缓冲检查（以实时性换精度）----
    // ★ 用户口径（2026-10-19）★：SRC 是"先处理再推流"，而**播放对实时性的要求远低于录音**
    // ⇒ 采取**以实时性换精度**的方向：宁可加缓冲，也不为了压低延迟去牺牲精确多相
    //（"整数起算点"那条约束冲突的取舍就在这里）。
    // SRC 需要先攒够 `taps_per_phase` 个**输入**样本才能产出第一个输出（线性相位 FIR 的前瞻）。
    // 请求的缓冲（0 = 默认 40 ms）不足以覆盖"前瞻 ×2 + 10 ms 余量"时，**自动增大并自报**。
    unsigned buffer_ms = opt.buffer_ms;
    if (src_active) {
        const double lookahead_ms = static_cast<double>(opt.taps_per_phase) /
                                    static_cast<double>(src.rate()) * 1000.0;
        const double need_ms = lookahead_ms * 2.0 + 10.0;
        const double have_ms = (buffer_ms == 0) ? 40.0 : static_cast<double>(buffer_ms);
        if (have_ms < need_ms) {
            buffer_ms = static_cast<unsigned>(need_ms + 0.5);
            std::printf("缓冲自动增大: %.1f ms → %u ms（SRC 前瞻 %.2f ms 需要覆盖；"
                        "宁可加缓冲也不牺牲精确多相）\n", have_ms, buffer_ms, lookahead_ms);
        } else {
            std::printf("缓冲检查  : SRC 前瞻 %.2f ms ≪ 缓冲 %.1f ms ⇒ 不需要增大\n",
                        lookahead_ms, have_ms);
        }
        rep.put("src_lookahead_ms", std::to_string(lookahead_ms));
        // 实际生效的缓冲（0 表示用默认 40 ms）—— 放在检查**之后**报，否则会写成 0
        rep.put("src_buffer_ms", std::to_string(buffer_ms == 0 ? 40u : buffer_ms));
    }

    // ---- ③ WASAPI 独占：协商 ----
    hrp::io::OutputConfig want;
    want.device_id = opt.device_id;
    want.sample_rate = src_active ? target.rate : src.rate();
    want.channels = src.channels();
    want.bits = src_active ? target.bits : src.bits();
    want.valid_bits = src_active ? target.valid_bits : 0;
    want.is_float = false;
    want.buffer_ms = buffer_ms;

    // ★ 请求格式一确定就写进报告 ★：任何失败路径（含 --strict-format 的预检失败）都应能读到它 ——
    // 这条是被判据逼出来的：预检失败早于原先写报告的位置，判据就读不到 requested_bits 了。
    // ★ SRC 自报（不变量 3）★ 档位 / 目标率 / 比值 / 代价说明
    rep.put("src_tier", hrp::io::src_tier_name(opt.src_tier));
    rep.put_b("src_enabled", src_active);
    rep.put_b("src_bypass", src_on && !src_active);
    if (src_on && !src_active) {
        rep.put("src_note", "档位已选但目标率 == 源率 ⇒ 真旁通（不进入 SRC 级）");
    }
    if (src_on) {
        rep.put_u("src_target_rate", target.rate);
        rep.put("src_ratio", std::to_string(target.ratio_l) + "/" + std::to_string(target.ratio_m));
        if (!target.note.empty()) { rep.put("src_note", target.note); }
    }
    rep.put("requested_rate", std::to_string(want.sample_rate));
    rep.put("requested_channels", std::to_string(want.channels));
    rep.put("requested_bits", std::to_string(want.bits));
    rep.put_b("strict_format", opt.strict_format);

    hrp::io::OutputConfig chosen = want;
    std::string note;
    if (opt.strict_format) {
        std::printf("请求格式  : %u Hz / %u ch / %u 位（--strict-format：不做退让）\n",
                    want.sample_rate, want.channels, want.bits);
        // 这条路不经过协商，所以补一次**自包含**的设备预检：设备卡住时在这里就能超时退出，
        // 而不是卡在下面那个无法加超时的 open() 里（原因见 open 前的注释）。
        bool probed = false;
        if (!hrp::core::bounded_call(opt.device_timeout_ms, [&]() {
                probed = hrp::io::exclusive_format_supported(opt.device_id, want.sample_rate,
                                                             want.channels, want.bits, false, 0);
            })) {
            abort_device_timeout("设备预检（IAudioClient::IsFormatSupported）");
        }
        if (!probed) {
            std::fprintf(stderr, "  设备预检不接受该格式（--strict-format：不做退让；未进入 Initialize）\n");
            return finish(1, "设备预检不接受请求的格式（IAudioClient::IsFormatSupported 返回不支持）");
        }
    } else {
        hrp::io::ChosenOutput c;
        if (!hrp::core::bounded_call(opt.device_timeout_ms,
                                     [&]() { c = hrp::io::choose_output_format(want); })) {
            abort_device_timeout("格式协商（读端点独占支持）");
        }
        if (!c.ok) {
            std::fprintf(stderr, "  格式协商失败：%s\n", c.error.c_str());
            return finish(1, c.error);
        }
        chosen = c.config;
        note = c.note;
        std::printf("请求格式  : %u Hz / %u ch / %s\n", want.sample_rate, want.channels,
                    format_desc(want.bits, want.valid_bits).c_str());
        std::printf("协商结果  : %u Hz / %u ch / %s%s\n", chosen.sample_rate, chosen.channels,
                    format_desc(chosen.bits, chosen.valid_bits).c_str(),
                    note.empty() ? "   ← 与请求一致" : "");
        if (!note.empty()) {
            std::printf("退让说明  : %s\n", note.c_str());
        }
    }
    // ---- ③-b SRC 级准备（用**协商后**的实际输出率）----
    // 协商可能退让；退让了就必须按实际率配 SRC，否则比值与设备不符。
    hrp::dsp::SrcStream sstream;
    if (src_active) {
        hrp::dsp::ResamplerConfig scfg;
        scfg.in_rate = static_cast<double>(src.rate());
        scfg.out_rate = static_cast<double>(chosen.sample_rate);
        scfg.taps_per_phase = opt.taps_per_phase;
        scfg.attenuation_db = 160.0;
        scfg.phases = 0;   // 自动：按最简有理比取 L（S2）
        std::string serr;
        // 单次向源侧要多少帧：与 ASIO 路径同一个口径（8192 帧，见 run_asio 的 kBlock）
        constexpr std::size_t kSrcPull = 8192;
        if (!sstream.prepare(scfg, src.channels(), kSrcPull, &serr)) {
            std::fprintf(stderr, "  SRC 准备失败：%s\n", serr.c_str());
            return finish(1, serr);
        }
        const hrp::dsp::DesignMetrics& m = sstream.metrics();
        std::printf("SRC 设计  : %zu 相 × %zu 抽头（表长 %zu）%s\n", m.phases, m.taps_per_phase,
                    m.table_length,
                    m.exact_phases ? "，精确多相（无插值误差）" : "，**相位插值**（有量化误差）");
        std::printf("SRC 指标  : 通带 %.0f Hz / 过渡带 %.0f Hz / 阻带 %.2f dB（请求 %.0f）\n",
                    m.pass_edge_hz, m.transition_hz, m.achieved_stop_db, m.attenuation_db);
        if (m.latency_fraction_us > 0.0) {
            std::printf("SRC 延迟  : 整数样本对齐 0；残余分数延迟 %.4f 样本（%.2f µs）\n",
                        m.latency_fraction_input, m.latency_fraction_us);
        }
    }

    if (src_active) {
        const hrp::dsp::DesignMetrics& m = sstream.metrics();
        rep.put_u("src_phases", m.phases);
        rep.put_b("src_exact_phases", m.exact_phases);
        rep.put_u("src_table_length", m.table_length);
        rep.put_u("src_taps_per_phase", m.taps_per_phase);
        rep.put("src_pass_edge_hz",
                std::to_string(static_cast<long long>(m.pass_edge_hz + 0.5)));
        rep.put("src_transition_hz",
                std::to_string(static_cast<long long>(m.transition_hz + 0.5)));
        rep.put("src_stop_db", std::to_string(m.achieved_stop_db));
        rep.put("src_latency_fraction_us", std::to_string(m.latency_fraction_us));
        if (const hrp::dsp::Resampler* rs = sstream.resampler()) {
            rep.put_u("src_lookahead_frames", rs->lookahead_frames());
        }
    }

    const bool bypass = (chosen.sample_rate == src.rate()) && (chosen.channels == src.channels()) &&
                        (chosen.bits == src.bits()) && (chosen.valid_bits == 0) && !chosen.is_float;
    std::printf("是否旁通  : %s\n", yes_no(bypass));

    if (opt.dry_run) {
        std::printf("模式      : --dry-run（不打开设备、不播放）\n");
        std::printf("判定      : PASS（解析与协商完成）\n");
        rep.put("mode", "wasapi-dry-run");
        rep.put("kind", src.kind());
        rep.put("source_rate", std::to_string(src.rate()));
        rep.put("source_channels", std::to_string(src.channels()));
        rep.put("source_bits", std::to_string(src.bits()));
        rep.put("requested_rate", std::to_string(want.sample_rate));
        rep.put("requested_bits", std::to_string(want.bits));
        rep.put("negotiated_rate", std::to_string(chosen.sample_rate));
        rep.put("negotiated_bits", std::to_string(chosen.bits));
        rep.put("negotiated_valid_bits", std::to_string(chosen.valid_bits));
        rep.put_b("bypass", bypass);
        return finish(0, "");
    }

    // ---- ④ 打开设备 ----
    std::printf("  [步骤] 打开输出设备（独占模式）…\n");
    // ★ 这一步**不能**放到工作线程去加超时 ★（实测 2026-10-18，4/4 崩溃）：
    // open() 在本线程创建 IAudioClient/RenderClient，之后 prefill/submit 也在本线程用；
    // 挪到工作线程就是 COM 对象跨 apartment 使用 —— gdb 现场 main → run → prefill → AudioSes.dll → SIGSEGV。
    // 我们能安全设上限的是**调用自包含**的步骤（枚举 / 探测 / 协商，见上面几处）：
    // 设备卡住时会在那里先超时退出，从而挡住下面这一步。
    hrp::io::WasapiOutput out;
    if (!out.open(chosen, &err)) {
        std::fprintf(stderr, "  打开输出设备失败：%s\n", err.c_str());
        return finish(1, err);
    }
    // ★ DoP：预填与收尾排空必须用**合法的 DoP 空帧**，不能是裸 0（2026-10-21）★
    //   裸 0 没有 0x05/0xFA 标记 ⇒ DAC 掉出 DoP 锁、退回 PCM 解 ⇒ "混着调制噪声的白噪声"。
    //   PCM 路径不设这个钩子 ⇒ 行为与以前完全一致（仍是 memset 0）。
    if (src.kind() == "DSF/DoP") {
        out.set_idle([&src](hrp::dsp::ChannelBuffer& buf, std::size_t n) {
            return src.idle_frames(buf, n);
        });
        std::printf("空闲帧    : DoP 合法空帧（载荷 0x6969 + 标记接续，不用裸 0）\n");
        std::printf("DoP 布局  : 24 位字 = [标记(最高 8 位) | DSD 16 位]，标记 0x05/0xFA 逐帧交替\n");
        // ★ 尾部残余自报（2026-10-26 审核 C9）★ 不足一个 DoP 帧的位会被丢弃，必须说出来
        if (src.ended_short()) {
            std::printf("★ 注意    : 源尾部有 %llu 位不足一个 DoP 帧 ⇒ 已丢弃（文件末尾不完整）\n",
                        static_cast<unsigned long long>(src.dop_dropped_bits()));
        }
    }
    // ★ DoP 载体必须 ≥24 位（2026-10-26 审核 C7）★
    //   DoP 的字是 24 位（标记 8 + 载荷 16）；设备若只给 16 位容器，标记会被压坏 ⇒
    //   设备掉出 DoP 锁（出声但是噪声）却不报错。这条以前只写在文档里，播放路径没执行。
    if (src.kind() == "DSF/DoP") {
        const hrp::io::OutputConfig& n0 = out.negotiated();
        if (!hrp::io::dop_carrier_ok(n0.bits, n0.valid_bits, n0.is_float)) {
            const std::string m = "DoP 需要 >=24 位载体，而设备只给 " +
                                  std::to_string(n0.bits) + " 位（有效 " +
                                  std::to_string(n0.valid_bits) + "）";
            std::fprintf(stderr, "  ✗ %s ⇒ 明确失败\\n", m.c_str());
            out.close();
            return finish(1, m);
        }
    }
    const hrp::io::OutputConfig& neg = out.negotiated();
    std::printf("设备      : %s（独占模式）\n",
                opt.device_id.empty() ? "系统默认渲染端点" : opt.device_id.c_str());
    std::printf("实际格式  : %u Hz / %u ch / %s\n", neg.sample_rate, neg.channels,
                format_desc(neg.bits, neg.valid_bits).c_str());
    // ★ 预填自报（2026-10-26 审核 C10）★ 独占模式下 padding 语义存疑：
    //   若 padding 一直是整个缓冲，prefill 就是空操作。这里把两个数字都打出来，
    //   现场就能判断"起播前到底填了多少"。
    std::printf("预填      : padding %u / 缓冲 %zu ⇒ 写入 %llu 帧%s（GetBuffer=0x%lX）\n",
                out.stats().prefill_padding, out.buffer_frames(),
                static_cast<unsigned long long>(out.stats().prefill_frames),
                !out.stats().prefill_called ? "（本路径不调用 prefill）"
                    : (out.stats().prefill_frames == 0 ? " ★ 空操作（调用了但写了 0 帧）" : ""),
                out.stats().prefill_hr);
    std::printf("缓冲      : %zu 帧（%.2f ms），设备周期 %.2f ms%s\n", out.buffer_frames(),
                out.buffer_ms(), out.device_period_ms(),
                out.diagnostics().empty() ? "" : ("；" + out.diagnostics()).c_str());
    // ★ 守卫要分两种情况（2026-10-19 修）★
    //   · 未开 SRC：设备率必须**等于源率**（不做静默重采样）；
    //   · 开了 SRC：设备率**本来就该与源率不同**（那正是升频），但它必须等于我们用来配 SRC
    //     的那个率（`chosen.sample_rate`）—— 否则 SRC 的比值与设备不符。
    //   通道数在两种情况下都必须一致：本播放器**不做通道映射**。
    const bool rate_ok =
        src_active ? (neg.sample_rate == chosen.sample_rate) : (neg.sample_rate == src.rate());
    if (!rate_ok || neg.channels != src.channels()) {
        std::fprintf(stderr,
                     "  ✗ 设备实际格式与预期不一致（源 %u Hz/%u ch，设备 %u Hz/%u ch；%s）\n",
                     src.rate(), src.channels(), neg.sample_rate, neg.channels,
                     src_active ? "已开 SRC：设备率应等于 SRC 目标率" : "未开 SRC：设备率应等于源率");
        rep.put("negotiated_rate", std::to_string(neg.sample_rate));
        rep.put("negotiated_channels", std::to_string(neg.channels));
        rep.put("negotiated_bits", std::to_string(neg.bits));
        rep.put("negotiated_valid_bits", std::to_string(neg.valid_bits));
        return finish(1, "设备实际格式与预期不一致");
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

    // ---- ⑥ 预读首块（I/O 前置；块大小与设备缓冲对齐 —— 见文件头约束 1）----
    src.set_block_frames(std::max<std::size_t>(out.buffer_frames() * 8, 4096));
    src.prefetch();
    std::printf("预读块    : %zu 帧（= 设备缓冲 × 8，**必须**是设备缓冲的整数倍）\n",
                out.buffer_frames() * 8);

    // ---- ⑦ 播放 ----
    const std::uint64_t source_limit =
        (opt.seconds > 0.0)
            ? static_cast<std::uint64_t>(opt.seconds * static_cast<double>(src.rate()))
            : 0;
    // ★ 音量自报（设计记录 §4-2：启用即自报，不许"已启用但没说"）★
    if (opt.gain_db != 0.0) {
        std::printf("音量      : %.1f dB（启用；有效位损失 ≈ %.1f 位 —— 本项目不做抖动/整形，这个损失是真实的）\n",
                    opt.gain_db, std::fabs(opt.gain_db) / 6.0206);
    } else {
        std::printf("音量      : 0 dB（**旁通**：不进入增益级，样值逐位不变）\n");
    }
    std::printf("  [步骤] 开始播放（Ctrl+C 可优雅中断）…\n");
    std::fflush(stdout);

    SubmitTrace trace;
    std::uint64_t padded = 0;

    // ★ M1-f：fill **只做内存拷贝**；文件 I/O 在 tick（submit 之后）★
    // SRC 开启时 fill 变成"取输入 → 重采样 → 交出"：取输入仍**只做内存拷贝**
    // （契约见 src_stream.hpp；I/O 由 tick 里的 top_up 完成）。
    // ★ 音量（M6）：0 dB ⇒ **旁通**（与 ASIO 路径同一套语义）★
    hrp::dsp::GainStage gain;
    gain.configure(opt.gain_db);
    const auto fill = [&src, &trace, &padded, source_limit, &sstream, src_active, &gain,
                       channels = src.channels()](hrp::dsp::ChannelBuffer& dst,
                                                  std::size_t frames) -> std::size_t {
        // pull：**只做内存拷贝**。返回 0 只表示"暂时没有"（饿死），不代表源结束。
        const auto pull = [&src, &trace, source_limit](hrp::dsp::ChannelBuffer& d,
                                                       std::size_t need) -> std::size_t {
            std::size_t take_want = need;
            if (source_limit != 0) {
                if (src.produced() >= source_limit) {
                    return 0;
                }
                take_want = static_cast<std::size_t>(
                    std::min<std::uint64_t>(take_want, source_limit - src.produced()));
            }
            const std::size_t got = src.take(d, take_want);
            if (trace.n < SubmitTrace::kMax) {
                trace.want[trace.n] = take_want;
                trace.got[trace.n] = got;
                ++trace.n;
            }
            if (got == 0 && !src.at_end()) {
                // ★ 饿死 ≠ 结束 ★：绝不能静默当成「源结束」而提前收工
                src.note_starvation();
            }
            return got;
        };
        std::size_t got = 0;
        if (src_active) {
            // 源真的取尽了才允许排空尾巴（饿死不算 —— 见 src_stream.hpp 的契约）
            if (src.at_end() || (source_limit != 0 && src.produced() >= source_limit)) {
                sstream.mark_input_end();
            }
            got = sstream.fill(pull, dst, frames);
        } else {
            got = pull(dst, frames);
        }
        if (got == 0) {
            return 0;
        }
        // ★ 真旁通：0 dB 时这一行**不进**（不是乘 1.0）★
        if (gain.enabled()) {
            gain.process(dst, got);
        }
        if (got < frames) {
            for (unsigned ch = 0; ch < channels; ++ch) {
                std::memset(dst.channel(ch) + got, 0, (frames - got) * sizeof(double));
            }
            padded += static_cast<std::uint64_t>(frames - got);
        }
        return frames;
    };
    // tick 只做 I/O（安全点）。**进度不打印** —— 库里的 on_progress 钩子留给 GUI 订阅。
    const auto tick = [&src]() { src.top_up(); };

    bool stalled = false;
    hrp::io::AudioRenderer renderer;
    const bool ok = renderer.run(out, fill, 0, opt.timeout_ms, &err, tick,
                                 []() { return g_interrupted.load(); }, opt.stall_ms, &stalled);
    const hrp::io::WasapiOutput::Stats& st = out.stats();

    // ---- ⑧ 结果 ----
    std::printf("\n=== 结果（WASAPI 独占）===\n");
    std::printf("提交缓冲  : %llu 次（音频 %llu + 静音排空 %llu）\n",
                static_cast<unsigned long long>(st.buffers),
                static_cast<unsigned long long>(st.audio_submits),
                static_cast<unsigned long long>(st.silence_submits));
    std::printf("提交帧数  : %llu（源产出 %llu）\n", static_cast<unsigned long long>(st.frames),
                static_cast<unsigned long long>(src.produced()));
    std::printf("末尾补零  : %llu 帧（凑整块用；逐字节对照时忽略这一段）\n",
                static_cast<unsigned long long>(padded));
    if (st.submit_failures != 0) {
        std::printf("提交失败  : %llu 次（0x%lX）—— 这些帧**没有**送进设备\n",
                    static_cast<unsigned long long>(st.submit_failures), st.last_submit_hr);
    }
    std::printf("等待超时  : %llu 次\n", static_cast<unsigned long long>(st.timeouts));
    std::printf("被唤醒    : %llu 次（其中无空间 %llu 次）\n",
                static_cast<unsigned long long>(st.wakes),
                static_cast<unsigned long long>(st.no_space));
    if (src.starvation() != 0) {
        std::printf("预读饿死  : %zu 次（实时路径没拿到数据 —— 这是缺陷，不是「源结束」）\n",
                    src.starvation());
    }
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
        std::printf("内容转储  : 未要求 —— 它是**环境变量**（不是命令行参数）。要转储请：PowerShell `$env:SP_DUMP_PCM=<路径>`；cmd `set SP_DUMP_PCM=<路径>`\n");
    }
    const bool interrupted = g_interrupted.load();
    const bool complete = interrupted || (source_limit == 0) || (src.produced() >= source_limit) ||
                          (src.frame_count_known() && src.produced() >= src.frame_count());
    const bool pass = ok && complete && (st.timeouts == 0) && (st.submit_failures == 0) &&
                      (src.starvation() == 0) && !stalled;
    if (stalled) {
        std::printf("结束方式  : 看门狗触发（设备长时间没有进展）\n");
    } else if (interrupted) {
        std::printf("结束方式  : 用户中断（Ctrl+C；中断点之前的数据是完整的）\n");
    } else {
        std::printf("结束方式  : %s\n", complete ? "已播完" : "提前结束（异常）");
    }
    std::printf("判定      : %s\n",
                pass ? "PASS（无超时、无提交失败、数据已完整送出）" : "FAIL");
    if (!pass && !err.empty()) {
        std::printf("原因      : %s\n", err.c_str());
    }

    rep.put("mode", "wasapi");
    rep.put("kind", src.kind());
    rep.put("source_rate", std::to_string(src.rate()));
    rep.put("source_channels", std::to_string(src.channels()));
    rep.put("source_bits", std::to_string(src.bits()));
    rep.put_u("source_frames", static_cast<unsigned long long>(src.frame_count()));
    rep.put("requested_rate", std::to_string(want.sample_rate));
    rep.put("requested_channels", std::to_string(want.channels));
    rep.put("requested_bits", std::to_string(want.bits));
    rep.put("negotiated_rate", std::to_string(neg.sample_rate));
    rep.put("negotiated_channels", std::to_string(neg.channels));
    rep.put("negotiated_bits", std::to_string(neg.bits));
    rep.put("negotiated_valid_bits", std::to_string(neg.valid_bits));
    rep.put_b("negotiated_is_float", neg.is_float);
    rep.put_b("bypass", bypass);
    // allowance = 是否发生了退让（note 为空是**正确**的"无需退让"，不能拿它当断言目标）
    rep.put_b("allowance", !note.empty());
    rep.put("allowance_note", note);
    rep.put_u("buffer_frames", static_cast<unsigned long long>(out.buffer_frames()));
    rep.put_d("buffer_ms", out.buffer_ms(), 2);
    rep.put_d("device_period_ms", out.device_period_ms(), 2);
    rep.put_u("submitted_buffers", st.buffers);
    rep.put_u("audio_submits", st.audio_submits);
    rep.put_u("silence_submits", st.silence_submits);
    rep.put_u("submitted_frames", st.frames);
    rep.put_u("source_produced", static_cast<unsigned long long>(src.produced()));
    rep.put_u("padded_frames", padded);
    rep.put_u("submit_failures", st.submit_failures);
    rep.put_u("wait_timeouts", st.timeouts);
    rep.put_u("wakes", st.wakes);
    rep.put_u("no_space", st.no_space);
    rep.put_u("starvation", static_cast<unsigned long long>(src.starvation()));
    rep.put_b("stalled", stalled);
    rep.put_b("interrupted", interrupted);
    rep.put("dump_path", st.dump_path);
    rep.put_u("dump_bytes", st.dump_bytes);
    return finish(pass ? 0 : 1, pass ? "" : err);
}

