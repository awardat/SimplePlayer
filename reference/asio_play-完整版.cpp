// ASIO native DSD 播放（1.4 + 后端化）
// ---------------------------------------------------------------------------
// 开流顺序来自 Steinberg ASIO SDK 的 DSD 章节（third_party/asio_sdk/asio.h）：
//   1. init()                              —— 装上驱动
//   2. setSampleRate(2822400.0)            —— DSD 率就是**普通采样率**（64Fs）
//   3. ASIOFuture(kAsioSetIoFormat, DSD)   —— 必须**在 createBuffers 之前**切到 DSD
//      （SDK 原文："Switching between the formats need to be done before the
//        'prepared' state is entered"）
//   4. getChannelInfo()                    —— 切完之后通道类型才变成 32/33/40
//   5. createBuffers() + start()
//
// 位序（与 DoP 那条路的坑同源）：
//   · 类型 32 (ASIOSTDSDInt8LSB1)：每字节一组的**第一个样本在最低位**
//   · 类型 33 (ASIOSTDSDInt8MSB1)：第一个样本在最高位
//   · 类型 40 (ASIOSTDSDInt8NER8)：8 比特一个样本
//   我们的 DsdReader 统一产出 **MSB-first**（DSF 已在读取器里反转、DFF 本就是）。
//   实测本机驱动是 **33（MSB-first）** -> 直接拷，不需要反转。
//
// 线程模型（"后端化"）：
//   · 生产线程：从文件读 -> **在这里做位序处理** -> 推进环形缓冲
//   · ASIO 回调（驱动线程）：只做 memcpy，不做 I/O、不做分配、不加锁
//   把位序处理放在生产线程，是为了让实时回调里只剩两次 memcpy（可能跨界一次）。
//   bufferSize 单位是 **DSD 样本数**，SDK 保证按 8 个样本（= 1 字节）为单位 ->
//   1 比特类型下每次回调每通道 `bufferSize/8` 字节。
// ---------------------------------------------------------------------------

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <objbase.h>

#include <iasiodrv.h>

#include <hrp/asio_info.hpp>
#include <hrp/asio_play.hpp>
#include <hrp/dsd_reader.hpp>
#include <hrp/dsd_bitorder.hpp>
#include <hrp/dsd_remod.hpp>
#include <hrp/flac_reader.hpp>
#include <hrp/wav_reader.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace hrp::io::asio {
namespace {

constexpr long kAsioTypeDsdLsb1 = 32;  // ASIOSTDSDInt8LSB1
constexpr long kAsioTypeDsdMsb1 = 33;  // ASIOSTDSDInt8MSB1
constexpr long kAsioTypeDsdNer8 = 40;  // ASIOSTDSDInt8NER8

// 环形缓冲容量（每通道）。1 MB ≈ DSD64 立体声 1.42 秒；取 2 的幂以便用掩码取模。
constexpr std::size_t kRingBytes = 1u << 20;
// 生产线程每次向读取器请求的帧数（必须是 8 的倍数）。
constexpr std::size_t kChunkBytes = 1u << 14;  // 16 KB ≈ 23 ms @DSD64

// 位序反转与"驱动类型 -> 该做什么"的规范实现见 hrp/dsd_bitorder.hpp
//（那里可从单测访问；这里只转发，避免同一规则有两份实现）。
// 注意：本地这版用的是移位-掩码写法，库里的那版是逐位循环 —— 两者必须给出相同结果，
// 单测里对此有已知值与往返性检查。
using hrp::io::reverse_bits8;

// 单生产者单消费者环形缓冲：容量为 2 的幂，用自由增长的读写计数天然处理回绕。
struct Ring {
    std::vector<std::uint8_t> buf;
    std::size_t mask = 0;
    std::atomic<std::size_t> wr{0};
    std::atomic<std::size_t> rd{0};

