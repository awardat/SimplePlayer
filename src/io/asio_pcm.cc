// ASIO PCM 输出（M2）—— 见 include/hrp/asio_pcm.hpp 的说明
//
// 结构：
//   · `Ring`      —— 单生产者/单消费者无锁环形（planar double）。生产者=主线程，消费者=驱动线程；
//   · `g_state`   —— 回调需要的**全部**状态（ASIO 的回调是 C 函数指针，必须是全局的）；
//   · `play_pcm`  —— init → 协商 → createBuffers → start → 生产循环 → stop → dispose。
//
// 三条纪律（沿用 M1 的音频线程纪律）：
//   1. `buffer_switch` 里**不分配、不打印、不阻塞**（本文件里它只做 memcpy + 定点转换）；
//   2. 所有 I/O（读文件、写转储、打印）都在主线程；
//   3. 采样类型**由驱动决定**，不认识就明确拒绝（绝不静默按 32 位写）。

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <array>
#include <windows.h>
#include <objbase.h>

#include <iasiodrv.h>

#include <mmsystem.h>  // timeBeginPeriod（提升计时器精度，见 play_pcm）

#include <algorithm>
#include <atomic>
#include <mutex>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <thread>
#include <vector>

#include <hrp/byte_ring.hpp>
#include <hrp/asio_info.hpp>
#include <hrp/asio_pcm.hpp>
#include <hrp/dsd_native.hpp>   // 位序由驱动采样类型决定（审核 C2）
#include <hrp/pcm_format.hpp>
#include <hrp/utf8_path.hpp>