    void configure(std::size_t bytes) {
        std::size_t size = 1;
        while (size < bytes) {
            size <<= 1u;
        }
        buf.assign(size, 0u);
        mask = size - 1u;
        wr.store(0, std::memory_order_relaxed);
        rd.store(0, std::memory_order_relaxed);
    }
    [[nodiscard]] std::size_t size() const noexcept { return mask + 1u; }
    [[nodiscard]] std::size_t available() const noexcept {
        return wr.load(std::memory_order_acquire) - rd.load(std::memory_order_acquire);
    }
    void push(const std::uint8_t* src, std::size_t n) noexcept {
        std::size_t w = wr.load(std::memory_order_relaxed);
        const std::size_t first = std::min(n, size() - (w & mask));
        std::memcpy(buf.data() + (w & mask), src, first);
        if (n > first) {
            std::memcpy(buf.data(), src + first, n - first);
        }
        wr.store(w + n, std::memory_order_release);
    }
    void pop(std::uint8_t* dst, std::size_t n) noexcept {
        std::size_t r = rd.load(std::memory_order_relaxed);
        const std::size_t first = std::min(n, size() - (r & mask));
        std::memcpy(dst, buf.data() + (r & mask), first);
        if (n > first) {
            std::memcpy(dst + first, buf.data(), n - first);
        }
        rd.store(r + n, std::memory_order_release);
    }
};

struct StreamState {
    Ring* rings = nullptr;                // Segmented：每通道一个
    ASIOBufferInfo* infos = nullptr;
    long channels = 0;
    long channel_type = 0;
    std::size_t bytes_per_callback = 0;
    // Memory 模式：整段已载入并按驱动位序处理好（回调只做 memcpy）
    std::vector<std::vector<std::uint8_t>>* memory = nullptr;
    std::size_t memory_bytes_per_channel = 0;
    std::atomic<std::size_t> memory_pos{0};
    bool memory_mode = false;
    std::atomic<bool> eof{false};         // Segmented：生产线程读完；Memory：恒为 true
    std::atomic<bool> stop{false};        // 主线程要求收工
    std::atomic<std::size_t> drained_bytes{0};
    std::atomic<std::uint64_t> callbacks{0};
    std::atomic<long> underruns{0};
    std::atomic<bool> finished{false};
};

StreamState* g_state = nullptr;

// ---- Ctrl+C / 关窗时的优雅停止 ----
// 为什么不装这个处理器就是 bug：默认处理会**直接杀掉进程**，我们的
// stop() / disposeBuffers() / Release() 一步都不执行 -> ASIO 驱动停在流中间，
// 设备不被释放，还会持续输出调制噪声（实测：渐小后停在一个小音量上不动）。
std::atomic<bool> g_stop_requested{false};

BOOL WINAPI console_ctrl_handler(DWORD type) {
    switch (type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            g_stop_requested.store(true, std::memory_order_release);
            // 返回 TRUE = "我处理了"，请系统不要立刻杀进程；
            // 这样主线程能走完正常收尾，把设备干净释放。
            return TRUE;
        default:
            return FALSE;
    }
}

void buffer_switch(long index, ASIOBool /*direct_process*/) {
    StreamState* s = g_state;
    if (s == nullptr) {
        return;
    }
    s->callbacks.fetch_add(1, std::memory_order_relaxed);
    const std::size_t nbytes = s->bytes_per_callback;
    const long chans = s->channels;

    if (s->memory_mode) {
        const std::size_t pos = s->memory_pos.load(std::memory_order_relaxed);
        if (pos + nbytes > s->memory_bytes_per_channel) {
            s->finished.store(true, std::memory_order_release);
            for (long ch = 0; ch < chans; ++ch) {
                void* dst = s->infos[ch].buffers[index];
                if (dst != nullptr) {
                    std::memset(dst, 0x69, nbytes);
                }
            }
            return;
        }
        for (long ch = 0; ch < chans; ++ch) {
            auto* out = static_cast<std::uint8_t*>(s->infos[ch].buffers[index]);
            if (out == nullptr) {
                continue;
            }
            const std::vector<std::uint8_t>& src = (*s->memory)[static_cast<std::size_t>(ch)];
            std::memcpy(out, src.data() + pos, nbytes);
        }
        s->memory_pos.store(pos + nbytes, std::memory_order_relaxed);
        s->drained_bytes.fetch_add(nbytes, std::memory_order_relaxed);
        return;
    }

    const bool eof = s->eof.load(std::memory_order_acquire);

    // 只要**有一个**通道供不上，就整块按空闲处理：宁可静音，也不要通道间错位。
    bool enough = true;
    for (long ch = 0; ch < chans; ++ch) {
        if (s->rings[ch].available() < nbytes) {
            enough = false;
            break;
        }
    }
    if (!enough) {
        if (eof) {
            s->finished.store(true, std::memory_order_release);
        } else {
            s->underruns.fetch_add(1, std::memory_order_relaxed);
        }
        // DSD 空闲字节 0x69（10010011 交替模式），避免留上一块的残留导致爆音。
        for (long ch = 0; ch < chans; ++ch) {
            void* dst = s->infos[ch].buffers[index];
            if (dst != nullptr) {
                std::memset(dst, 0x69, nbytes);
            }
        }
        return;
    }
    for (long ch = 0; ch < chans; ++ch) {
        auto* out = static_cast<std::uint8_t*>(s->infos[ch].buffers[index]);
        if (out == nullptr) {
            continue;
        }
        s->rings[ch].pop(out, nbytes);
        // ★ 转储：**送进驱动的字节** ★（仅通道 0）HRP_DUMP_DSD=<路径>
        // 用途：证明 DSD 直通是位精确的 —— 与生产端（HRP_DUMP_DSD_SRC）纯字节比对。
        // 纯字节比对不做任何格式解释，所以不会重蹈"位宽/位序读错"那类错误。
        if (ch == 0) {
            static HANDLE dsd_dump = []() -> HANDLE {
                char dump_path[MAX_PATH] = {};
                const DWORD got = ::GetEnvironmentVariableA("HRP_DUMP_DSD", dump_path, MAX_PATH);
                if (got == 0 || got >= MAX_PATH) {
                    return INVALID_HANDLE_VALUE;
                }
                return ::CreateFileA(dump_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                     CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            }();
            if (dsd_dump != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                ::WriteFile(dsd_dump, out, static_cast<DWORD>(nbytes), &written, nullptr);
            }
        }
    }
    s->drained_bytes.fetch_add(nbytes, std::memory_order_relaxed);
}

void sample_rate_did_change(ASIOSampleRate /*rate*/) {}

long asio_message(long selector, long /*value*/, void* /*message*/, double* /*opt*/) {
    if (selector == kAsioEngineVersion) {
        return 2;  // 声明 ASIO 2.x
    }
    // 其余（时间码 / 时间信息 / 各种请求）一律答"不支持"，
    // 这样驱动会继续用最简单的 bufferSwitch 回调。
    return 0;
}

struct ComGuard {
    HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ~ComGuard() {
        if (SUCCEEDED(hr)) {
            ::CoUninitialize();
        }
    }
};

struct AsioGuard {
    IASIO* value = nullptr;
    ~AsioGuard() {
        if (value != nullptr) {
            value->Release();
        }
    }
};

[[nodiscard]] std::uint64_t now_ms() {
    using clock = std::chrono::steady_clock;
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(clock::now().time_since_epoch())
            .count());
}

// 生产线程：读源（原始 DSD 字节，或重新调制后的 DSD 字节）-> 位序处理 -> 推进环形缓冲。
struct ProducerContext {
    // 产出 MSB-first 打包的 DSD 字节；语义同 DsdReader::read_raw_bytes。
    // 两种来源（直通 / 重新调制）因此可以互换，生产线程不需要知道用的是哪种。
    std::function<std::size_t(std::uint8_t* const*, std::size_t)> read;
    StreamState* state = nullptr;
    long channels = 0;
    long channel_type = 0;
    std::size_t total_frames = 0;  // 0 = 读到结尾
    bool limited = false;
    std::string error;
    std::atomic<std::size_t>* frames_pushed = nullptr;
};

void producer_main(ProducerContext* ctx) {
    StreamState* s = ctx->state;
    const long chans = ctx->channels;
    std::vector<std::vector<std::uint8_t>> chunk(static_cast<std::size_t>(chans));
    for (auto& c : chunk) {
        c.assign(kChunkBytes, 0u);
    }
    std::vector<std::uint8_t*> ptrs(static_cast<std::size_t>(chans), nullptr);

    std::size_t remaining = ctx->total_frames;
    const bool reverse = (ctx->channel_type == kAsioTypeDsdLsb1);
    const bool ner8 = (ctx->channel_type == kAsioTypeDsdNer8);

    while (!s->stop.load(std::memory_order_acquire)) {
        std::size_t want_bytes = kChunkBytes;
        if (ctx->limited) {
            const std::size_t left = remaining / 8u;
            if (left == 0) {
                break;
            }
            want_bytes = std::min(want_bytes, left);
        }
        // 等环形缓冲腾出空间（生产线程让路，回调线程在消费）
        // NER8 时每个 DSD 样本占一个字节 -> 入环体积是 8 倍，必须按实际入环量算空间。
        const std::size_t push_bytes = ner8 ? want_bytes * 8u : want_bytes;
        bool room = false;
        while (!s->stop.load(std::memory_order_acquire)) {
            std::size_t free_min = s->rings[0].size();
            for (long ch = 0; ch < chans; ++ch) {
                free_min = std::min(free_min, s->rings[ch].size() - s->rings[ch].available());
            }
            if (free_min >= push_bytes) {
                room = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!room) {
            break;
        }

        for (long ch = 0; ch < chans; ++ch) {
            ptrs[static_cast<std::size_t>(ch)] = chunk[static_cast<std::size_t>(ch)].data();
        }
        const std::size_t got_frames = ctx->read(ptrs.data(), want_bytes * 8u);
        if (got_frames == 0) {
            break;
        }
        const std::size_t got_bytes = got_frames / 8u;
        for (long ch = 0; ch < chans; ++ch) {
            std::uint8_t* src = chunk[static_cast<std::size_t>(ch)].data();
            if (reverse) {
                for (std::size_t i = 0; i < got_bytes; ++i) {
                    src[i] = reverse_bits8(src[i]);
                }
            }
            if (ner8) {
                // NER8：每个 DSD 样本占一个字节。就地展开（从后往前，避免覆盖未读数据）。
                const std::size_t total = got_bytes * 8u;
                if (s->rings[ch].size() - s->rings[ch].available() < total) {
                    ctx->error = "环形缓冲放不下 NER8 展开后的数据";
                    s->stop.store(true, std::memory_order_release);
                    return;
                }
                std::vector<std::uint8_t> expanded(total, 0u);
                for (std::size_t i = 0; i < got_bytes; ++i) {
                    const std::uint8_t b = src[i];
                    for (unsigned k = 0; k < 8u; ++k) {
                        expanded[i * 8u + k] =
                            ((b >> (7u - k)) & 1u) != 0u ? static_cast<std::uint8_t>(0xFF) : 0u;
                    }
                }
                s->rings[ch].push(expanded.data(), total);
            } else {
                s->rings[ch].push(src, got_bytes);
            }
        }
        ctx->frames_pushed->fetch_add(got_frames, std::memory_order_relaxed);
        if (ctx->limited) {
            remaining -= std::min(remaining, got_frames);
        }
        if (got_frames < want_bytes * 8u) {
            break;  // 读到结尾
        }
    }
    s->eof.store(true, std::memory_order_release);
}

}  // namespace

DsdPlaybackResult play_dsd_native(const DsdPlaybackOptions& options) {
    DsdPlaybackResult result;

    // ---- 0) 统一入口：把"文件源"与"调用方给定的字节源"归一成同一个 ByteSource ----
    // 这样 PCM(经重新调制) 与 DSD 共用全部下游：环形缓冲、双缓冲、优雅停止、自证。
    ByteSource source = options.source;
    DsdReader reader;                                  // 文件模式才用到
    std::unique_ptr<DsdRemodSource> remod;             // --sdm 时用到
    const bool from_file = (source.read == nullptr);
    double file_rate = 0.0;  // 源素材自身的率（仅文件模式有；自证比值要用它）

    if (from_file) {
        std::string open_error;
        if (!reader.open(options.path, &open_error)) {
            result.error = "打开 DSD 文件失败：" + open_error;
            return result;
        }
        const DsdFormat format = reader.format();
        if (format.channels == 0 || format.dsd_rate == 0) {
            result.error = "DSD 文件格式非法";
            return result;
        }
        if (format.bits_per_sample != 1) {
            result.error = "只支持 1 比特打包 DSD（bits_per_sample=1），该文件是 " +
                           std::to_string(format.bits_per_sample);
            return result;
        }
        file_rate = static_cast<double>(format.dsd_rate);
        double out_rate = file_rate;
        source.channels = format.channels;
        if (format.frame_count_known && format.frame_count > 0) {
            result.file_seconds = static_cast<double>(format.frame_count) / file_rate;
            source.source_seconds = result.file_seconds;
        }
        if (options.sdm) {
            const unsigned target =
                (options.target_dsd_rate > 0.0) ? static_cast<unsigned>(options.target_dsd_rate)
                                                : static_cast<unsigned>(file_rate) * 2u;
            if (static_cast<double>(target) < file_rate) {
                result.note = "注意：目标是 " + std::to_string(target) + " Hz，比文件自身的 " +
                              std::to_string(format.dsd_rate) + " Hz 更低（这不是本功能的用途）";
            }
            DsdRemodSource::Config remod_cfg;
            remod_cfg.target_rate = target;
            remod_cfg.modulator_order = options.modulator_order;
            remod_cfg.modulator_rho = options.modulator_rho;
            remod = std::make_unique<DsdRemodSource>(reader, remod_cfg);
            std::string remod_error;
            if (!remod->prepare(&remod_error)) {
                result.error = "重新调制准备失败：" + remod_error;
                return result;
            }
            out_rate = static_cast<double>(remod->output_rate());
            result.remodulated = true;
            result.output_dsd_rate = remod->output_rate();
            result.carrier_rate = remod->carrier_rate();
            result.remod_diagnostics = remod->diagnostics();
            if (remod->output_rate() == 11289600u) {
                result.note += (result.note.empty() ? "" : "；") +
                               std::string("提示：本机（MUSILAND Monitor 06 PLUS）实测 DSD256 会在数秒后"
                                           "出现白噪声，属该设备硬件限制（驱动虽列为支持）；"
                                           "软件本身支持，换 DAC 请以实测为准");
            }
        } else {
            result.output_dsd_rate = format.dsd_rate;
            if (options.dsd_rate > 0.0 && options.dsd_rate != file_rate) {
                result.note = "请求 " + std::to_string(static_cast<long>(options.dsd_rate)) +
                              " Hz，但文件是 " + std::to_string(format.dsd_rate) +
                              " Hz；直通不做 DSD 重采样，已改用文件自身的率（要换率请加 --sdm）";
            }
        }
        source.output_rate = static_cast<unsigned>(out_rate);
        source.pcm_input = false;
        source.read = [&reader, &remod](std::uint8_t* const* dst, std::size_t frames) {
            if (remod) {
                return remod->read(dst, frames);
            }
            return reader.read_raw_bytes(dst, frames);
        };
    }

    result.pcm_input = source.pcm_input;
    if (source.read == nullptr || source.channels == 0 || source.output_rate == 0) {
        result.error = "字节源不完整（需要 read / channels / output_rate）";
        return result;
    }
    result.output_dsd_rate = source.output_rate;
    const unsigned ch_count = source.channels;
    double rate = static_cast<double>(source.output_rate);
    if (from_file && result.file_seconds == 0.0 && source.source_seconds > 0.0) {
        result.file_seconds = source.source_seconds;
    }

    const bool limited = options.seconds > 0.0;

    // 统一的"取 DSD 字节"入口。文件源与自定义源（PCM 经重新调制等）产出的是
    // 同一种东西：**MSB-first 打包的 DSD 字节**，所以下游（环形缓冲、内存载入、
    // 位序处理）完全不需要区分来源。
    auto read_source = source.read;
    // ★ 转储：**生产端产出的字节** ★（仅通道 0）HRP_DUMP_DSD_SRC=<路径>
    // 包在外层，所以内存模式与分段模式都覆盖。
    // 与驱动侧（HRP_DUMP_DSD）纯字节比对，即可断定"环形缓冲 + 回调"这一段没有改动数据。
    {
        static HANDLE src_dump = []() -> HANDLE {
            char dump_path[MAX_PATH] = {};
            const DWORD got = ::GetEnvironmentVariableA("HRP_DUMP_DSD_SRC", dump_path, MAX_PATH);
            if (got == 0 || got >= MAX_PATH) {
                return INVALID_HANDLE_VALUE;
            }
            return ::CreateFileA(dump_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
        }();
        if (src_dump != INVALID_HANDLE_VALUE) {
            auto inner = read_source;
            // 拷成自动存储期再捕获：直接捕获 static 局部会触发
            // "capture of variable with non-automatic storage duration" 警告。
            const HANDLE dump_handle = src_dump;
            read_source = [inner, dump_handle](std::uint8_t* const* dst, std::size_t frames) {
                const std::size_t got = inner(dst, frames);
                if (got > 0 && dst != nullptr && dst[0] != nullptr) {
                    DWORD written = 0;
                    ::WriteFile(dump_handle, dst[0], static_cast<DWORD>(got / 8u), &written,
                                nullptr);
                }
                return got;
            };
        }
    }
    // 输出侧帧数：直接用**源素材时长 × 输出率**换算。
    // （重新调制不改变时长——比特数按率等比缩放——所以这个换算对两种输入都成立。）
    std::size_t output_frame_count = 0;
    if (source.source_seconds > 0.0) {
        output_frame_count = static_cast<std::size_t>(source.source_seconds * rate);
        output_frame_count = (output_frame_count / 8u) * 8u;
    }
    std::size_t total_frames = 0;
    if (limited) {
        total_frames = static_cast<std::size_t>(options.seconds * rate);
        total_frames = (total_frames / 8u) * 8u;
        if (output_frame_count > 0) {
            total_frames = std::min(total_frames, output_frame_count);
            total_frames = (total_frames / 8u) * 8u;
        }
        if (total_frames == 0) {
            result.error = "要播的帧数为 0（--seconds 太小或文件为空）";
            return result;
        }
    }

    // ---- 2) 找驱动（只读注册表，不探测 -> 不改设备采样率）----
    std::string enum_error;
    const std::vector<DriverReport> drivers = enumerate_drivers(&enum_error, false);
    if (drivers.empty()) {
        result.error = "没有注册的 ASIO 驱动" + (enum_error.empty() ? "" : "：" + enum_error);
        return result;
    }
    const DriverReport* target = nullptr;
    for (const DriverReport& d : drivers) {
        if (!d.clsid.empty()) {
            target = &d;
            break;
        }
    }
    if (target == nullptr) {
        result.error = "枚举到的 ASIO 驱动没有可用 CLSID";
        return result;
    }
    result.driver_name = target->registry_name;

    CLSID clsid{};
    const std::wstring wide_clsid(target->clsid.begin(), target->clsid.end());
    if (FAILED(::CLSIDFromString(wide_clsid.c_str(), &clsid))) {
        result.error = "CLSID 无法解析：" + target->clsid;
        return result;
    }

    // ---- 3) 开流 ----
    ComGuard com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE) {
        result.error = "CoInitializeEx 失败";
        return result;
    }
    AsioGuard asio;
    const HRESULT create_hr = ::CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, clsid,
                                                 reinterpret_cast<void**>(&asio.value));
    if (FAILED(create_hr) || asio.value == nullptr) {
        result.error = "CoCreateInstance 失败";
        return result;
    }
    IASIO* drv = asio.value;

    if (drv->init(nullptr) == ASIOFalse) {
        char message[124] = {};
        drv->getErrorMessage(message);
        result.error = std::string("ASIO init 失败") +
                       (message[0] != '\0' ? std::string("：") + message : "");
        return result;
    }

    long in_ch = 0;
    long out_ch = 0;
    (void)drv->getChannels(&in_ch, &out_ch);
    if (out_ch < static_cast<long>(ch_count)) {
        result.error = "驱动输出通道不足：需要 " + std::to_string(ch_count) + "，只有 " +
                       std::to_string(out_ch);
        return result;
    }
    result.channels = static_cast<long>(ch_count);

    // 先问驱动：它接受这个率吗？
    // 这一步是为了**别的设备**：驱动声明的可用率一目了然，失败时能明确区分
    // "设备不支持这一档" 与 "别的问题"。只在 setSampleRate 失败时报错太含糊。
    if (drv->canSampleRate(rate) != ASE_OK) {
        std::string supported;
        const double probe_rates[] = {2822400.0,  5644800.0,  11289600.0,
                                      22579200.0, 45158400.0, 90316800.0};
        for (double probe : probe_rates) {
            if (drv->canSampleRate(probe) == ASE_OK) {
                supported += " " + std::to_string(static_cast<long>(probe));
            }
        }
        result.error = "驱动不接受 " + std::to_string(static_cast<long>(rate)) + " Hz" +
                       (supported.empty() ? "（它没有报告任何 DSD 率：可能不支持 native DSD）"
                                          : "（它报告的 DSD 率：" + supported + "）");
        return result;
    }
    const ASIOError rate_error = drv->setSampleRate(rate);
    if (rate_error != ASE_OK) {
        result.error = "驱动拒绝 DSD 采样率 " + std::to_string(static_cast<long>(rate)) +
                       " Hz（ASIOError " + std::to_string(static_cast<long>(rate_error)) + "）";
        return result;
    }
    ASIOSampleRate actual_rate = 0.0;
    if (drv->getSampleRate(&actual_rate) == ASE_OK && actual_rate > 0.0) {
        rate = actual_rate;  // 以驱动回报为准
    }