namespace hrp::io::asio {
namespace {

constexpr long kMaxChannels = 32;  // ASIO 常见上限；回调里用定长数组，避免分配

// ---------------------------------------------------------------------------
// 采样类型描述
// ---------------------------------------------------------------------------
SampleTypeInfo describe_sample_type_impl(long asio_sample_type) {
    switch (asio_sample_type) {
        case ASIOSTInt16LSB:
            return {"ASIOSTInt16LSB", 16, 0, false, false, 0};
        case ASIOSTInt24LSB:
            return {"ASIOSTInt24LSB", 24, 0, false, false, 0};
        case ASIOSTInt32LSB:
            return {"ASIOSTInt32LSB", 32, 0, false, false, 0};
        case ASIOSTInt32LSB16:
            return {"ASIOSTInt32LSB16", 32, 16, false, false, 0};
        case ASIOSTInt32LSB18:
            return {"ASIOSTInt32LSB18", 32, 18, false, false, 0};
        case ASIOSTInt32LSB20:
            return {"ASIOSTInt32LSB20", 32, 20, false, false, 0};
        case ASIOSTInt32LSB24:
            return {"ASIOSTInt32LSB24", 32, 24, false, false, 0};
        case ASIOSTFloat32LSB:
            return {"ASIOSTFloat32LSB", 32, 0, true, false, 0};
        case ASIOSTFloat64LSB:
            return {"ASIOSTFloat64LSB", 64, 0, true, false, 0};
        // ★ DSD 载体（计划 §8.3 D-1）：32/33 = 1 位 DSD、40 = 8 位 DSD ★
        case ASIOSTDSDInt8LSB1:
            return {"ASIOSTDSDInt8LSB1", 1, 1, false, true, -1};   // 32：1 位、LSB first
        case ASIOSTDSDInt8MSB1:
            return {"ASIOSTDSDInt8MSB1", 1, 1, false, true, +1};   // 33：1 位、MSB first
        case ASIOSTDSDInt8NER8:
            return {"ASIOSTDSDInt8NER8", 8, 8, false, true, 0};    // 40：8 位 DSD（每字节 8 个 1 位样本）
        default:
            return {"unknown", 0, 0, false, false, 0};
    }
}

// 单通道：double [-1,1) -> 该采样类型的设备字节（**回调里调用，必须无分配**）
void write_channel(void* dst, const double* src, std::size_t frames, const SampleTypeInfo& ti) {
    if (ti.is_float) {
        if (ti.container_bits == 32) {
            auto* p = static_cast<float*>(dst);
            for (std::size_t i = 0; i < frames; ++i) {
                const double x = (src[i] < -1.0) ? -1.0 : ((src[i] > 1.0) ? 1.0 : src[i]);
                p[i] = static_cast<float>(x);
            }
        } else {
            auto* p = static_cast<double*>(dst);
            std::memcpy(p, src, frames * sizeof(double));
        }
        return;
    }
    switch (ti.container_bits) {
        case 16: {
            auto* p = static_cast<std::int16_t*>(dst);
            for (std::size_t i = 0; i < frames; ++i) {
                p[i] = static_cast<std::int16_t>(hrp::io::quantize_sample(src[i], 16));
            }
            break;
        }
        case 24: {
            auto* p = static_cast<std::uint8_t*>(dst);
            for (std::size_t i = 0; i < frames; ++i) {
                const auto v = static_cast<std::uint32_t>(hrp::io::quantize_sample(src[i], 24));
                p[i * 3 + 0] = static_cast<std::uint8_t>(v & 0xFFu);
                p[i * 3 + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
                p[i * 3 + 2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
            }
            break;
        }
        case 32: {
            auto* p = static_cast<std::int32_t*>(dst);
            for (std::size_t i = 0; i < frames; ++i) {
                p[i] = static_cast<std::int32_t>(
                    hrp::io::quantize_sample(src[i], 32, ti.valid_bits));
            }
            break;
        }
        default:
            // 不认识的类型：写静音（主线程已经因此拒绝启动，走到这里说明有 bug）
            std::memset(dst, 0, frames * (ti.container_bits / 8u));
            break;
    }
}

// 交错 double -> 交错设备字节（**主线程转储用**；与 write_channel 共用同一套量化）
void pack_interleaved(std::uint8_t* dst, const double* interleaved, std::size_t frames,
                      long channels, const SampleTypeInfo& ti) {
    const std::size_t bytes_per = ti.is_float ? (ti.container_bits / 8u) : (ti.container_bits / 8u);
    for (std::size_t i = 0; i < frames; ++i) {
        for (long c = 0; c < channels; ++c) {
            std::uint8_t* p = dst + (i * static_cast<std::size_t>(channels) +
                                     static_cast<std::size_t>(c)) *
                                        bytes_per;
            write_channel(p, interleaved + i * static_cast<std::size_t>(channels) +
                                  static_cast<std::size_t>(c),
                          1, ti);
        }
    }
}

// ---------------------------------------------------------------------------
// 无锁环形（planar）
// ---------------------------------------------------------------------------
struct Ring {
    std::vector<double> data;  // channels × cap
    std::size_t cap = 0;
    long ch = 0;
    std::atomic<std::uint64_t> w{0};
    std::atomic<std::uint64_t> r{0};

    void init(long channels, std::size_t frames) {
        ch = channels;
        cap = frames;
        data.assign(static_cast<std::size_t>(channels) * cap, 0.0);
        w.store(0, std::memory_order_relaxed);
        r.store(0, std::memory_order_relaxed);
    }
    [[nodiscard]] std::size_t avail() const noexcept {
        const std::uint64_t wi = w.load(std::memory_order_acquire);
        const std::uint64_t ri = r.load(std::memory_order_relaxed);
        return static_cast<std::size_t>(wi - ri);
    }
    [[nodiscard]] std::size_t space() const noexcept {
        const std::size_t used = avail();
        return (used >= cap) ? 0 : (cap - used);
    }
    // 生产者（主线程）：交错 double -> planar
    std::size_t write(const double* interleaved, std::size_t frames) {
        const std::uint64_t wi = w.load(std::memory_order_relaxed);
        const std::uint64_t ri = r.load(std::memory_order_acquire);
        const std::size_t used = static_cast<std::size_t>(wi - ri);
        const std::size_t free_frames = (used >= cap) ? 0 : (cap - used);
        const std::size_t n = std::min(frames, free_frames);
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t frame = static_cast<std::size_t>((wi + i) % cap);
            for (long c = 0; c < ch; ++c) {
                data[static_cast<std::size_t>(c) * cap + frame] =
                    interleaved[i * static_cast<std::size_t>(ch) + static_cast<std::size_t>(c)];
            }
        }
        w.store(wi + n, std::memory_order_release);
        return n;
    }
    // 消费者（驱动线程）：读到 planar scratch（处理环形跨界）；返回实际帧数
    std::size_t read_planar(double* const* dst, std::size_t frames) {
        const std::uint64_t ri = r.load(std::memory_order_relaxed);
        const std::uint64_t wi = w.load(std::memory_order_acquire);
        const std::size_t available = static_cast<std::size_t>(wi - ri);
        const std::size_t n = std::min(frames, available);
        for (long c = 0; c < ch; ++c) {
            const double* base = data.data() + static_cast<std::size_t>(c) * cap;
            const std::size_t start = static_cast<std::size_t>(ri % cap);
            const std::size_t first = std::min(n, cap - start);
            std::memcpy(dst[c], base + start, first * sizeof(double));
            if (n > first) {
                std::memcpy(dst[c] + first, base, (n - first) * sizeof(double));
            }
        }
        r.store(ri + n, std::memory_order_release);
        return n;
    }
};

// ---------------------------------------------------------------------------
// 回调状态（ASIO 的回调是 C 指针 ⇒ 必须全局；同一时刻只有一个流）
// ---------------------------------------------------------------------------

struct CallbackState {
    ASIOBufferInfo* infos = nullptr;
    long channels = 0;
    // 输出通道在 infos[] 里的起始下标（2026-10-29）：输入通道排在前，
    // 所以**不能**再用 infos[c] 直接当第 c 个输出（那会写到输入缓冲里）。
    long out_begin = 0;
    long out_base = 0;     // 注册的第一个输出对应的**硬件通道号**（all 模式为 0）
    long out_first = 0;    // 用户选中的起始通道（数据写到这里）
    long reg_out = 0;      // 注册了几个输出通道
    long buffer_frames = 0;
    SampleTypeInfo type_info{};
    Ring* ring = nullptr;
    double* scratch = nullptr;  // channels × buffer_frames（预分配，回调里不分配）
    std::atomic<std::uint64_t>* callbacks = nullptr;
    std::atomic<std::uint64_t>* frames_written = nullptr;
    std::atomic<std::uint64_t>* underruns = nullptr;
    // 源是否已结束：结束后环形回空时的静音是**收尾排空**，不能算欠载
    // （实测：不区分的话每次正常结束都会多记 1-2 次假欠载）
    std::atomic<bool>* source_done = nullptr;
    const std::atomic<bool>* paused = nullptr;   // 非空且为真 ⇒ 正在暂停（补静音不计欠载）
    // ★ outputReady()：提交接口（2026-10-30）★
    //   驱动项目的可用最小实现（docs/播放器改造要求-24bit与切率.md §7 坑 3 与 §7.2 第 4 条）
    //   明确要求"在 bufferSwitch 里同步填完之后再 outputReady()"。
    //   我们的症状（回调正常、欠载 0、样本时钟推进、就是没声音）正落在它列的第 4 条上。
    //   ★ 这是**提交**语义，不是预热 —— 在回调外轮询它是错的。
    IASIO* asio = nullptr;
    std::atomic<unsigned long long> output_ready_ok{0};
    std::atomic<unsigned long long> output_ready_err{0};
};

CallbackState g_state{};

// ★ 会话互斥（2026-11-02）★
//   `g_state` 是**全局单例**：回调只能找到"最后一个 play_pcm 填进去的那份状态"。
//   用户实测"点停止后有时程序退出" —— 最可能的时序是：
//   旧会话还在收尾（驱动可能延迟回调），用户又点了播放 ⇒ 新会话已经 init 并重填 g_state
//   ⇒ 旧回调写进新会话的 ring/scratch（甚至写到已释放的内存）⇒ 崩溃（所以是"有时"）。
//   这道锁把"同一时刻只有一个 ASIO 会话"变成硬约束；旧会话最多被 5 秒看门狗收掉，
//   所以新会话的等待有上界，不会永久挂住。
std::mutex g_session_mu;

// ★ "在途回调"计数（2026-11-04）★
//   用户实测：GUI 播放中点停止**有时**进程退出；Windows 事件日志是
//   `sp-gui.exe` / `ntdll.dll` / `0xc0000005` / 偏移 `0x1a12d` —— 这是**堆校验失败**被 ntdll 报出来，
//   典型成因是"写到已经释放的堆块"。
//   机制：`ASIOStop()` 返回**不等于**此刻没有回调在跑；驱动可能还有一个 callback 正在写缓冲。
//   我们原来的收尾是 `stop() → 清状态 → disposeBuffers()`，若那一下正好撞上，
//   回调就写进了刚被释放的缓冲 ⇒ 堆破坏（往往过一会儿才崩，所以"有时"）。
//   ⇒ 收尾顺序改为：`stop()` → **等在途回调归零** → 清状态 → `disposeBuffers()`。
std::atomic<int> g_callbacks_in_flight{0};

struct CallbackGuard {
    CallbackGuard() { g_callbacks_in_flight.fetch_add(1, std::memory_order_acq_rel); }
    ~CallbackGuard() { g_callbacks_in_flight.fetch_sub(1, std::memory_order_acq_rel); }
    CallbackGuard(const CallbackGuard&) = delete;
    CallbackGuard& operator=(const CallbackGuard&) = delete;
};

void buffer_switch(long index, ASIOBool /*direct_process*/) {
    const CallbackGuard in_flight;   // 让收尾能等到"回调真的退出"（见 g_callbacks_in_flight）
    CallbackState& st = g_state;
    if (st.ring == nullptr || st.infos == nullptr || st.scratch == nullptr) {
        return;
    }
    double* chans[kMaxChannels] = {};
    const long ch = std::min(st.channels, kMaxChannels);
    for (long c = 0; c < ch; ++c) {
        chans[c] = st.scratch + static_cast<std::size_t>(c) * static_cast<std::size_t>(st.buffer_frames);
    }
    const auto want = static_cast<std::size_t>(st.buffer_frames);
    const std::size_t got = st.ring->read_planar(chans, want);
    if (got < want) {
        // 供不上：补静音并计数。**只有"源还没结束却供不上"才算欠载** ——
        // 源结束后的静音是收尾排空（否则每次正常结束都会记 1-2 次假欠载）。
        for (long c = 0; c < ch; ++c) {
            std::memset(chans[c] + got, 0, (want - got) * sizeof(double));
        }
        // ★ 暂停期补的静音不算欠载（2026-12-09）★ 否则暂停一次就多记一串假欠载。
        const bool paused_now =
            (st.paused != nullptr) && st.paused->load(std::memory_order_relaxed);
        if (!paused_now &&
            (st.source_done == nullptr || !st.source_done->load(std::memory_order_relaxed))) {
            st.underruns->fetch_add(1, std::memory_order_relaxed);
        }
    }
    // 只写"选中的那几路"，其它已注册输出写静音（2026-10-29）：
    // register_all_outputs 时我们注册了整条总线，未用的通道必须给静音而不是保持驱动里的旧内容。
    const long bytes = static_cast<long>(want) * static_cast<long>(st.type_info.container_bits / 8u);
    for (long j = 0; j < st.reg_out; ++j) {
        void* dst = st.infos[st.out_begin + j].buffers[index];
        if (dst == nullptr) { continue; }
        const long src = (st.out_base + j) - st.out_first;
        if (src >= 0 && src < ch) {
            write_channel(dst, chans[src], want, st.type_info);
        } else {
            // 未选中的输出通道：写静音（不是"写完再清"——那会把自己刚写的数据也清掉）
            std::memset(dst, 0, static_cast<std::size_t>(bytes));
        }
    }
    st.callbacks->fetch_add(1, std::memory_order_relaxed);
    st.frames_written->fetch_add(want, std::memory_order_relaxed);
    // ★ 填完之后立刻 outputReady()（2026-10-30）★
    //   依据：docs/播放器改造要求-24bit与切率.md §7 坑 3 与 §7.2 第 4 条 ——
    //   "在 bufferSwitch 里同步填完，然后再 outputReady()"。
    //   这是**提交**语义（告诉驱动这批数据已就绪），不是预热，所以在回调外轮询它没有意义。
    if (st.asio != nullptr) {
        const ASIOError ore = st.asio->outputReady();
        if (ore == ASE_OK || ore == ASE_SUCCESS) {
            st.output_ready_ok.fetch_add(1, std::memory_order_relaxed);
        } else {
            st.output_ready_err.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void sample_rate_did_change(ASIOSampleRate /*rate*/) {}

// ★ asioMessage 调用统计（2026-10-29 正式保留，进自报）★
//   为什么要它：MOTU 的零回调有两种成因，必须当场区分 ——
//     ① 驱动**根本没问** kAsioSupportsTimeInfo(7) ⇒ 它没走流式通路；
//     ② 问了、我们答了 1，流仍不回调 ⇒ 问题在驱动/设备侧（我们这个宿主没做错）。
//   没有这个计数就只能猜（"是不是我们答错了选择器"）。
//   详见 docs/研究报告-ASIO零回调-timeInfo门控.md 与 研究报告-ASIO-init失败与零回调.md。
std::atomic<long> g_msg_total{0};
std::atomic<long> g_msg_sel[16];
// ★ 对 kAsioSupportsTimeInfo(7) 的回答（2026-10-29 可调）★
//   1 = "支持"（ASIO 规范的正常回答）；
//   0x4D4F5455 = 'MOTU' —— 反汇编里驱动会拿这个值做私有判据（this+0x152），
//   这可能是它真正用来启用流式的握手。用环境变量 SP_ASIO_TIMEINFO_REPLY 可切换，
//   便于在真机上一次性做完 A/B（不改代码再测一轮）。
std::atomic<long> g_timeinfo_reply{1};

long asio_message(long selector, long /*value*/, void* /*message*/, double* /*opt*/) {
    g_msg_total.fetch_add(1);
    if (selector >= 0 && selector < 16) { g_msg_sel[selector].fetch_add(1); }
    switch (selector) {
        case kAsioSelectorSupported:
        case kAsioEngineVersion:
            return 1;
        // ★ kAsioSupportsTimeInfo 必须**答支持**（2026-10-29 定位到的零回调根因）★
        //   MOTU（MFWAASIO.DRV 4.0.9.2178）在 `createBuffers` 末尾会问选择器 7：
        //     答非 0 ⇒ 驱动把内部标志 +0x151 置 1，**启用流式通路**（bufferSwitch 才会来）；
        //     答 0   ⇒ 该标志保持 0，会话回调走非流式分支后直接返回 ⇒ **一次 bufferSwitch 都没有**。
        //   实测对照：同一台设备、相隔数秒，答 0 的宿主 0 回调，答 1 的探针 85 回调。
        //   依据：`docs/研究报告-ASIO零回调-timeInfo门控.md`（含反汇编与运行期抓到的 selector 7/8）。
        //   ★ 前提已满足 ★ 本文件的 `callbacks_s.bufferSwitchTimeInfo` 是非空的
        //   （转发到 buffer_switch），所以声明支持 timeInfo 不会让驱动调到空指针。
        case kAsioSupportsTimeInfo:
            return g_timeinfo_reply.load();
        // timecode 仍**不支持**：我们不用 SMPTE，Keep 让驱动走时间戳之外的最简路径。
        case kAsioSupportsTimeCode:
            return 0;
        default:
            return 0;
    }
}

ASIOTime* buffer_switch_time_info(ASIOTime* params, long index, ASIOBool direct_process) {
    if (params != nullptr && params->timeInfo.flags & kSystemTimeValid) {
        // 有时间戳时走同一条路径（本实现不依赖时间戳）
    }
    buffer_switch(index, direct_process);
    return params;
}

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------
[[nodiscard]] std::string hresult_text(long hr) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return buf;
}

[[nodiscard]] std::uint64_t asio_sample_count(const ASIOSamples& s) {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(s.hi)) << 32) |
           static_cast<std::uint64_t>(static_cast<std::uint32_t>(s.lo));
}

// 转储：真送到驱动的字节（主线程写）
struct DumpSink {
    HANDLE file = INVALID_HANDLE_VALUE;
    std::string path;
    std::uint64_t bytes = 0;
    std::string error;

    void open_once() {
        if (file != INVALID_HANDLE_VALUE) {
            return;
        }
        wchar_t wpath[32768] = {};
        const DWORD got = ::GetEnvironmentVariableW(L"SP_DUMP_PCM", wpath, 32768);
        if (got == 0) {
            return;  // 没要求
        }
        if (got >= 32768) {
            error = "SP_DUMP_PCM 的路径太长";
            file = INVALID_HANDLE_VALUE;
            return;
        }
        const HANDLE h = ::CreateFileW(wpath, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            error = "无法创建转储文件（错误码 " + std::to_string(::GetLastError()) +
                    "）：" + hrp::core::wide_to_utf8(wpath);
            return;
        }
        file = h;
        path = hrp::core::wide_to_utf8(wpath);
    }
    void write(const void* data, std::size_t size) {
        if (file == INVALID_HANDLE_VALUE || size == 0) {
            return;
        }
        DWORD written = 0;
        if (::WriteFile(file, data, static_cast<DWORD>(size), &written, nullptr) != 0) {
            bytes += written;
        } else if (error.empty()) {
            error = "写入转储文件失败（错误码 " + std::to_string(::GetLastError()) + "）";
        }
    }
    void close() {
        if (file != INVALID_HANDLE_VALUE) {
            ::CloseHandle(file);
            file = INVALID_HANDLE_VALUE;
        }
    }
};

struct AsioHandle {
    IASIO* asio = nullptr;
    ~AsioHandle() {
        if (asio != nullptr) {
            asio->Release();
        }
    }
};

struct ComGuard {
    HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool owned = SUCCEEDED(hr);
    ~ComGuard() {
        if (owned) {
            ::CoUninitialize();
        }
    }
};

// 把一个驱动报告解析成 CLSID（从注册表键名或 CLSID 文本）
[[nodiscard]] bool resolve_driver(const std::string& want, DriverReport& out, std::string& error) {
    std::string enum_error;
    const std::vector<DriverReport> drivers = enumerate_drivers(&enum_error, false);
    if (drivers.empty()) {
        error = "注册表里没有 ASIO 驱动" + (enum_error.empty() ? "" : "（" + enum_error + "）");
        return false;
    }
    for (const DriverReport& d : drivers) {
        if (want.empty() || d.registry_name == want || d.clsid == want) {
            out = d;
            return true;
        }
    }
    error = "找不到指定的 ASIO 驱动：" + want + "；可用的是：";
    for (std::size_t i = 0; i < drivers.size(); ++i) {
        error += (i == 0 ? "" : "、") + drivers[i].registry_name;
    }
    return false;
}

}  // namespace

SampleTypeInfo describe_sample_type(long asio_sample_type) {
    return describe_sample_type_impl(asio_sample_type);
}

// ★ `--src auto`（ASIO 侧）用的探测：**逐档设一次再读回**，只认"真的落上了"的率（2026-10-21）★
// 为什么不能只信 `canSampleRate`：实测 MUSILAND 的 ASIO 驱动对 352800 返回 ASE_OK，
// 但 `setSampleRate(352800)` 之后回读是 **176400**（它的 PCM 上限是 176.4k，352.8k 只给 DSD）。
// 只信 canSampleRate 会让 auto 选到一个"跑不起来"的档，播放在协商阶段才失败 —— 用户看到的是
// "明明说支持却放不了"。所以这里真设一次、读回、再还原。
// 副作用（已在头文件说明）：探测期间会改设备采样率，结束时**还原**成探测前的值。
bool probe_driver_rates(const std::string& driver, std::vector<double>* rates, std::string* error) {
    if (rates == nullptr) {
        if (error != nullptr) { *error = "rates 为空"; }
        return false;
    }
    rates->clear();

    ComGuard com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE) {
        if (error != nullptr) { *error = "CoInitializeEx 失败"; }
        return false;
    }
    DriverReport rep;
    std::string derr;
    if (!resolve_driver(driver, rep, derr)) {
        if (error != nullptr) { *error = derr; }
        return false;
    }
    CLSID clsid{};
    const std::wstring clsid_w = hrp::core::utf8_to_wide(rep.clsid);
    if (FAILED(::CLSIDFromString(clsid_w.c_str(), &clsid))) {
        if (error != nullptr) { *error = "CLSID 无法解析"; }
        return false;
    }
    AsioHandle handle;
    const HRESULT hr = ::CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, clsid,
                                          reinterpret_cast<void**>(&handle.asio));
    if (FAILED(hr) || handle.asio == nullptr) {
        if (error != nullptr) { *error = "CoCreateInstance 失败"; }
        return false;
    }
    IASIO* asio = handle.asio;
    if (asio->init(nullptr) == ASIOFalse) {
        if (error != nullptr) { *error = "ASIO init 失败"; }
        return false;
    }
    ASIOSampleRate orig = 0.0;
    (void)asio->getSampleRate(&orig);
    const double candidates[] = {44100.0, 48000.0, 88200.0, 96000.0, 176400.0,
                                 192000.0, 352800.0, 384000.0, 705600.0};
    for (const double cand : candidates) {
        if (asio->canSampleRate(cand) != ASE_OK) { continue; }
        if (asio->setSampleRate(cand) != ASE_OK) { continue; }
        ASIOSampleRate got = 0.0;
        (void)asio->getSampleRate(&got);
        if (got == cand) { rates->push_back(cand); }
    }
    if (orig > 0.0) { (void)asio->setSampleRate(orig); }
    // ASIO 没有 exit()：实例由 AsioHandle 的析构 Release（与播放路径一致）
    if (rates->empty()) {
        if (error != nullptr) { *error = "驱动没有任何能真正落上的采样率"; }
        return false;
    }
    return true;
}