    // 关键一步：切到 DSD。必须在 createBuffers 之前。
    ASIOIoFormat io_format{};
    io_format.FormatType = kASIODSDFormat;
    const ASIOError set_format = drv->future(kAsioSetIoFormat, &io_format);
    if (set_format != ASE_SUCCESS && set_format != ASE_OK) {
        result.error = "驱动拒绝切到 ASIO DSD 格式（ASIOFuture(kAsioSetIoFormat)=" +
                       std::to_string(static_cast<long>(set_format)) + "）";
        return result;
    }
    ASIOIoFormat io_now{};
    io_now.FormatType = kASIOFormatInvalid;
    if (drv->future(kAsioGetIoFormat, &io_now) == ASE_SUCCESS &&
        io_now.FormatType != kASIODSDFormat) {
        result.error = "切 DSD 后回读的不是 DSD 格式（FormatType=" +
                       std::to_string(static_cast<long>(io_now.FormatType)) + "）";
        return result;
    }

    // 切完之后通道类型才会变成 DSD 类型。
    long channel_type = 0;
    {
        ASIOChannelInfo info{};
        info.channel = 0;
        info.isInput = ASIOFalse;
        if (drv->getChannelInfo(&info) != ASE_OK) {
            result.error = "getChannelInfo 失败";
            return result;
        }
        channel_type = static_cast<long>(info.type);
    }
    if (channel_type != kAsioTypeDsdLsb1 && channel_type != kAsioTypeDsdMsb1 &&
        channel_type != kAsioTypeDsdNer8) {
        result.error = "切到 DSD 后通道类型仍不是 DSD 类型（type=" +
                       std::to_string(channel_type) + "）";
        return result;
    }
    result.channel_type = channel_type;
    result.bits_reversed = (channel_type == kAsioTypeDsdLsb1);