const char* describe_io_format(long asio_io_format_type) {
    if (asio_io_format_type == kASIOPCMFormat) {
        return "PCM";
    }
    if (asio_io_format_type == kASIODSDFormat) {
        return "DSD";
    }
    return "invalid/unspecified";
}

// ---- 端口组（2026-10-29）----
// 分组规则：**相邻且同名**的通道算一组。驱动给的通道名就是 WASAPI 端点名的来源
// （MOTU：`Main Out 1-2` ↔ `MOTU Main Out 1-2`），所以按名字聚比按固定 2 路切可靠。
namespace {

std::vector<AsioPortGroup> port_groups(const DriverReport& report, bool want_input) {
    std::vector<AsioPortGroup> groups;
    std::size_t ordinal = 0;   // 方向内的 0 基序号（ASIO 全局号输入从 15 起，容易误解）
    std::size_t i = 0;
    while (i < report.channels.size()) {
        if (report.channels[i].is_input != want_input) {
            ++i;
            continue;
        }
        AsioPortGroup g;
        g.name = report.channels[i].name;
        g.first_channel = static_cast<long>(ordinal);
        g.type_uniform = true;
        g.bank_disabled =
            (g.name.empty() || g.name.find("Bank Disabled") != std::string::npos);
        std::size_t j = i;
        while (j < report.channels.size() && report.channels[j].is_input == want_input &&
               report.channels[j].name == g.name) {
            if (g.channels == 0) {
                g.sample_type = report.channels[j].sample_type;
            } else if (report.channels[j].sample_type != g.sample_type) {
                g.type_uniform = false;
            }
            ++g.channels;
            ++j;
            ++ordinal;
        }
        groups.push_back(std::move(g));
        i = j;
    }
    return groups;
}

}  // namespace

std::vector<AsioPortGroup> output_port_groups(const DriverReport& report) {
    return port_groups(report, false);
}