    long min_buffer = 0;
    long max_buffer = 0;
    long preferred_buffer = 0;
    long granularity = 0;
    if (drv->getBufferSize(&min_buffer, &max_buffer, &preferred_buffer, &granularity) != ASE_OK ||
        preferred_buffer <= 0) {
        result.error = "getBufferSize 失败";
        return result;
    }
    long buffer_samples = preferred_buffer;
    buffer_samples = (buffer_samples / 8) * 8;  // SDK：DSD 必须按 8 个样本为单位
    if (buffer_samples <= 0) {
        result.error = "驱动报告的缓冲不是 8 的倍数：" + std::to_string(preferred_buffer);
        return result;
    }
    result.buffer_size = buffer_samples;
    const std::size_t per_callback =
        (channel_type == kAsioTypeDsdNer8) ? static_cast<std::size_t>(buffer_samples)
                                           : static_cast<std::size_t>(buffer_samples / 8);
    // 环形缓冲按**时间**定容，而不是固定字节数。
    // 为什么：这个软件要能用在各种设备上，而固定 1 MB 换算成时长会随 DSD 率变化 ——
    //   DSD64 2.97 秒、DSD128 1.49 秒、DSD256 0.74 秒、**DSD512 只有 0.37 秒**。
    // 而预填目标是 0.6 秒（吸收调度抖动所必需），DSD512 上就根本达不到 -> 启动掉数据。
    // 按时间定容后，从 DSD64 到 DSD512+ 的行为一致：都是 1.5 秒的余量。
    const std::size_t bytes_per_second = static_cast<std::size_t>(rate) / 8u;
    std::size_t ring_target = bytes_per_second * 3u / 2u;  // 1.5 秒
    ring_target = std::clamp<std::size_t>(ring_target, 256u * 1024u, 8u * 1024u * 1024u);
    std::size_t ring_bytes = 1u;
    while (ring_bytes < ring_target) {
        ring_bytes <<= 1u;
    }
    if (per_callback * 4u > ring_bytes) {
        // 缓冲至少要能装下几次回调，否则预填逻辑没有意义
        ring_bytes <<= 1u;
    }
    result.ring_seconds = static_cast<double>(ring_bytes) * 8.0 / rate;

    const bool memory_mode = (options.buffer_mode == BufferMode::Memory);
    result.memory_mode = memory_mode;

    // 内存模式：先算"要多少内存"（连 --list-only 也报出来），确认可行后再真正载入。
    std::vector<std::vector<std::uint8_t>> memory;
    std::size_t memory_bytes_per_channel = 0;
    if (memory_mode) {
        if (channel_type == kAsioTypeDsdNer8) {
            result.error =
                "内存模式暂不支持 NER8（8 比特/样本），请用默认分段缓冲（去掉 --load-all）";
            return result;
        }
        std::size_t frames_to_load = total_frames;
        if (!limited) {
            if (output_frame_count == 0) {
                result.error =
                    "该容器未报告总帧数，内存模式无法预知需要多少内存；"
                    "请加 --seconds，或去掉 --load-all 用默认分段缓冲";
                return result;
            }
            frames_to_load = output_frame_count;
        }
        frames_to_load = (frames_to_load / 8u) * 8u;
        memory_bytes_per_channel = frames_to_load / 8u;
        result.memory_mb = static_cast<double>(memory_bytes_per_channel) *
                           static_cast<double>(ch_count) / (1024.0 * 1024.0);
        if (result.memory_mb > 4096.0) {
            result.error = "内存模式需要 " + std::to_string(static_cast<long>(result.memory_mb)) +
                           " MB，超过 4 GB 上限；请加 --seconds，或去掉 --load-all 用默认分段缓冲";
            return result;
        }
        if (!options.list_only) {
            try {
                memory.resize(ch_count);
                for (auto& channel_data : memory) {
                    channel_data.assign(memory_bytes_per_channel, 0u);
                }
            } catch (const std::bad_alloc&) {
                result.error = "内存模式分配 " +
                               std::to_string(static_cast<long>(result.memory_mb)) +
                               " MB 失败；请去掉 --load-all 用默认分段缓冲";
                return result;
            }
            std::vector<std::uint8_t*> load_ptrs(ch_count, nullptr);
            for (unsigned ch = 0; ch < ch_count; ++ch) {
                load_ptrs[ch] = memory[ch].data();
            }
            const std::size_t got = read_source(load_ptrs.data(), frames_to_load);
            if (got == 0) {
                result.error = "读取 DSD 数据得到 0 帧";
                return result;
            }
            // 位序处理：分段模式下由生产线程做，这里在载入时做一次。
            if (channel_type == kAsioTypeDsdLsb1) {
                for (auto& channel_data : memory) {
                    for (std::size_t i = 0; i < channel_data.size(); ++i) {
                        channel_data[i] = reverse_bits8(channel_data[i]);
                    }
                }
            }
        }
    }