std::vector<AsioPortGroup> input_port_groups(const DriverReport& report) {
    return port_groups(report, true);
}
PcmPlaybackResult play_pcm(const PcmFillFn& fill, long source_channels,
                           const PcmPlaybackOptions& options) {
    // 整个会话期间持有这把锁（见 g_session_mu 的说明）
    std::lock_guard<std::mutex> session_lock(g_session_mu);
    PcmPlaybackResult r;
    auto fail = [&](const std::string& m) {
        r.error = m;
        return r;
    };
    // 分步自报：出问题时能看出**死在哪一步**（否则只有一行"=== 播放 ==="之后什么都没有）
    auto step = [&](const std::string& s) {
        if (options.on_step) {
            options.on_step(s);
        }
    };

    // ★ 判据钩子（2026-10-23）★ 用来验证"打开阶段超时"这条判据真的会触发：
    //   `SP_ASIO_OPEN_DELAY_MS=<n>` ⇒ 在打开阶段先睡 n 毫秒，模拟"驱动卡在打开里"。
    //   与 bounded_call.hpp 的 SP_BOUNDED_CALL_PROBE_MS 同一类东西：只给判据用，正常播放不设它。
    //   为什么需要它：本机实测这台驱动的打开阶段 **不到 1 ms**，用 `--device-timeout-ms 1`
    //   都抓不住超时路径 ⇒ 没有这个钩子，那条失败分支就"写了但从没跑过"。
    if (const char* d = std::getenv("SP_ASIO_OPEN_DELAY_MS")) {
        const long ms = std::atol(d);
        if (ms > 0) {
            step("[判据] SP_ASIO_OPEN_DELAY_MS=" + std::to_string(ms) + " ⇒ 打开阶段先睡这么久");
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        }
    }

    if (!fill) {
        return fail("源回调为空");
    }
    if (options.channels <= 0 || options.channels > kMaxChannels) {
        return fail("通道数非法（1..32）：" + std::to_string(options.channels));
    }
    if (source_channels != options.channels) {
        return fail("源的通道数（" + std::to_string(source_channels) +
                    "）与请求的输出通道数（" + std::to_string(options.channels) +
                    "）不一致；本项目不做通道映射");
    }

    ComGuard com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE) {
        return fail("CoInitializeEx 失败：" + hresult_text(com.hr));
    }
    // ★ 提升计时器精度到 1 ms ★
    // 默认精度下 sleep_for(1ms) 实际可能睡 15.6 ms：环满之后每轮只补回"这段时间消费掉的量"，
    // 稳态刚好卡在需求线上，抖动就欠载（实测 3 次）。ASIO 宿主普遍这么做。
    const bool timer_raised = (::timeBeginPeriod(1) == TIMERR_NOERROR);
    struct TimerGuard {
        bool raised = false;
        ~TimerGuard() {
            if (raised) {
                ::timeEndPeriod(1);
            }
        }
    } timer_guard{timer_raised};

    step("[1/6] 解析驱动（只读注册表，不激活 COM）");
    DriverReport driver;
    std::string resolve_error;
    if (!resolve_driver(options.driver, driver, resolve_error)) {
        return fail(resolve_error);
    }
    r.registry_name = driver.registry_name;

    CLSID clsid{};
    const std::wstring clsid_w = hrp::core::utf8_to_wide(driver.clsid);
    if (FAILED(::CLSIDFromString(clsid_w.c_str(), &clsid))) {
        return fail("CLSID 无法解析：" + driver.clsid);
    }
    // ★ 切率"滞后一次 init"的补偿 —— 预热会话（2026-10-29 宿主机实测）★
    //   实测（docs/宿主机实测-2026-10-29.md §3.1）：`setSampleRate(X)` 返回 ASE_OK、
    //   `getSampleRate` 也回读 X，但**通道表与硬件时钟仍停在上一档** ⇒ 本趟会话 0 回调；
    // ★ 只 init 一次：切率同实例 + 等硬件锁时钟（2026-10-29 用户实测 + 宿主机报告附录 A.3）★
    //   之前的做法是"预热实例 init+setSampleRate+Release"再"新实例 init 开流" ——
    //   一次播放**两次 init/Release**。宿主机报告的蓝屏分析（0xD1 落在 MFWAWAVE64 的 DMA 拷贝循环）
    //   明确指出诱因是**驱动被反复加载/卸载**，并给出约束："不要连续快速创建/销毁音频流"。
    //   实测症状也吻合：那样做能出声，但**破碎**；不那样做（不切率时）则**无声**。
    //   ⇒ 现在改成单实例：init →（需要时）setSampleRate → **等硬件锁时钟** → 继续建缓冲。
    //     等待放在 setSampleRate 之后、getBufferSize/getChannelInfo 之前，
    //     所以后面读到的缓冲与通道表都是新档的。
    // ★ 可选：预热会话（两次 init）（2026-11-02）★
    //   依据：宿主机报告 §3.1 —— `setSampleRate` 只是登记，**下一次 ASIOInit 才真正生效**。
    //   用户还观察到：硬件用**内部时钟**，切率后要重新锁 PLL 约 3 秒，
    //   而"在 setSampleRate 之后等 3 秒"期间设备**根本没切**（等于白等，切换发生在后面某一步）。
    //   ⇒ 正确顺序应是：先起一个"只 init + setSampleRate 并等锁定"的临时会话，
    //     让切换与锁定都发生在它里面；随后真正的会话 init 时，硬件已经是新档且已锁定。
    //   ★ 注意历史 ★ 1541 版做过这件事但"无声" —— 后来查明那是 `memset` 被并进写入分支造成的
    //     （§10.79），与预热方案无关。所以这里用开关重新验证，而不是直接改默认。
    // ★ 默认开启（2026-11-02 用户实测）★
    //   现象：默认路径下 GUI 显示"已送出 44100 帧（= 1 秒）… 已停止"，**之后设备才切采样率**，
    //   重播时设备已切好 ⇒ 一次起播必然先失败一次（6 秒）。
    //   ⇒ 不是"等待位置"的小问题，而是**切换发生在 start 之后**：DMA 重启把回调打断了。
    //   预热把"切换 + 锁时钟"放到 start 之前完成，起播就不再失败。
    //   `SP_ASIO_PREWARM=0` 可关掉（回到旧行为，用于 A/B 或该驱动不接受两次 init 时）。
    const char* pw_env = std::getenv("SP_ASIO_PREWARM");
    // 预热里已经等过硬件锁时钟 ⇒ 主会话**不要重复等**。
    // 实测（2026-11-04 用户）：GUI 切率时偶发"播放没有数据（已重开设备仍为 0 帧）⇒ 停止"——
    // 因为主会话里还有一处 sleep(settle_ms)（外加一段已证明无效的轮询等待），
    // 与预热的 3 秒叠加后总耗时约 9 秒，直接撞上 GUI 的 6 秒零帧看门狗。
    bool settle_done = false;
    const bool prewarm_on = (pw_env == nullptr) || (std::string(pw_env) != "0");
    if (prewarm_on && options.rate > 0.0) {
        AsioHandle warm;
        if (SUCCEEDED(::CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, clsid,
                                         reinterpret_cast<void**>(&warm.asio))) &&
            warm.asio != nullptr &&
            warm.asio->init(options.host_window) != ASIOFalse) {
            ASIOSampleRate cur = 0.0;
            (void)warm.asio->getSampleRate(&cur);
            if (cur > 0.0 && std::fabs(cur - options.rate) > 0.5) {
                const ASIOError we = warm.asio->setSampleRate(options.rate);
                r.prewarm_used = true;
                r.prewarm_rate = options.rate;
                step("[预热] 切率 " + std::to_string(static_cast<int>(cur)) + " → " +
                     std::to_string(static_cast<int>(options.rate)) + " Hz（ASIOError " +
                     std::to_string(static_cast<long>(we)) + "）；本趟不建缓冲");
                if (options.settle_ms > 0) {
                    step("[预热] 等硬件锁时钟 " + std::to_string(options.settle_ms) +
                         " ms（内部时钟要重新锁 PLL）");
                    std::this_thread::sleep_for(std::chrono::milliseconds(options.settle_ms));
                    r.settle_ms_used = static_cast<long>(options.settle_ms);
                    settle_done = true;   // 主会话不再重复等
                }
            }
        }
        // warm 到此 Release ⇒ 下面主会话的 init 就是"生效的那一次"
    }
    AsioHandle handle;
    // ★ 驱动的 CLSID 同时就是请求的 IID（见 asio_info.cc 的说明）★
    const HRESULT create_hr = ::CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, clsid,
                                                 reinterpret_cast<void**>(&handle.asio));
    if (FAILED(create_hr) || handle.asio == nullptr) {
        return fail("CoCreateInstance 失败：" + hresult_text(create_hr));
    }
    step("[2/6] 驱动 COM 对象已创建（CLSID 同时作为 IID 请求）");
    IASIO* asio = handle.asio;

    char name[32] = {};
    (void)asio->getDriverName(name);
    r.driver_name = name;
    step("[3/6] 初始化驱动（ASIOInit）");
    // ★ 这里**不能**用工作线程加超时 ★（实测 2026-10-18）：
    // IASIO 对象是在**本线程**用 CoCreateInstance 拿到的，而 stop()/disposeBuffers()/
    // getSamplePosition() 也在本线程调用；把 init/createBuffers/start 挪到别的线程，
    // 就是"同一 COM 对象跨 apartment 使用"——WASAPI 侧这么做过，**4/4 崩溃**，
    // gdb 现场：main → AudioRenderer::run → WasapiOutput::prefill → AudioSes.dll → SIGSEGV。
    // 真要给驱动调用设上限，正确做法是**整段会话放在同一个工作线程上**（见 README 第六节的记录）。
    // ★ sysRef 传宿主窗口（2026-10-29）★ 参考探针传 GetConsoleWindow()，我们原来传 nullptr。
    //   有些驱动用这个句柄建自己的隐藏窗口/挂消息泵；nullptr 会让它走不同分支。
    if (asio->init(options.host_window) == ASIOFalse) {
        char message[124] = {};
        asio->getErrorMessage(message);
        return fail(std::string("ASIO init 失败") +
                    (message[0] != '\0' ? "：" + std::string(message) : ""));
    }

    long in_ch = 0;
    long out_ch = 0;
    if (asio->getChannels(&in_ch, &out_ch) != ASE_OK) {
        return fail("ASIOGetChannels 失败");
    }
    // ★ 指定输出端口（2026-10-29）：起始通道 + 通道数不能越过驱动的输出通道数 ★
    //   不指定时 first_output_channel = 0 ⇒ 与以前行为完全一致。
    if (options.first_output_channel < 0) {
        return fail("起始输出通道非法（不能为负）：" +
                    std::to_string(options.first_output_channel));
    }
    if (options.first_output_channel + options.channels > out_ch) {
        return fail("请求的输出端口越界：起始通道 " +
                    std::to_string(options.first_output_channel) + " + " +
                    std::to_string(options.channels) + " 路 > 驱动只有 " +
                    std::to_string(out_ch) + " 个输出通道");
    }
    if (out_ch < options.channels) {
        return fail("驱动的输出通道只有 " + std::to_string(out_ch) + " 个，而请求了 " +
                    std::to_string(options.channels) + " 个");
    }

    r.channels = options.channels;
    r.first_output_channel = options.first_output_channel;
    r.output_channels_used = options.channels;

    // ---- 驱动当前的 IO / 总线格式：**只回读，绝不设置** ----
    // 设置（kAsioSetIoFormat + kASIODSDFormat）是"切到 DSD"，不在本项目范围内；
    // 回读则是只读的，用来回答"为什么面板上总线状态显示 PCM"。
    // 老方案在 createBuffers 之前把它切到 DSD（详见 reference/asio_play-完整版.cpp:620-636）。
    {
        ASIOIoFormat io_now{};
        io_now.FormatType = kASIOFormatInvalid;
        const ASIOError io_err = asio->future(kAsioGetIoFormat, &io_now);
        if (io_err == ASE_SUCCESS || io_err == ASE_OK) {
            r.io_format_query_ok = true;
            r.io_format_type = static_cast<long>(io_now.FormatType);
            r.io_format_name = describe_io_format(r.io_format_type);
        } else {
            r.io_format_name = "unknown";
            r.io_format_error = "驱动不支持回读 IO 格式（ASIOFuture(kAsioGetIoFormat) 返回 " +
                                std::to_string(static_cast<long>(io_err)) + "）";
        }
    }



    // ---- 采样率：读回 + 必要时设置 ----
    ASIOSampleRate current = 0.0;
    if (asio->getSampleRate(&current) != ASE_OK) {
        return fail("ASIOGetSampleRate 失败");
    }
    const double want_rate = (options.rate > 0.0) ? options.rate : current;
    r.requested_rate = want_rate;
    // ★ 排障开关：SP_ASIO_NO_SETRATE=1 ⇒ **不切采样率**，用驱动当前率 ★
    //   依据：参考探针只在命令行给 `--rate` 时才 setSampleRate，而 `run_stream_matrix`
    //   跑探针时**没给** `--rate` ⇒ 探针全程用驱动当前率，却拿到 85 次回调。
    //   我们总是切到源率 —— 如果该驱动在"被切率后"不给回调，这就是差别所在。
    bool skip_set_rate = false;
    if (const char* nsr = std::getenv("SP_ASIO_NO_SETRATE"); nsr != nullptr && nsr[0] == '1') {
        skip_set_rate = true;
        step("实验：SP_ASIO_NO_SETRATE=1 ⇒ 不切采样率（用驱动当前 " +
             std::to_string(static_cast<int>(current)) + " Hz）");
    }
    if (!skip_set_rate && want_rate != current) {
        const ASIOError can_err = asio->canSampleRate(want_rate);
        r.can_sample_rate_result = static_cast<long>(can_err);
        if (can_err != ASE_OK) {
            return fail("驱动不接受采样率 " + std::to_string(static_cast<int>(want_rate)) +
                        " Hz（当前 " + std::to_string(static_cast<int>(current)) +
                        " Hz，ASIOCanSampleRate=" + std::to_string(static_cast<long>(can_err)) + "）");
        }
        r.set_sample_rate_called = true;
        // ★ `setSampleRate` 失败要**退避重试**，不能立刻放弃，更不能连打 ★
        //   依据：`docs/方案-切率死机彻底修复.md` §1.1 与 `方案-切率死机-客户端代码片段.md` §4.3 ——
        //   驱动重配要 2~3 秒，这期间反复调用会让它在重配路径里自我叠加，
        //   最终把转换 DPC 的缓冲区释放掉（use-after-free）⇒ 0xD1 蓝屏（`MFWAWAVE64+0x47C7`）。
        //   所以：**只对"临时性"错误**按 1s → 2s → 4s → 8s 退避重试；参数类错误立刻放弃。
        //   （`ASE_InvalidParameter` / `ASE_InvalidMode` 等重试一万次也没用，只会更危险。）
        ASIOError set_err = asio->setSampleRate(want_rate);
        r.set_sample_rate_result = static_cast<long>(set_err);
        if (set_err != ASE_OK) {
            const bool transient = (set_err == ASE_HWMalfunction || set_err == ASE_NotPresent ||
                                    set_err == ASE_SPNotAdvancing);
            if (transient) {
                int delay_ms = 1000;
                for (int attempt = 1; attempt <= 5 && set_err != ASE_OK; ++attempt) {
                    step("setSampleRate 失败（ASIOError " + std::to_string(static_cast<long>(set_err)) +
                         "，临时性）⇒ " + std::to_string(delay_ms) + " ms 后第 " +
                         std::to_string(attempt) + " 次重试");
                    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
                    delay_ms = std::min(delay_ms * 2, 8000);
                    set_err = asio->setSampleRate(want_rate);
                    r.set_sample_rate_result = static_cast<long>(set_err);
                    r.sample_rate_retries = attempt;
                }
            } else {
                step("setSampleRate 失败（ASIOError " + std::to_string(static_cast<long>(set_err)) +
                     "，非临时性）⇒ 不重试（重试只会把驱动拽回重配路径）");
            }
        }
        // ★ 切率之后等硬件锁时钟（2026-10-29 用户实测：约 3 秒；等的是硬件，不是回读值）★
        //   报告 §3.1 说"下一次 init 才生效"，但那样每次播放要 init 两次；
        //   报告附录 A.3 又明确"不要连续快速创建/销毁音频流"。
        //   折中：同一实例上等硬件锁完再继续（后续 getBufferSize/getChannelInfo 读到的就是新档）。
        // 预热已经等过就不再等（否则总耗时约 9 秒，撞 GUI 的 6 秒零帧看门狗）
        if (set_err == ASE_OK && options.settle_ms > 0 && !settle_done) {
            step("切率后等待硬件锁时钟 " + std::to_string(options.settle_ms) + " ms");
            std::this_thread::sleep_for(std::chrono::milliseconds(options.settle_ms));
            r.settle_ms_used = static_cast<long>(options.settle_ms);
            r.prewarm_used = true;   // 沿用这个字段表示"做了切率补偿"
        }
        if (set_err != ASE_OK) {
            r.note = "setSampleRate 被拒绝（ASIOError " + std::to_string(static_cast<long>(set_err)) +
                     "）";
        }
    }
    if (asio->getSampleRate(&current) == ASE_OK) {
        r.actual_rate = current;
    }
    if (r.actual_rate != want_rate) {
        r.note = (r.note.empty() ? "" : r.note + "；") + "设置后立刻回读是 " +
                 std::to_string(static_cast<int>(r.actual_rate)) +
                 " Hz（与请求不符，稍后在流运行后再回读一次为准）";
    }

    // ★ 定位"设备到底在哪一步真正切换"（2026-11-02 用户实测）★
    //   用户观察：自报显示"切率后等待 3000 ms"期间设备**根本没切**，到下一步才切。
    //   ⇒ 那 3000 ms 是白等（白拖慢启动 3 秒），而真正的切换发生在后面某一步 ——
    //     开流瞬间时钟未锁，正好是"随机噼啪"的候选原因。
    //   这里在三个位置各回读一次，让"哪一步切"可观察（面板才是真相，回读值只作对照）。
    auto probe_rate = [&](const char* where) {
        ASIOSampleRate got = 0.0;
        const ASIOError e = asio->getSampleRate(&got);
        step(std::string("[回读] ") + where + "：驱动声称 " +
             (e == ASE_OK ? std::to_string(static_cast<int>(got)) + " Hz"
                          : std::string("读取失败")));
    };
    probe_rate("setSampleRate 之后");

    // ---- 缓冲长度：读回（min/max/preferred）----
    long min_buf = 0;
    long max_buf = 0;
    long preferred = 0;
    long granularity = 0;
    if (asio->getBufferSize(&min_buf, &max_buf, &preferred, &granularity) != ASE_OK) {
        return fail("ASIOGetBufferSize 失败");
    }
    r.min_buffer = min_buf;
    r.max_buffer = max_buf;
    r.preferred_buffer = preferred;
    const long buffer_frames = (preferred > 0) ? preferred : min_buf;
    if (buffer_frames <= 0) {
        return fail("驱动没有给出可用的缓冲长度");
    }

    // ---- 采样类型：读回（getChannelInfo），全通道必须一致 ----
    long sample_type = 0;
    for (long c = 0; c < options.channels; ++c) {
        ASIOChannelInfo info{};
        info.channel = options.first_output_channel + c;   // 绝对通道号
        info.isInput = ASIOFalse;
        if (asio->getChannelInfo(&info) != ASE_OK) {
            return fail("ASIOGetChannelInfo 失败（通道 " + std::to_string(c) + "）");
        }
        if (c == 0) {
            sample_type = static_cast<long>(info.type);
        } else if (static_cast<long>(info.type) != sample_type) {
            return fail("各输出通道的采样类型不一致（通道 0=" + std::to_string(sample_type) +
                        "，通道 " + std::to_string(c) + "=" +
                        std::to_string(static_cast<long>(info.type)) +
                        "）；本实现不支持逐通道不同类型");
        }
    }
    step("[4/6] 已协商：采样率 " + std::to_string(static_cast<int>(r.actual_rate)) + " Hz、" +
         describe_sample_type_impl(sample_type).name + "、" + std::to_string(buffer_frames) +
         " 帧缓冲");
    SampleTypeInfo type_info = describe_sample_type_impl(sample_type);
    // ★ "16 in 32" / "24 in 32"：覆盖有效位（2026-10-29）★
    //   容器仍由驱动给（MOTU 恒 32），这里只改"按几位量化"，结果照样左对齐补零。
    //   依据：MOTU 只收 DWORD 对齐的容器（KS 层实测），24 位素材必须以 32 容器 + 24 有效送达。
    if (options.valid_bits_override != 0 &&
        options.valid_bits_override < type_info.container_bits) {
        type_info.valid_bits = options.valid_bits_override;
        step("有效位：强制 " + std::to_string(options.valid_bits_override) + " 位（容器 " +
             std::to_string(type_info.container_bits) + " 位，左对齐补零）");
    }
    r.sample_type = sample_type;
    r.sample_type_name = type_info.name;
    if (type_info.container_bits == 0) {
        return fail("驱动给出的采样类型不支持：" + std::to_string(sample_type) +
                    "（支持 Int16/Int24/Int32/Int32LSB16..24/Float32/Float64）");
    }

    // ---- 环形缓冲与回调状态 ----
    Ring ring;
    const std::size_t ring_frames =
        std::max<std::size_t>(static_cast<std::size_t>(options.ring_ms) *
                                  static_cast<std::size_t>(r.actual_rate > 0.0 ? r.actual_rate : 48000.0) /
                                  1000u,
                              static_cast<std::size_t>(buffer_frames) * 4u);
    ring.init(options.channels, ring_frames);
    std::vector<double> scratch(static_cast<std::size_t>(options.channels) *
                                static_cast<std::size_t>(buffer_frames));
    std::atomic<std::uint64_t> callbacks{0};
    std::atomic<std::uint64_t> frames_written{0};
    std::atomic<std::uint64_t> underruns{0};
    std::atomic<bool> source_done_flag{false};
    g_state.infos = nullptr;  // 稍后填
    g_state.channels = options.channels;
    g_state.buffer_frames = buffer_frames;
    g_state.type_info = type_info;
    g_state.ring = &ring;
    g_state.scratch = scratch.data();
    g_state.callbacks = &callbacks;
    g_state.frames_written = &frames_written;
    g_state.underruns = &underruns;
    g_state.source_done = &source_done_flag;
    g_state.paused = options.pause;

    // ---- createBuffers ----
    // ★ 必须把**输入通道也注册上**（2026-10-29 实测）★
    //   证据：MOTU 的探针注册 14 进 + 14 出时回调 85 次；加 `--out-only 2`
    //   （不注册输入、只注册 2 个输出）后**回调 0 次** —— 同一台设备、同一份探针代码。
    //   所以对这类"多路双向"设备，只注册输出通道时驱动不产生回调。
    //   本播放器只写输出，输入缓冲**只注册不使用**（不读、不提交），代价是
    //   `in_reg × 缓冲帧 × 4 字节 × 2` 的驱动侧内存（14 进 × 512 帧 ≈ 57 KB）。
    //   `register_inputs = false` 可关掉（给"只支持输出的驱动"或排障用）。
    ASIOBufferInfo infos[kMaxChannels] = {};
    long in_reg = 0;
    if (options.register_inputs) {
        const long room = kMaxChannels - options.channels;
        in_reg = std::min(in_ch, room > 0 ? room : 0);
    }
    long slot = 0;
    for (long c = 0; c < in_reg; ++c) {
        infos[slot].isInput = ASIOTrue;
        infos[slot].channelNum = c;
        infos[slot].buffers[0] = nullptr;
        infos[slot].buffers[1] = nullptr;
        ++slot;
    }
    // ★ 先查一次时钟源（2026-10-29 对齐探针）★
    //   参考探针在 init 之后、createBuffers 之前会调 getClockSources（只查询、不改设置）。
    //   有些驱动用这次查询初始化内部的时钟/同步状态；缺失时可能走"没有时钟"的分支。
    //   我们只**记录**，不 setClockSource（改用户的硬件设置不在本工具职责内）。
    {
        ASIOClockSource clocks[8] = {};
        long n_clocks = 8;
        const ASIOError clk = asio->getClockSources(clocks, &n_clocks);
        r.clock_sources = (clk == ASE_OK) ? n_clocks : 0;
        r.clock_query_result = static_cast<long>(clk);
        if (clk == ASE_OK && n_clocks > 0) {
            std::string desc;
            for (long i = 0; i < n_clocks && i < 8; ++i) {
                if (i != 0) { desc += " | "; }
                desc += (clocks[i].name[0] != '\0') ? clocks[i].name : "(无名)";
                if (clocks[i].isCurrentSource != 0) { desc += "（当前）"; }
            }
            step("时钟源：" + std::to_string(n_clocks) + " 个 — " + desc);
        } else if (clk != ASE_OK) {
            step("时钟源：驱动未提供（ASIOError " + std::to_string(static_cast<long>(clk)) + "）");
        }
    }

    // 注册多少个输出、从哪个硬件通道开始：
    //   · 默认（register_all_outputs = false）：只注册选中的那一组，
    //     base = first_output_channel、个数 = channels ⇒ 与旧行为完全一致；
    //   · register_all_outputs = true：注册**整条输出总线**（base = 0、个数 = 驱动输出数），
    //     数据只写进选中的那几路，其余写静音。
    //   为什么要这个开关：参考探针成功时注册的是 14 进 + **14 出**，
    //   而我们平时只注册 2 出 —— 需要实测确认"整条总线都交给驱动"是不是它的前提。
    long out_base = options.first_output_channel;
    long reg_out = options.channels;
    if (options.register_all_outputs) {
        const long room_out = kMaxChannels - slot;
        out_base = 0;
        reg_out = std::min(out_ch, room_out > 0 ? room_out : options.channels);
    }
    if (out_base + reg_out > out_ch) {
        reg_out = out_ch - out_base;   // 夹到合法范围（调用方已校验过，这里兜底）
    }

    const long out_begin = slot;
    for (long c = 0; c < reg_out; ++c) {
        infos[slot].isInput = ASIOFalse;
        infos[slot].channelNum = out_base + c;
        infos[slot].buffers[0] = nullptr;
        infos[slot].buffers[1] = nullptr;
        ++slot;
    }
    g_state.infos = infos;
    g_state.out_begin = out_begin;
    g_state.out_base = out_base;
    g_state.out_first = options.first_output_channel;
    g_state.reg_out = reg_out;
    // ★ 两个排障开关（2026-11-02）：用来二分"随机小声噼啪"的三种嫌疑 ★
    //   SP_ASIO_NO_OUTPUT_READY=1 ⇒ 回调里**不调用** outputReady（对照"是不是提交太频繁"）
    //   SP_ASIO_SINGLE_CALLBACK=1 ⇒ 只注册 bufferSwitch（timeInfo 既答 0 也不注册，二者必须一致）
    //   背景：MOTU + ASIO 有随机小声噼啪；同一曲 WASAPI 正常、其他播放器在 MOTU 正常
    //   ⇒ 只可能是我们这个宿主的回调行为与别人不同。
    const bool no_output_ready =
        (std::getenv("SP_ASIO_NO_OUTPUT_READY") != nullptr &&
         std::getenv("SP_ASIO_NO_OUTPUT_READY")[0] == '1');
    const bool single_callback =
        (std::getenv("SP_ASIO_SINGLE_CALLBACK") != nullptr &&
         std::getenv("SP_ASIO_SINGLE_CALLBACK")[0] == '1');
    g_state.asio = no_output_ready ? nullptr : asio;   // 回调里用它调 outputReady()（提交）
    if (no_output_ready) { step("[排障] 回调里不调 outputReady"); }
    if (single_callback) { step("[排障] 只注册 bufferSwitch（不注册 timeInfo 回调）"); }
    ASIOCallbacks callbacks_s{};
    callbacks_s.bufferSwitch = &buffer_switch;
    callbacks_s.sampleRateDidChange = &sample_rate_did_change;
    callbacks_s.asioMessage = &asio_message;
    callbacks_s.bufferSwitchTimeInfo = single_callback ? nullptr : &buffer_switch_time_info;
    if (asio->createBuffers(infos, slot, buffer_frames, &callbacks_s) != ASE_OK) {
        g_state.infos = nullptr;
        return fail("ASIOCreateBuffers 失败（" + std::to_string(in_reg) + " 进 + " +
                    std::to_string(reg_out) + " 出 × " +
                    std::to_string(buffer_frames) + " 帧）");
    }
    r.input_channels_registered = in_reg;
    r.output_channels_registered = reg_out;
    r.buffer_frames = buffer_frames;
    probe_rate("createBuffers 之后");
    // ★ 等待位置可切换（2026-11-02）★
    //   用户实测：在 setSampleRate 之后等 3000 ms 期间设备**根本没切**，到下一步才切
    //   ⇒ 默认那 3 秒白等。用 SP_ASIO_SETTLE_AFTER=createbuffers 可把等待挪到
    //   createBuffers 之后（也就是"真正的切换点之后"）再等，用来验证"等对了位置"是否消除噼啪。
    if (r.set_sample_rate_called && options.settle_ms > 0 &&
        std::getenv("SP_ASIO_SETTLE_AFTER") != nullptr &&
        std::string(std::getenv("SP_ASIO_SETTLE_AFTER")) == "createbuffers") {
        step("排障：在 createBuffers 之后等硬件锁时钟 " +
             std::to_string(options.settle_ms) + " ms");
        std::this_thread::sleep_for(std::chrono::milliseconds(options.settle_ms));
        r.settle_ms_used += static_cast<long>(options.settle_ms);
    }
    step("[5/6] ASIOCreateBuffers 成功（" + std::to_string(in_reg) + " 进 + " +
         std::to_string(reg_out) + " 出 × " + std::to_string(buffer_frames) + " 帧）");

    // ---- 转储 ----
    DumpSink dump;
    dump.open_once();

    // ---- 生产缓冲与预填（start **之前**）----
    // ★ 生产块大小与 ASIO 缓冲无关 ★：ASIO 缓冲可能只有 256 帧（5.8 ms @44.1k），
    // 每轮只生产 256 帧会让主线程跟不上（Windows 的 sleep_for(1ms) 实际可能睡 15.6 ms
    // ⇒ 生产 16k 帧/秒 < 44.1k 需求）⇒ 实测 582 次欠载。改成每轮尽量填满环形。
    // ★ 单轮产出的帧数（2026-10-19 修高码率欠载）★
    // 原来 4096 帧：在 384 kHz 下只有 **10.7 ms** 的音频，而下面那个 `sleep_for(1 ms)`
    // 在 Windows 上**实际睡 ~15.6 ms**（默认计时器粒度，实测）⇒ 一轮只能供 4096 帧，
    // 吞吐 = 4096 / 15.6 ms = **262 帧/ms**，而 384 kHz 的消耗是 **384 帧/ms**
    // ⇒ 环形缓冲永远填不满 ⇒ 边缘欠载（实测 8× 时 103 次）。
    // 96 kHz 时消耗只有 96 帧/ms < 262，所以低码率看不出来。
    // 现在 8192 帧：一轮最多 21.3 ms 的音频 @384k，且**环有空位时不再睡**（见循环尾）⇒
    // 吞吐由"生产速度"而不是"计时器粒度"决定。
    constexpr std::size_t kProduceFrames = 8192;
    std::vector<double> block(kProduceFrames * static_cast<std::size_t>(options.channels));
    std::vector<std::uint8_t> packed(kProduceFrames * static_cast<std::size_t>(options.channels) *
                                     (type_info.container_bits / 8u));
    bool source_done = false;
    std::uint64_t from_source = 0;
    std::uint64_t limit = options.max_frames;

    // 预填：start 之后 5.8 ms 内就会有第一次回调，环形空着必然欠载（实测 1 次）。
    // 目标 = 环形容量的 **1/2**（本机 500 ms ⇒ 250 ms 余量）——1/4 实测仍会漏 1 次。
    {
        const std::size_t target = ring.cap / 2;
        while (ring.avail() < target) {
            if (limit != 0 && from_source >= limit) {
                break;
            }
            const std::size_t want = std::min<std::size_t>(kProduceFrames, target - ring.avail());
            const std::size_t got = fill(block.data(), want);
            if (got == 0) {
                source_done = true;
                source_done_flag.store(true, std::memory_order_relaxed);
                break;
            }
            ring.write(block.data(), got);
            from_source += got;
            pack_interleaved(packed.data(), block.data(), got, options.channels, type_info);
            dump.write(packed.data(), got * static_cast<std::size_t>(options.channels) *
                                          (type_info.container_bits / 8u));
        }
    }

    // ---- start ----
    if (asio->start() != ASE_OK) {
        char message[124] = {};
        asio->getErrorMessage(message);
        asio->disposeBuffers();
        g_state.infos = nullptr;
        return fail(std::string("ASIOStart 失败") +
                    (message[0] != '\0' ? "：" + std::string(message) : ""));
    }

    // ★ 流已经跑起来，再回读一次采样率 ★（见头文件里 actual_rate_streaming 的说明）
    {
        ASIOSampleRate streaming = 0.0;
        if (asio->getSampleRate(&streaming) == ASE_OK && streaming > 0.0) {
            r.actual_rate_streaming = streaming;
        }
    }
    probe_rate("ASIOStart 之后");
    step("[6/6] ASIOStart 成功 —— 开始播放（Ctrl+C 可优雅中断）");
    // ★ 打开阶段到此结束 ★（2026-10-23 新增 on_opened）
    //   调用方（CLI）把整段会话放在**一个工作线程**里跑，主线程只盯这个里程碑：
    //   超过 `--device-timeout-ms` 还没到 ⇒ 说明驱动卡在打开阶段
    //   （CoCreateInstance / init / createBuffers / start 之一），明确失败退出，而不是无声卡死。
    //   为什么不能只给 init() 设上限：ASIO 驱动是 COM 对象，init/建缓冲/启动必须在**同一个线程**。
    if (options.on_opened) { options.on_opened(); }
    // ---- 主循环：生产（唯一的 I/O 点）----
    const auto t0 = std::chrono::steady_clock::now();
    bool interrupted = false;
    bool stalled = false;
    auto last_progress = t0;
    std::uint64_t last_callbacks = callbacks.load(std::memory_order_relaxed);
    auto last_callback_time = t0;
    // ★ 传输"点着"阶段（2026-10-29 实测必要）★
    //   证据：参考探针（asio_probe.exe）在 `start()` 之后的主循环里，等不到缓冲就调
    //   `outputReady()`，其注释写明 "Some drivers need the host to poll outputReady() to
    //   prime the transport (chicken-and-egg)"。本播放器原来**从不调用**它 ⇒
    //   MOTU 上 `ASIOStart` 返回 ASE_OK，但一次回调也没有（探针 85 次）。
    //   只在**首次回调之前**轮询（≤ 每 20 ms 一次）；驱动若答"不支持"就立刻停，不反复打搅。
    bool output_ready_done = false;   // true = 已收到回调，或驱动明确不支持
    std::uint64_t output_ready_ok = 0;
    std::uint64_t output_ready_err = 0;
    auto last_output_ready = t0;
    for (;;) {
        if (options.should_stop && options.should_stop()) {
            interrupted = true;
            step("收到中断请求 —— 优雅收尾（排空后停止，仍会给出完整自报）");
            break;
        }
        // 首次回调之前：把传输点着（收到回调即停；驱动不支持也停）
        if (!output_ready_done) {
            if (callbacks.load(std::memory_order_relaxed) != 0) {
                output_ready_done = true;
            } else {
                const auto now_ready = std::chrono::steady_clock::now();
                const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     now_ready - last_output_ready).count();
                if (gap >= 20) {
                    last_output_ready = now_ready;
                    const ASIOError ore = asio->outputReady();
                    if (ore == ASE_OK || ore == ASE_SUCCESS) {
                        ++output_ready_ok;
                    } else {
                        ++output_ready_err;
                        output_ready_done = true;   // 该驱动不支持：不要再问
                    }
                }
            }
        }
        // ★ 暂停：**不生产、不累加**（2026-12-09 用户实测）★
        //   原来的写法是"暂停时 fill 吐静音并返回 frames"，而主循环把这批静音
        //   当成"从源取到的帧数"累进 `from_source`（见下面 `from_source += got`）：
        //   暂停期间按设备速率把余量攒满 `max_frames` ⇒ 判定"播完" ⇒ 日志 `ASIO 结束：OK`
        //   ⇒ 上层当成曲终去切下一首。**这就是"暂停超过剩余播放时间就跳下一曲"的真正原因。**
        //   正确做法：暂停时不向 ring 供数据；ring 里的余量放完后回调自己补静音
        //   （回调里 `got < want` 的 memset 分支），既不用我们供数、也不推进 `from_source`。
        if (options.pause != nullptr && options.pause->load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        const std::size_t space = ring.space();
        std::size_t want = std::min<std::size_t>(space, kProduceFrames);
        if (limit != 0) {
            if (from_source >= limit) {
                want = 0;
            } else {
                want = std::min<std::size_t>(want, static_cast<std::size_t>(limit - from_source));
            }
        }
        if (want > 0) {
            const std::size_t got = fill(block.data(), want);
            if (got > 0) {
                ring.write(block.data(), got);
                from_source += got;
                // 转储：把"交给驱动的内容"按设备格式写出（主线程，不在回调里）
                const std::size_t frames = got;
                pack_interleaved(packed.data(), block.data(), frames, options.channels, type_info);
                dump.write(packed.data(), frames * static_cast<std::size_t>(options.channels) *
                                              (type_info.container_bits / 8u));
            } else {
                source_done = true;
                source_done_flag.store(true, std::memory_order_relaxed);
            }
        }
        const bool limit_reached = (limit != 0) && (from_source >= limit);
        if (limit_reached && !source_done) {
            // ★ 达到 --seconds 时源并未结束，但**我们不再供数据**；
            // 此后回调补的静音属于收尾，不该算欠载（实测：不置位会多记 1-2 次假欠载）。
            source_done_flag.store(true, std::memory_order_relaxed);
        }
        if ((source_done || limit_reached) && ring.avail() == 0) {
            // ★ 退出前必须置位 ★：达到 --seconds 限制时源并未结束，
            // 但**我们不再供数据了**；stop() 之前可能还有回调补静音，那不该算欠载。
            source_done_flag.store(true, std::memory_order_relaxed);
            break;
        }
        // ---- 进度（节流；没有它，长文件看起来就是"没反应"）----
        if (options.on_progress && options.progress_ms != 0) {
            const auto now = std::chrono::steady_clock::now();
            const auto since = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   now - last_progress).count();
            if (since >= static_cast<long long>(options.progress_ms)) {
                last_progress = now;
                const double rate = (r.actual_rate > 0.0) ? r.actual_rate : 48000.0;
                options.on_progress(
                    static_cast<double>(frames_written.load(std::memory_order_relaxed)) / rate,
                    callbacks.load(std::memory_order_relaxed),
                    underruns.load(std::memory_order_relaxed));
            }
        }
        // ---- ★ 看门狗 ★：驱动不回调时不能一直等下去 ----
        if (options.stall_ms != 0) {
            const std::uint64_t cb_now = callbacks.load(std::memory_order_relaxed);
            if (cb_now != last_callbacks) {
                // ★ 每收到一次回调就调一次 outputReady（2026-10-29）★
                //   参考探针在主循环里就是这么做的（检测到新 buffer 后立刻调）；
                //   ASIO 里它是"告诉驱动这块数据已经写好"的可选优化，MOTU 需要它才持续给回调。
                if (output_ready_ok > 0 || !output_ready_done) {
                    const ASIOError ore2 = asio->outputReady();
                    if (ore2 == ASE_OK || ore2 == ASE_SUCCESS) {
                        ++output_ready_ok;
                    } else {
                        ++output_ready_err;
                        output_ready_done = true;
                    }
                }
                last_callbacks = cb_now;
                last_callback_time = std::chrono::steady_clock::now();
            } else {
                const auto idle = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - last_callback_time).count();
                if (idle >= static_cast<long long>(options.stall_ms)) {
                    stalled = true;
                    break;
                }
            }
        }
        // ★ 只有"环满、确实无事可做"时才让出 CPU（2026-10-19 修）★
        // 原来无条件 `sleep_for(1 ms)`：在 Windows 上它是 **~15.6 ms**（默认计时器粒度），
        // 于是生产者被计时器粒度限速 ⇒ 高输出码率（384k）供不上。
        // 环里有空位时应该**连续生产**（这是经典的生产者写法），把缓冲尽快填满。
        if (want == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } else {
            std::this_thread::yield();
        }
    }
    const auto t1 = std::chrono::steady_clock::now();

    // 回调内的提交次数 + 回调外轮询的次数，合并进同一对字段（用户只看"提交成功多少次"）
    r.output_ready_ok = static_cast<long>(output_ready_ok) +
                        static_cast<long>(g_state.output_ready_ok.load());
    r.output_ready_err = static_cast<long>(output_ready_err) +
                         static_cast<long>(g_state.output_ready_err.load());

    // ---- 收尾：先停、再等回调退出、最后释放 ----
    asio->stop();
    // ★ 等"在途回调"归零（2026-11-04）★
    //   `ASIOStop()` 返回不代表此刻没有回调在写缓冲；不等就直接 disposeBuffers，
    //   那个回调会写进刚被释放的内存 ⇒ 堆破坏（Windows 事件日志里是 ntdll + 0xc0000005，
    //   偏移落在堆校验附近，而且往往晚一点才崩，所以表现为"有时"）。
    {
        int waited = 0;
        while (g_callbacks_in_flight.load(std::memory_order_acquire) != 0 && waited < 500) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            ++waited;
        }
        r.callback_drain_ms = waited;
        if (waited >= 500) {
            r.note = (r.note.empty() ? "" : r.note + "；") +
                     "收尾时仍有回调在跑（等 500 ms 未归零）";
        }
    }
    // 自证：驱动样本时钟 / 我们写入的帧数
    ASIOSamples pos{};
    ASIOTimeStamp ts{};
    if (asio->getSamplePosition(&pos, &ts) == ASE_OK) {
        const std::uint64_t drv = asio_sample_count(pos);
        const std::uint64_t wr = frames_written.load(std::memory_order_relaxed);
        if (wr != 0) {
            r.driver_vs_written = static_cast<double>(drv) / static_cast<double>(wr);
        }
    }
    // ★ 先让回调彻底失效，再释放缓冲（2026-11-02）★
    //   顺序很重要：某些驱动在 stop()/disposeBuffers() 之后**还会再回调一次**。
    //   只清 infos 时，回调虽然会提前返回，但 `st.asio` 仍指向即将 Release 的对象；
    //   这里把整份状态清空，回调一进来就看到全空 ⇒ 直接返回，不碰任何已失效指针。
    g_state.infos = nullptr;
    g_state.ring = nullptr;
    g_state.scratch = nullptr;
    g_state.asio = nullptr;
    g_state.callbacks = nullptr;
    g_state.frames_written = nullptr;
    g_state.underruns = nullptr;
    g_state.source_done = nullptr;
    g_state.paused = nullptr;
    asio->disposeBuffers();
    dump.close();

    step("已停止流并释放缓冲（收尾）");
    r.callbacks = callbacks.load(std::memory_order_relaxed);
    r.frames_written = frames_written.load(std::memory_order_relaxed);
    r.frames_from_source = from_source;
    r.underruns = underruns.load(std::memory_order_relaxed);
    r.seconds = std::chrono::duration<double>(t1 - t0).count();
    r.dump_path = dump.path;
    r.dump_bytes = dump.bytes;
    r.dump_error = dump.error;
    r.interrupted = interrupted;
    r.stalled = stalled;
    if (r.stalled) {
        // ★ 附上 asioMessage 的调用统计（2026-10-29）★ 这是区分"谁的责任"的唯一现场证据：
        //   0 次      ⇒ 驱动根本没进流式通路（连 selector 7 都没问）；
        //   问过 7    ⇒ 我们答了"支持"（返回 1），流仍不回调 ⇒ 驱动/设备侧。
        //   没有这行，只能猜"是不是我们答错了选择器"。
        char msg_stat[200];
        std::snprintf(msg_stat, sizeof(msg_stat),
                      " [asioMessage 共 %ld 次：selector 1(能力查询)=%ld 2(引擎版本)=%ld "
                      "7(timeInfo)=%ld 8(timeCode)=%ld]",
                      g_msg_total.load(), g_msg_sel[1].load(), g_msg_sel[2].load(),
                      g_msg_sel[7].load(), g_msg_sel[8].load());
        r.error = "看门狗：驱动在 " + std::to_string(options.stall_ms) +
                  " ms 内没有任何回调 ⇒ ASIO 流没有真正跑起来（回调 " +
                  std::to_string(r.callbacks) + " 次，写入 " + std::to_string(r.frames_written) +
                  " 帧）。常见原因：设备被其它程序独占、驱动面板占着设备、"
                  "或该驱动不接受当前采样率/缓冲长度。" + msg_stat;
    } else {
        // ★ 用户中断**不是**错误 ★（实测踩过：把 interrupted 计入 ok 会让 ASIO 路径
        // 在 Ctrl+C 时报 FAIL/退出 1，而 WASAPI 路径报 PASS/退出 0 —— 两条路径语义不一致）。
        // ok = "流本身跑得对不对"；interrupted 由独立标志承载，调用方据此措辞与判分。
        r.ok = (r.underruns == 0) && (r.error.empty());
        if (!r.ok && r.error.empty()) {
            r.error = "发生 " + std::to_string(r.underruns) + " 次欠载（环形缓冲供不上）";
        }
    }
    return r;
}

}  // namespace hrp::io::asio