    // 用数组而不是 std::vector：Ring 含 std::atomic，不可移动。
    std::unique_ptr<Ring[]> rings;
    if (!memory_mode) {
        rings = std::make_unique<Ring[]>(ch_count);
        for (unsigned ch = 0; ch < ch_count; ++ch) {
            rings[ch].configure(ring_bytes);
        }
    }
    std::vector<ASIOBufferInfo> infos(ch_count);
    for (unsigned ch = 0; ch < ch_count; ++ch) {
        infos[ch].isInput = ASIOFalse;
        infos[ch].channelNum = static_cast<long>(ch);
        infos[ch].buffers[0] = nullptr;
        infos[ch].buffers[1] = nullptr;
    }
    ASIOCallbacks callbacks{};
    callbacks.bufferSwitch = &buffer_switch;
    callbacks.sampleRateDidChange = &sample_rate_did_change;
    callbacks.asioMessage = &asio_message;
    callbacks.bufferSwitchTimeInfo = nullptr;

    if (drv->createBuffers(infos.data(), static_cast<long>(ch_count), buffer_samples, &callbacks) !=
        ASE_OK) {
        result.error = "createBuffers 失败";
        return result;
    }

    StreamState state;
    state.rings = rings ? rings.get() : nullptr;
    state.memory = &memory;
    state.memory_mode = memory_mode;
    state.memory_bytes_per_channel = memory_bytes_per_channel;
    state.infos = infos.data();
    state.channels = static_cast<long>(ch_count);
    state.channel_type = channel_type;
    state.bytes_per_callback = per_callback;
    if (memory_mode) {
        // 内存模式：数据已全部就位，"读到结尾"从一开始就成立。
        state.eof.store(true, std::memory_order_release);
    }

    if (options.list_only) {
        result.ok = true;
        result.note += (result.note.empty() ? "" : "；") + std::string("--list-only：未 start");
        (void)drv->disposeBuffers();
        return result;
    }

    // 先让生产线程把环形缓冲填起来，再 start —— 否则头几次回调必然空转。
    // 内存模式没有生产线程：数据在开流之前就已全部就位。
    std::atomic<std::size_t> frames_pushed{0};
    ProducerContext producer;
    producer.read = read_source;
    producer.state = &state;
    producer.channels = static_cast<long>(ch_count);
    producer.channel_type = channel_type;
    producer.total_frames = total_frames;
    producer.limited = limited;
    producer.frames_pushed = &frames_pushed;