namespace hrp::io::asio {

// ============================================================================
// native DSD 播放（M4-U3）
// ============================================================================
// 口径来自真机实测（计划 §8.7-⑤）：DSD 模式下驱动按 **176,400 样本/秒、每个样本 8 个 DSD 位** 计；
// bufferSize = 32,768 样本/通道（185.7 ms）；`bufferInfos[i].buffers[idx]` 是**字节指针**。
// 生产者（本函数的主线程）做文件 I/O；`bufferSwitch` **只做内存拷贝**（M1-f 纪律）。
namespace {

constexpr unsigned kMaxCh = 8;
// DSD 静音图样（MSB-first，即类型 33 的字节值）
constexpr std::uint8_t kDsdSilenceMsb1 = 0x69;

struct DsdNativeState {
    hrp::io::ByteRing* ring[kMaxCh] = {};
    unsigned channels = 2;
    long buffer_bytes = 0;
    ASIOBufferInfo* infos = nullptr;
    std::atomic<std::uint64_t> callbacks{0};
    std::atomic<std::uint64_t> bytes{0};
    std::atomic<bool> running{true};
};

DsdNativeState* g_dsd = nullptr;

void dsd_buffer_switch(long index, ASIOBool /*process_now*/) {
    const CallbackGuard in_flight;   // 与 PCM 同样的"在途回调"保护
    DsdNativeState* st = g_dsd;
    if (st == nullptr || !st->running.load(std::memory_order_relaxed)) {
        return;
    }
    const std::size_t n = static_cast<std::size_t>(st->buffer_bytes);
    std::uint64_t total = 0;
    for (unsigned c = 0; c < st->channels; ++c) {
        auto* dst = static_cast<std::uint8_t*>(st->infos[c].buffers[index]);
        const std::size_t got = st->ring[c]->read(dst, n);
        if (got < n) {
            std::memset(dst + got, kDsdSilenceMsb1, n - got);   // 欠载补 DSD 静音（不补 0 ✗）
        }
        total += got;
    }
    st->callbacks.fetch_add(1, std::memory_order_relaxed);
    st->bytes.fetch_add(total, std::memory_order_relaxed);
}

void dsd_sample_rate_did_change(ASIOSampleRate) {}
long dsd_asio_message(long selector, long /*value*/, void* /*message*/, double* /*opt*/) {
    if (selector == kAsioSelectorSupported) { return 1; }
    if (selector == kAsioEngineVersion) { return 2; }
    return 0;
}
ASIOCallbacks dsd_callbacks() {
    ASIOCallbacks cb{};
    cb.bufferSwitch = &dsd_buffer_switch;
    cb.sampleRateDidChange = &dsd_sample_rate_did_change;
    cb.asioMessage = &dsd_asio_message;
    cb.bufferSwitchTimeInfo = nullptr;   // ★ 参考实现：让驱动走最简单的 bufferSwitch ★
    return cb;
}

}  // namespace

DsdNativeResult play_dsd_native(const DsdNativeOptions& options) {
    // 与 PCM 共用同一把会话锁：`g_dsd` 也是全局单例，两个会话并发会互相踩
    std::lock_guard<std::mutex> session_lock(g_session_mu);
    DsdNativeResult r;
    auto fail = [&r](const std::string& m) { r.error = m; return r; };
    auto step = [&options](const std::string& m) {
        if (options.on_step) { options.on_step(m); }
    };

    ComGuard com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE) { return fail("CoInitializeEx 失败"); }

    step("[DSD 1/6] 解析驱动");
    DriverReport driver;
    std::string derr;
    if (!resolve_driver(options.driver, driver, derr)) { return fail(derr); }
    r.registry_name = driver.registry_name;

    CLSID clsid{};
    const std::wstring clsid_w = hrp::core::utf8_to_wide(driver.clsid);
    if (FAILED(::CLSIDFromString(clsid_w.c_str(), &clsid))) { return fail("CLSID 无法解析"); }
    AsioHandle handle;
    const HRESULT hr = ::CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, clsid,
                                          reinterpret_cast<void**>(&handle.asio));
    if (FAILED(hr) || handle.asio == nullptr) { return fail("CoCreateInstance 失败"); }
    IASIO* asio = handle.asio;
    char name[32] = {};
    (void)asio->getDriverName(name);
    r.driver_name = name;

    step("[DSD 2/6] ASIOInit");
    if (asio->init(options.host_window) == ASIOFalse) { return fail("ASIO init 失败"); }

    // ★ 收尾守卫（2026-10-20 补）★ 切过 DSD 之后，**任何**离开路径（正常结束 / 失败 / 中断）都必须：
    //   stop → disposeBuffers → 切回 **PCM 格式** → 恢复切之前的**采样率**，并回读作为见证。
    //   原来这里只有 stop + disposeBuffers ⇒ 驱动停在 DSD、系统回不到默认 PCM
    //   （用户实测 2026-10-20：面板一直显示 2.824M DSD，且能听到残余底噪）。
    struct DsdRestore {
        IASIO* asio = nullptr;
        DsdNativeState* st = nullptr;
        DsdNativeResult* out = nullptr;
        ASIOSampleRate rate_before = 0.0;
        ASIOSampleRate restore_rate = 0.0;   // 0 = 用 rate_before
        bool switched = false;
            // ★ 只要**改过采样率**就必须恢复（2026-10-26 审核 C6）★
            //   原来只看 switched（切过 DSD 格式才置真）：若"设率成功、切格式失败"，
            //   守卫直接 return，驱动就被留在 2.8224 MHz 上，而 IO 格式还是 PCM ——
            //   系统里其它播放会跟着出问题。
        bool rate_changed = false;
        bool buffers = false;
        bool started = false;
        bool done = false;
        void finish() {
            if (done || asio == nullptr) { return; }
            done = true;
            if (st != nullptr) { st->running.store(false); }
            if (started) { (void)asio->stop(); started = false; }
            // ★ 先等在途回调退出，再让回调失效、再释放缓冲（理由同 PCM 收尾）★
            {
                int waited = 0;
                while (g_callbacks_in_flight.load(std::memory_order_acquire) != 0 && waited < 500) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    ++waited;
                }
            }
            g_dsd = nullptr;
            if (buffers) { (void)asio->disposeBuffers(); buffers = false; }
            if (!switched && !rate_changed) { return; }
            switched = false;
            ASIOIoFormat pcm{};
            pcm.FormatType = kASIOPCMFormat;
            (void)asio->future(kAsioSetIoFormat, &pcm);
            const ASIOSampleRate target = (restore_rate > 0.0) ? restore_rate : rate_before;
            if (target > 0.0) { (void)asio->setSampleRate(target); }
            ASIOSampleRate rr = 0.0;
            (void)asio->getSampleRate(&rr);
            ASIOIoFormat back{};
            const ASIOError ge = asio->future(kAsioGetIoFormat, &back);
            const bool read_ok = (ge == ASE_OK || ge == ASE_SUCCESS);
            if (out != nullptr) {
                out->rate_before = static_cast<double>(rate_before);
                out->restore_target = static_cast<double>(target);
                out->rate_after = static_cast<double>(rr);
                out->io_format_name_after = read_ok ? describe_io_format(back.FormatType)
                                                    : std::string("unknown");
                out->restored = read_ok && (back.FormatType == kASIOPCMFormat) &&
                                ((target <= 0.0) || (rr == target));
            }
            g_dsd = nullptr;
        }
        ~DsdRestore() { finish(); }
    } guard;
    // ★ 失败路径也必须**先 finish() 再返回**（2026-10-26 审核 C6 的连带发现）★
    //   `return r;` 会在局部对象析构**之前**把 r 拷贝出去，所以只在析构里 finish() 的话，
    //   失败时"采样率有没有恢复"这个结果**传不出去**（实测：注入切格式失败时收尾全是 0/未恢复）。
    //   成功路径末尾本来就显式调了 finish()，这里补齐失败路径。
    auto fail_dsd = [&](const std::string& m) {
        guard.finish();
        return fail(m);
    };
    guard.asio = asio;
    guard.out = &r;
    guard.restore_rate = static_cast<ASIOSampleRate>(options.restore_rate);

    step("[DSD 4/6] 设采样率（DSD 率 = 载体率 × 16）");
    // ★ 参考 reference/asio_play-完整版.cpp:3-8 —— SDK 的 DSD 章节要求：
    //   ① setSampleRate(**DSD 率**，如 2,822,400) ② 再 kAsioSetIoFormat(DSD) ③ 最后 createBuffers ★
    const ASIOSampleRate dsd_rate = static_cast<ASIOSampleRate>(options.rate * 16.0);
    {
        // 记下切之前的采样率（收尾要恢复它，否则系统停在我们设的 DSD 率上）
        ASIOSampleRate rb = 0.0;
        (void)asio->getSampleRate(&rb);
        guard.rate_before = rb;
    }
    {
        const ASIOError ce = asio->canSampleRate(dsd_rate);
        if (ce != ASE_OK) { return fail_dsd("驱动不接受 DSD 率 " + std::to_string(dsd_rate)); }
        // ★ 设率失败时的回退（2026-10-21，TOPPING 实测）★
        //   用户另一台机器（TOPPING USB DAC，native 支持到 DSD512）上，**先设率**这一步直接失败；
        //   有些驱动（Thesycon 系的常见行为）只在**切到 DSD 格式之后**才接受 DSD 率。
        //   所以：先按 SDK 顺序试；失败了就"先切格式、再设率"再试一次，两种顺序都记进自报。
        bool rate_ok = (asio->setSampleRate(dsd_rate) == ASE_OK);
        if (rate_ok) { guard.rate_changed = true; }   // 改过率 ⇒ 收尾必须恢复
        const char* rate_order = "先设率";
        if (!rate_ok) {
            ASIOIoFormat pre{};
            pre.FormatType = kASIODSDFormat;
            const ASIOError pfe = asio->future(kAsioSetIoFormat, &pre);
            if (pfe == ASE_OK || pfe == ASE_SUCCESS) {
                guard.switched = true;   // 切过 DSD ⇒ 收尾必须切回 PCM
                rate_ok = (asio->setSampleRate(dsd_rate) == ASE_OK);
                if (rate_ok) { guard.rate_changed = true; }
                rate_order = "先切 DSD 格式、再设率";
            }
        }
        if (!rate_ok) {
            return fail_dsd("setSampleRate(" + std::to_string(dsd_rate) +
                        ") 失败（先设率、先切 DSD 格式两种顺序都试过）—— 驱动不接受这个 DSD 率");
        }
        r.note = std::string("设率顺序：") + rate_order;
        ASIOSampleRate cur = 0.0;
        (void)asio->getSampleRate(&cur);
        r.actual_rate = static_cast<double>(cur);
        if (cur != dsd_rate) {
            r.note = "驱动把采样率停在 " + std::to_string(static_cast<double>(cur)) +
                     " Hz（请求 " + std::to_string(dsd_rate) + "）";
        }
        // ② 切 DSD 格式（**必须 rate 之后、createBuffers 之前**）
        ASIOIoFormat fmt{};
        fmt.FormatType = kASIODSDFormat;
        // ★ 判据钩子（2026-10-26 审核 C6）★ `SP_ASIO_FAIL_IOFORMAT=1` 让这一步失败，
        //   用来验证"设率成功、切格式失败"时采样率**仍然被恢复**（守卫只看 switched 时不会恢复）。
        ASIOError fe = asio->future(kAsioSetIoFormat, &fmt);
        if (const char* inj = std::getenv("SP_ASIO_FAIL_IOFORMAT"); inj != nullptr && inj[0] != 0 &&
            inj[0] != '0') {
            fe = ASE_NotPresent;
        }
        if (fe != ASE_OK && fe != ASE_SUCCESS) { return fail_dsd("驱动拒绝切到 DSD 格式"); }
        guard.switched = true;   // ⇒ 从这里往后，任何返回都必须经过守卫切回 PCM
        // ★ 切换之后再读类型（切换之前读到的是 PCM 的类型）★
        {
            ASIOChannelInfo info{};
            info.channel = options.first_output_channel;
            info.isInput = ASIOFalse;
            if (asio->getChannelInfo(&info) != ASE_OK) { return fail_dsd("ASIOGetChannelInfo 失败"); }
            r.sample_type = static_cast<long>(info.type);
            const SampleTypeInfo ti = describe_sample_type_impl(r.sample_type);
            r.sample_type_name = ti.name;
            if (!ti.is_dsd) {
                return fail_dsd("切到 DSD 后驱动报的不是 DSD 类型：" + std::string(ti.name));
            }
        }
        // ★ 切换之后再确认一次采样率（2026-10-21 实测）★ 驱动有时把率留在 **176,400（= 载体率）**上，
        //   那一次 start 之后 **0 回调** ⇒ 看起来像"驱动不回调"，其实是码率不对。这里重试一次；
        //   仍然不对就**明确失败**，不要让它变成 5 秒后的"0 回调"（那种报错会把人引向错误方向）。
        {
            ASIOSampleRate after = 0.0;
            (void)asio->getSampleRate(&after);
            if (after != dsd_rate) {
                (void)asio->setSampleRate(dsd_rate);
                ASIOSampleRate again = 0.0;
                (void)asio->getSampleRate(&again);
                after = again;
            }
            r.actual_rate = static_cast<double>(after);
            if (after != dsd_rate) {
                return fail_dsd("切到 DSD 后驱动把采样率停在 " + std::to_string(static_cast<double>(after)) +
                            " Hz（请求 " + std::to_string(dsd_rate) +
                            "）—— 码率会不对，明确失败（而不是静默播噪声）");
            }
        }
    }

    step("[DSD 3/6] 读通道采样类型");
    step("[DSD 5/6] createBuffers");
    long bmin = 0, bmax = 0, bpref = 0, bgran = 0;
    if (asio->getBufferSize(&bmin, &bmax, &bpref, &bgran) != ASE_OK) { return fail_dsd("getBufferSize 失败"); }
    r.buffer_frames = bpref;
    // ★ bufferSize 的单位是 **DSD 样本数**（参考实现 reference/asio_play-完整版.cpp:23），
    //   每 8 个样本 = 1 字节 ⇒ 每通道的**字节数** = bpref / 8 ★
    const long buffer_bytes = (bpref > 0) ? (bpref / 8) : 0;
    if (buffer_bytes == 0) { return fail_dsd("驱动给的 bufferSize 为 0"); }
    long ch_in = 0, ch_out = 0;
    if (asio->getChannels(&ch_in, &ch_out) != ASE_OK) { return fail_dsd("getChannels 失败"); }
    if (ch_out < options.channels) { return fail_dsd("输出通道不足"); }

    static ASIOBufferInfo infos[kMaxCh];
    for (long c = 0; c < options.channels; ++c) {
        infos[c].isInput = ASIOFalse;
        infos[c].channelNum = options.first_output_channel + static_cast<long>(c);
        infos[c].buffers[0] = nullptr;
        infos[c].buffers[1] = nullptr;
    }
    static ASIOCallbacks cb = dsd_callbacks();
    const ASIOError cb_err = asio->createBuffers(infos, options.channels, bpref, &cb);
    if (cb_err != ASE_OK) { return fail_dsd("createBuffers 失败"); }
    guard.buffers = true;

    // 每通道一个字节环（时长 ring_ms）
    const std::size_t ring_bytes = static_cast<std::size_t>(
        options.rate * static_cast<double>(options.ring_ms) / 1000.0);
    std::array<std::unique_ptr<hrp::io::ByteRing>, kMaxCh> rings{};
    for (long c = 0; c < options.channels; ++c) {
        rings[static_cast<std::size_t>(c)] = std::make_unique<hrp::io::ByteRing>(ring_bytes);
    }

    DsdNativeState st;
    st.channels = static_cast<unsigned>(options.channels);
    st.buffer_bytes = buffer_bytes;
    st.infos = infos;
    for (long c = 0; c < options.channels; ++c) { st.ring[c] = rings[static_cast<std::size_t>(c)].get(); }
    g_dsd = &st;
    guard.st = &st;

    step("[DSD 6/6] start");
    if (asio->start() != ASE_OK) { st.running.store(false); g_dsd = nullptr; return fail_dsd("ASIO start 失败"); }
    guard.started = true;
    // ★ D-2 实测起点：驱动自己的样本时钟（stop 之后可能归零，所以现在取）★
    ASIOSamples sp0{};
    ASIOTimeStamp ts0{};
    const auto t_dsd_begin = std::chrono::steady_clock::now();
    if (asio->getSamplePosition(&sp0, &ts0) != ASE_OK) { sp0 = {}; }

    // ---- 生产者：主线程填环（可以 I/O）；满了就 yield，不 sleep（同 PCM 侧的教训）----
    const std::size_t chunk_cap = 65536;
    std::vector<std::uint8_t> chunk(static_cast<std::size_t>(options.channels) * chunk_cap, 0);
    std::vector<std::uint8_t*> dsts(static_cast<std::size_t>(options.channels), nullptr);
    std::uint64_t pulled_total = 0;
    auto last_progress = std::chrono::steady_clock::now();
    bool stalled = false;
    bool failed_type = false;   // 驱动类型不支持 ⇒ 明确失败（不是欠载、不是曲终）
    while (options.pull && (options.max_frames == 0 || pulled_total < options.max_frames)) {
        // ★ 中断（Ctrl+C）：**以前这里没有这一检查** ⇒ native 路径吞掉中断，只能等整首放完 ★
        if (options.should_stop && options.should_stop()) {
            r.interrupted = true;
            step("收到中断请求 —— 优雅收尾（排空设备缓冲后停止，仍会给出完整自报）");
            break;
        }
        // 能写多少：取所有环空间的较小者
        std::size_t space = chunk_cap;
        for (long c = 0; c < options.channels; ++c) {
            const std::size_t s = rings[static_cast<std::size_t>(c)]->space();
            if (s < space) { space = s; }
        }
        if (options.max_frames != 0) {
            const std::uint64_t left = options.max_frames - pulled_total;
            if (left < space) { space = static_cast<std::size_t>(left); }
        }
        if (space == 0) {
            // 看门狗：回调长时间不消费 ⇒ 退出（否则会无限 yield 挂死 ✗）
            if (std::chrono::steady_clock::now() - last_progress >
                std::chrono::milliseconds(options.timeout_ms)) {
                r.note = "★ 回调在 " + std::to_string(options.timeout_ms) +
                         " ms 内没有消费任何数据（start 后驱动未回调）⇒ 主动退出";
                // 把 asioMessage 统计一并说出来：0 次 = 驱动没进流式通路；
                // 有 7 却仍不回调 = 驱动/设备侧问题（预置判据，别靠猜）
                {
                    char msg_stat[160];
                    std::snprintf(msg_stat, sizeof(msg_stat),
                                  "；asioMessage 共 %ld 次（selector 1=%ld 2=%ld 7=%ld 8=%ld）",
                                  g_msg_total.load(), g_msg_sel[1].load(),
                                  g_msg_sel[2].load(), g_msg_sel[7].load(),
                                  g_msg_sel[8].load());
                    r.note += msg_stat;
                }
                stalled = true;
                break;
            }
            std::this_thread::yield();
            continue;
        }
        std::size_t want = space;
        for (long c = 0; c < options.channels; ++c) { dsts[static_cast<std::size_t>(c)] = chunk.data() + static_cast<std::size_t>(c) * chunk_cap; }
        const std::size_t got = options.pull(dsts.data(), want);
        if (got == 0) { break; }
        // ★ 位序在这里定，不在播放器里写死（2026-10-26 审核 C2）★
        //   pull 交来的是 **DSF 字节**（LSB-first）；驱动可能要 MSB-first（类型 33，逐字节反转）
        //   或 LSB-first（类型 32，原样）；类型 40 明确拒绝。
        //   以前两个播放器都在入口无条件反转 ⇒ 遇到类型 32 会**多反转一次**：
        //   驱动不报错、欠载为 0，听感却是噪声。
        if (!hrp::io::dsd_native_ready(r.sample_type, dsts.data(),
                                       static_cast<unsigned>(options.channels), got)) {
            r.note = std::string("驱动报告的采样类型不支持 native DSD：") + r.sample_type_name +
                     "（ASIOSampleType " + std::to_string(r.sample_type) +
                     "）⇒ 明确失败，不猜位序";
            failed_type = true;
            break;
        }
        for (long c = 0; c < options.channels; ++c) {
            (void)rings[static_cast<std::size_t>(c)]->write(dsts[static_cast<std::size_t>(c)], got);
        }
        pulled_total += got;
        last_progress = std::chrono::steady_clock::now();
        if (got < want) { break; }
    }
    // 等环排空（或超时）
    // ★ 期限按**环时长**算，不是 timeout_ms ★（2026-10-20：原来用 5000 ms ⇒ 中断后要干等 4 秒多，
    //   而环里最多只有 ring_ms 的音频要排空）
    const unsigned drain_ms = options.ring_ms + 500;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(drain_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        std::size_t avail = 0;
        for (long c = 0; c < options.channels; ++c) {
            avail += rings[static_cast<std::size_t>(c)]->available();
        }
        if (avail == 0) { break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    st.running.store(false);
    // ★ D-2 实测终点（必须在 stop 之前）★
    {
        ASIOSamples sp1{};
        ASIOTimeStamp ts1{};
        const auto t_end = std::chrono::steady_clock::now();
        if (asio->getSamplePosition(&sp1, &ts1) != ASE_OK) { sp1 = sp0; }
        const double wall = std::chrono::duration<double>(t_end - t_dsd_begin).count();
        const std::uint64_t n0 = asio_sample_count(sp0);
        const std::uint64_t n1 = asio_sample_count(sp1);
        const std::uint64_t delta = (n1 > n0) ? (n1 - n0) : 0;
        r.driver_samples = delta;
        if (wall > 0.0) { r.driver_rate = static_cast<double>(delta) / wall; }
        const std::uint64_t written = st.bytes.load();   // ★ 两通道**合计**字节 ★
        const std::uint64_t chans = (options.channels > 0) ? static_cast<std::uint64_t>(options.channels) : 1;
        const double our_bits = static_cast<double>(written / chans) * 8.0;   // 每通道字节 → 位
        if (wall > 0.0) { r.our_rate = our_bits / wall; }
        r.driver_vs_written = (our_bits != 0.0) ? (static_cast<double>(delta) / our_bits) : 0.0;
    }
    guard.finish();   // ★ 收尾：stop → disposeBuffers → 切回 PCM → 恢复采样率（并回读见证）★

    r.frames_written = st.bytes.load();
    r.callbacks = st.callbacks.load();
    // ★ 类型不支持也算失败（2026-10-26 审核 C2）★ 否则会显示"PASS"却一个正确字节都没送出去
    r.ok = !stalled && !failed_type;
    if ((stalled || failed_type) && r.error.empty()) { r.error = r.note; }
    return r;
}

}  // namespace hrp::io::asio