    g_state = &state;
    bool interrupted = false;
    std::thread producer_thread;
    if (!memory_mode) {
        producer_thread = std::thread(producer_main, &producer);
        const std::uint64_t prime_start = now_ms();
        // 预填深度按**时间**给，不按环形缓冲的比例：
        //   · 比例预填本身不一致 —— 半满在 DSD64 是 2.97 秒、DSD256 只有 0.74 秒；
        //   · 4 次回调（~12 ms）又太浅：实测 DSD128 立刻出现 85 次欠载。
        // 原因是这条管线只跑到约 1.00x 实时，**必须**靠缓冲吸收调度抖动。
        // 取 0.6 秒（不超过环形缓冲一半），三种率下含义一致。
        const std::size_t prime_seconds_bytes =
            static_cast<std::size_t>(0.6 * rate) / 8u;
        const std::size_t prime_target =
            std::min(rings[0].size() / 2u, std::max(prime_seconds_bytes, per_callback * 4u));
        while (rings && rings[0].available() < prime_target) {
            if (now_ms() > prime_start + 5000u || state.eof.load(std::memory_order_acquire)) {
                break;  // 短文件或读得很慢：不等半满
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (state.eof.load(std::memory_order_acquire) && rings && rings[0].available() == 0) {
            state.stop.store(true, std::memory_order_release);
            producer_thread.join();
            g_state = nullptr;
            (void)drv->disposeBuffers();
            result.error =
                "文件没有可播的数据" + (producer.error.empty() ? "" : "：" + producer.error);
            return result;
        }
    }

    if (drv->start() != ASE_OK) {
        state.stop.store(true, std::memory_order_release);
        if (producer_thread.joinable()) {
            producer_thread.join();
        }
        g_state = nullptr;
        (void)drv->disposeBuffers();
        result.error = "start 失败";
        return result;
    }

    // ---- 4a) 首次回调检查 ----
    // DSD 下缓冲只有几毫秒（8192 样本 @2.8224M ≈ 2.9 ms），1 秒内一次回调都没有，
    // 说明驱动根本没跑起来。实测这种情形最常出现在"上一次播放被强制结束（进程被杀）、
    // 驱动仍处于忙状态"之后。不检查的话表现为"闷等 7 秒后说超时"，会让人误判成
    // 数据或播放问题 —— 这里直接给出可操作的原因。
    // 注册优雅停止：Ctrl+C / 关窗时走正常收尾，而不是被杀掉把设备丢在流中间。
    g_stop_requested.store(false, std::memory_order_release);
    ::SetConsoleCtrlHandler(&console_ctrl_handler, TRUE);
    {
        const std::uint64_t first_start = now_ms();
        while (state.callbacks.load(std::memory_order_relaxed) == 0) {
            if (g_stop_requested.load(std::memory_order_acquire)) {
                interrupted = true;
                break;
            }
            if (now_ms() > first_start + 1000u) {
                (void)drv->stop();
                state.stop.store(true, std::memory_order_release);
                if (producer_thread.joinable()) {
                    producer_thread.join();
                }
                g_state = nullptr;
                ::SetConsoleCtrlHandler(&console_ctrl_handler, FALSE);
                (void)drv->disposeBuffers();
                result.error =
                    "start() 成功但 1 秒内没有任何回调 —— 驱动没有真正开始运行。"
                    "常见原因：上一次播放被强制结束（进程被杀）后驱动仍忙，"
                    "或另一个 ASIO 程序正占着设备。请等几秒重试，并确认没有其他 ASIO 播放器在跑。";
                return result;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    // ---- 4b) 等播完 ----
    // 判据：生产线程读到结尾，且环形缓冲已排空。另设一个上界（预期时长 + 5 秒）兜底。
    const double planned_seconds =
        (total_frames > 0) ? static_cast<double>(total_frames) / rate : result.file_seconds;
    // 超时了就不能算"完成" —— 这一位会被带到 result.ok 里。
    bool timed_out = false;
    // 驱动样本时钟（用于判 bufferSize 的单位：样本还是字节）
    bool driver_pos_valid = false;
    std::uint64_t driver_pos_start = 0;
    std::uint64_t driver_pos_last = 0;
    const std::uint64_t deadline =
        // ★ 时长未知时**不设**墙钟截止 ★
        // PCM（自定义源）路径下没人提供时长 -> planned_seconds 是 0
        // -> 原来会算出"5 秒后超时"，实测表现为"播几秒就断"（说明：等待超时）。
        // 终止本来就有更可靠的判据：源 EOF + 环形缓冲排空 -> 回调置 finished。
        (planned_seconds > 0.0)
            ? now_ms() + static_cast<std::uint64_t>((planned_seconds + 5.0) * 1000.0)
            : now_ms() + 24ull * 3600ull * 1000ull;  // 24 小时 = 实际上不限
    while (true) {
        if (state.finished.load(std::memory_order_acquire)) {
            break;
        }
        // ★ 单位判据：问驱动自己消费了多少样本 ★
        // 放在循环里定期采样，最后一次的值就是整段时间的推进量。
        {
            ASIOSamples sp{};
            ASIOTimeStamp ts{};
            if (drv->getSamplePosition(&sp, &ts) == ASE_OK) {
                const std::uint64_t pos =
                    (static_cast<std::uint64_t>(sp.hi) << 32) | static_cast<std::uint64_t>(sp.lo);
                if (!driver_pos_valid) {
                    driver_pos_start = pos;
                    driver_pos_valid = true;
                }
                driver_pos_last = pos;
            }
        }
        if (g_stop_requested.load(std::memory_order_acquire)) {
            interrupted = true;
            break;
        }
        // 分段模式：生产线程到结尾 + 环形缓冲排空 = 播完
        if (!memory_mode && state.eof.load(std::memory_order_acquire)) {
            bool empty = true;
            for (unsigned ch = 0; ch < ch_count; ++ch) {
                if (rings[ch].available() != 0u) {
                    empty = false;
                    break;
                }
            }
            if (empty) {
                break;
            }
        }
        if (now_ms() > deadline) {
            result.note += (result.note.empty() ? "" : "；") + std::string("等待超时（未播完）");
            timed_out = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    (void)drv->stop();
    state.stop.store(true, std::memory_order_release);
    if (producer_thread.joinable()) {
        producer_thread.join();
    }
    g_state = nullptr;
    (void)drv->disposeBuffers();
    ::SetConsoleCtrlHandler(&console_ctrl_handler, FALSE);
    if (interrupted) {
        result.note += (result.note.empty() ? "" : "；") +
                       std::string("收到 Ctrl+C：已走完正常收尾（stop + disposeBuffers + 释放 COM 对象），"
                                   "不再把驱动丢在流中间");
    }

    result.ok = true;
    result.callbacks = static_cast<long>(state.callbacks.load());
    result.underruns = state.underruns.load();
    result.seconds_played =
        static_cast<double>(state.drained_bytes.load()) * 8.0 / rate;

    // ---- 自证：源消费量与输出量是否成正确的比例 ----
    // 判据（DSD 换率时二者必须相差"率比"）：
    //   直通     ：源帧数 / 输出比特数 = 1 / 1
    //   重新调制 ：源帧数 / 输出比特数 = 文件率 / 目标率   （DSD64->DSD128 即 1/2）
    // 比值不对 = 播放速度不对（听感就是"倍速"）或数据被重复/丢弃。
    {
        const std::size_t source_frames = reader.frames_read();
        const std::size_t output_bits = state.drained_bytes.load() * 8u;
        char buf[512];
        if (output_bits > 0) {
            const double got_ratio =
                static_cast<double>(source_frames) / static_cast<double>(output_bits);
            // 自定义源（PCM 经重新调制等）没有"文件率"这个概念，无法在这里算比值；
            // 那种模式下的源侧自证由调用方用它自己的计数器报告。
            const double want_ratio = from_file ? (file_rate / rate) : 0.0;
            // 容忍 3%：播放结束时管线里还剩一点存量没排空（链的余量 + 抽取器/插值的
            // 滤波器尾巴），表现为源侧"稍微多读了一点"。这不是漏读。
            // 判据的分辨力足够抓真正的错误 —— 历史上的 bug 是 2.0x / 4.0x 这种量级。
            // ★ 自定义源下这里**算不出**比值（不知道文件率）★ —— 那就如实说明，
            //   绝不能打一个 0/0 = 0.0000 的勾：那是"验证在说谎"，比不检查更危险。
            if (!from_file) {
                std::snprintf(buf, sizeof(buf),
                              "输出 %zu 比特；源侧比值由调用方用它的计数器核验（此处不适用）",
                              output_bits);
            } else {
                std::snprintf(buf, sizeof(buf),
                              "源消费 %zu 帧 / 输出 %zu 比特 = %.4f（应为 %.4f）%s", source_frames,
                              output_bits, got_ratio, want_ratio,
                              (std::abs(got_ratio - want_ratio) <= want_ratio * 0.03)
                                  ? "  ✓"
                                  : "  ✗ 不成比例（听感会是倍速/缺口）");
            }
        } else {
            std::snprintf(buf, sizeof(buf), "源消费 %zu 帧 / 输出 0 比特", source_frames);
        }
        result.selfcheck = buf;
        // ★ 单位判据 ★：驱动推进的 DSD 样本 / 我们写入的比特（1 比特 = 1 DSD 样本）。
        // ≈1 表示 bufferSize 的单位解释正确；≈8 表示我们只写了 1/8 —— 听感就是明显失真，
        // 而欠载计数永远是 0（生产者由回调驱动，永远"跟得上"），所以必须靠这个比值才能发现。
        if (driver_pos_valid && output_bits > 0) {
            const std::uint64_t advanced = driver_pos_last - driver_pos_start;
            result.driver_vs_written =
                static_cast<double>(advanced) / static_cast<double>(output_bits);
        }
        if (remod) {
            char extra[320];
            std::snprintf(extra, sizeof(extra),
                          "；重新调制：链 %u -> %u Hz（比率 %.4f）→ 插值 x16 → %u Hz；"
                          "源侧余量 %zu、溢出 %zu 次；产出 %zu 次调用 %zu..%zu 帧，"
                          "非 8 倍数 %zu 次%s",
                          remod->intermediate_rate(), remod->carrier_rate(),
                          remod->chain_ratio(), remod->output_rate(), remod->carry_pending(),
                          remod->overflow_events(), remod->read_calls(),
                          remod->min_produced_frames(), remod->max_produced_frames(),
                          remod->non_aligned_calls(),
                          remod->non_aligned_calls() == 0 ? "（✓ 打包起点始终对齐）"
                                                          : "（✗ 字节流会逐位错开！）");
            result.selfcheck += extra;
        }
    }

    if (remod && remod->diverged()) {
        // 发散就意味着输出已经是噪声了，绝不能当作正常完成报出去。
        result.modulator_diverged = true;
        result.note += (result.note.empty() ? "" : "；") +
                       std::string("✗ 调制器发散过（阶数 ") +
                       std::to_string(options.modulator_order) + "）：输出已是噪声";
    }
    if (remod && remod->chain_capacity_limited()) {
        result.note += (result.note.empty() ? "" : "；") + std::string("链容量受限过");
    }
    // 欠载诊断：持续欠载几乎总是"管线吞吐跟不上目标 DSD 率"，
    // 而不是数据有问题。实测 DSD128 刚好够（1.00x）、DSD256 跟不上。
    if (result.underruns > 0) {
        const double underrun_ratio =
            (result.callbacks > 0)
                ? static_cast<double>(result.underruns) / static_cast<double>(result.callbacks)
                : 0.0;
        if (underrun_ratio > 0.1) {
            result.note +=
                (result.note.empty() ? "" : "；") +
                std::string("✗ ") + std::to_string(result.underruns) + "/" +
                std::to_string(result.callbacks) +
                " 次回调没有数据可喂 —— 这是**管线吞吐跟不上目标 DSD 率**，不是数据问题。"
                "实测 DSD128(5644800) 刚好够用，DSD256(11289600) 跟不上；"
                "降到 DSD128 或使用默认（不加 --dsd-rate）";
        } else {
            // 少量欠载也**不**说成无害：它确实会在输出里留下缺口（听感是咔哒声）。
            result.note += (result.note.empty() ? "" : "；") +
                           std::string("有 ") + std::to_string(result.underruns) + "/" +
                           std::to_string(result.callbacks) +
                           " 次回调没数据（会有缺口/咔哒声；通常说明预填不足或机器瞬时被抢占）";
        }
    }
    if (!producer.error.empty()) {
        result.note += (result.note.empty() ? "" : "；") + producer.error;
    }
    result.ok = !timed_out;  // 超时（未播完）就不能算完成
    return result;
}

// ---------------------------------------------------------------------------
// PcmSource：WAV/FLAC -> 重新调制 -> DSD 字节流
// ---------------------------------------------------------------------------
struct PcmSource::Impl {
    WavReader wav;
    FlacReader flac;
    std::unique_ptr<DsdRemodSource> remod;
    bool is_wav = false;
};

PcmSource::PcmSource() : impl_(std::make_unique<Impl>()) {}
PcmSource::~PcmSource() = default;

bool PcmSource::open(const std::string& path, unsigned target_dsd_rate, int modulator_order,
                     double modulator_rho, std::string* error) {
    if (target_dsd_rate == 0) {
        if (error != nullptr) {
            *error = "PCM 变成 DSD 只能靠重新调制，必须给出目标 DSD 率（--sdm/--dsd-rate）";
        }
        return false;
    }
    // 按扩展名选读取器（大小写不敏感）
    std::string lower = path;
    for (char& c : lower) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    auto ends_with = [&lower](const char* sfx) {
        const std::string s = sfx;
        return lower.size() >= s.size() && lower.compare(lower.size() - s.size(), s.size(), s) == 0;
    };
    if (ends_with(".wav")) {
        impl_->is_wav = true;
    } else if (ends_with(".flac")) {
        impl_->is_wav = false;
    } else {
        if (error != nullptr) {
            *error = "PcmSource 只接受 .wav / .flac：" + path;
        }
        return false;
    }

    DsdRemodSource::PcmReadFn read;
    std::string open_error;
    if (impl_->is_wav) {
        if (!impl_->wav.open(path, &open_error)) {
            if (error != nullptr) {
                *error = "打开 WAV 失败：" + open_error;
            }
            return false;
        }
        input_rate_ = impl_->wav.format().sample_rate;
        channels_ = impl_->wav.format().channels;
        read = [this](hrp::dsp::ChannelBuffer& b, std::size_t n) {
            return impl_->wav.read_frames(b, n);
        };
    } else {
        if (!impl_->flac.open(path, &open_error)) {
            if (error != nullptr) {
                *error = "打开 FLAC 失败：" + open_error;
            }
            return false;
        }
        input_rate_ = impl_->flac.format().sample_rate;
        channels_ = impl_->flac.format().channels;
        read = [this](hrp::dsp::ChannelBuffer& b, std::size_t n) {
            return impl_->flac.read_frames(b, n);
        };
    }
    if (input_rate_ == 0 || channels_ == 0) {
        if (error != nullptr) {
            *error = "PCM 素材缺少采样率或通道数";
        }
        return false;
    }

    DsdRemodSource::Config cfg;
    cfg.target_rate = target_dsd_rate;
    cfg.intermediate_rate = input_rate_;  // PCM 模式下它就是**输入采样率**
    cfg.modulator_order = modulator_order;
    cfg.modulator_rho = modulator_rho;
    impl_->remod = std::make_unique<DsdRemodSource>(read, channels_, cfg);
    if (!impl_->remod->prepare(&open_error)) {
        if (error != nullptr) {
            *error = "重新调制准备失败：" + open_error;
        }
        return false;
    }

    diagnostics_ = impl_->remod->diagnostics();
    char buf[256];
    std::snprintf(buf, sizeof(buf), "PCM %u Hz / %u ch（%s）-> 重新调制到 %u Hz", input_rate_,
                  channels_, impl_->is_wav ? "WAV" : "FLAC", impl_->remod->output_rate());
    description_ = buf;

    ByteSource src;
    DsdRemodSource* remod_ptr = impl_->remod.get();
    src.read = [remod_ptr](std::uint8_t* const* dst, std::size_t frames) {
        return remod_ptr->read(dst, frames);
    };
    src.channels = channels_;
    src.output_rate = impl_->remod->output_rate();
    src.pcm_input = true;
    source_ = std::move(src);
    return true;
}

}  // namespace hrp::io::asio