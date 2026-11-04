#pragma once

// ============================================================================
// WASAPI 独占输出（M1）
// ============================================================================
// 分两层（渲染循环 CLI 与以后的 GUI 都要用）：
//   · `WasapiOutput` —— 设备抽象：打开 / 协商格式 / 等空间 / 提交，只做"把帧送到设备"；
//   · `AudioRenderer` —— 事件驱动循环：等设备要数据 → 调回调取帧 → 提交。
//
// ## 只做独占（与旧仓库的**有意差异**）
// 本播放器的不变量 2 是"要么等于源格式，要么明确失败"。共享模式下格式由**系统混音器**决定，
// 而且 WASAPI 在共享模式下**不做采样率转换**（必须由我们重采样到混音率）—— 那等于替用户改了信号。
// 所以这里不提供共享模式：独占失败就**明确失败并说清原因**（旧仓库是退回共享）。
//
// ## 为什么事件驱动
// 轮询要么睡过头（欠载）要么空转烧 CPU。AUDCLNT_STREAMFLAGS_EVENTCALLBACK +
// WaitForSingleObject 让设备在需要数据时唤醒我们。
//
// ## 位深转换在 write_interleaved 里完成
// 设备缓冲是交错整数，内部是**平面 double**。缩放沿用可逆约定（round(x·2^(n-1)) + 钳位），
// 并遵守"**有效位左对齐、低 8 位为 0**"（24 位有效装在 32 位容器里时）。
//
// ## 内容转储 `SP_DUMP_PCM`（排障设施，M1-h）
// 设了它就把**真正送给设备的字节**写下来（配合 `sp-null` 可逐字节对照）。
// ★ 与旧仓库的两处不同 ★：① 名字是 `SP_DUMP_PCM`（旧的是 HRP_ 前缀）；
// ② 路径走**宽字符**（旧代码用 `GetEnvironmentVariableA` / `CreateFileA`，非 ASCII 路径会失败）。
// 而且它**必须自报**（写在哪、多少字节、失败原因）—— 静默的转储等于没有转储。

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <hrp/channel_buffer.hpp>

namespace hrp::io {

struct AudioEndpointInfo {
    std::string id;
    std::string friendly_name;
    unsigned mix_channels = 0;
    unsigned mix_rate = 0;
    unsigned mix_bits = 0;
    bool mix_is_float = false;
    bool is_default = false;
};

struct ExclusiveFormat {
    unsigned rate = 0;
    unsigned channels = 2;
    // **容器**位宽（决定每样本几个字节、字节怎么排）
    unsigned bits = 24;
    bool is_float = false;
    // **有效位宽**（0 = 与容器位宽相同）。独立属性，不要与容器位宽混为一谈：
    // "32 位容器 + 24 位有效"仍要按 4 字节/样本写，只是低 8 位必须为 0。
    unsigned valid_bits = 0;
};

// 枚举渲染端点（活动）。**没有端点时返回空表而不是报错**（开发机/虚拟机就是这种情况）。
[[nodiscard]] std::vector<AudioEndpointInfo> enumerate_endpoints(std::string* error = nullptr);

// ---- 采集（输入）端点（2026-10-27 新增，给 sp-list 用）----
//   与渲染端点同构：只做**只读**枚举与能力探测，不打开流、不改设备状态。
//   `mix_*` 是共享模式的混音格式（仅供参考）；独占能力由 probe_input_capabilities() 给。
struct AudioInputEndpointInfo {
    std::string id;
    std::string friendly_name;
    unsigned mix_channels = 0;
    unsigned mix_rate = 0;
    unsigned mix_bits = 0;
    bool mix_is_float = false;
    bool is_default = false;
};

[[nodiscard]] std::vector<AudioInputEndpointInfo> enumerate_input_endpoints(std::string* error = nullptr);


// 查询某端点在独占模式下是否接受该格式（valid_bits = 0 表示与容器位宽相同）。
[[nodiscard]] bool exclusive_format_supported(const std::string& device_id, unsigned rate,
                                              unsigned channels, unsigned bits, bool is_float,
                                              unsigned valid_bits = 0);

// ---- 端点能力探测（**唯一一份**：--list 与将来的 GUI 都从这里取）----

struct EndpointCapabilities {
    std::string device_id;
    bool probed = false;  // false = 探测失败，原因在 error
    std::string error;
    std::vector<ExclusiveFormat> exclusive_supported;  // 设备在独占模式下接受的候选格式
};

// 探测一个端点在**独占**模式下接受哪些候选格式。
//
// 实现要点（实测 + 旧仓库教训）：
//   · **一次 COM 会话 + 一个 IAudioClient** 把所有候选问一遍 —— 每个格式各自
//     `CoCreateInstance` + `Activate` 会慢一个数量级；
//   · 清单（`candidate_pcm_formats`）、探测（本函数）、文本化（`format_exclusive_caps`）
//     **只有这一份实现**：旧仓库曾让两个工具各自维护一张表，结果同一端点一个报 4 项、
//     另一个报 16 项，用户看到的就是"两个程序说法不同"。
[[nodiscard]] EndpointCapabilities probe_endpoint_capabilities(const std::string& device_id);

// 采集端点在**独占**模式下接受哪些候选格式（结构复用渲染侧的 EndpointCapabilities）。
[[nodiscard]] EndpointCapabilities probe_input_capabilities(const std::string& device_id);

// ---- 端点音量（**只读**，诊断用；2026-10-25 用户实测 Topping + DSD 无声后加）----
//
// 为什么需要它：**我们从不设置音量**，但端点的"硬件音量"仍可能作用于流 ——
// 实测现象（Topping，WASAPI 独占 + DoP）：系统音量 <100% 时开始播放**没有声音**；
// 拉到 100% 立刻有声（且是最大声），再拉小也不影响；下一曲又回到没声音。ASIO 正常。
// 这看起来是**驱动在 DSD/DoP 下对端点音量的处理不同**，但至少要能**量出来**：
// 报告里写明"端点音量 62.3%（未静音）"，就不用靠猜。
// ★ 只读：不设置、不修改任何状态 ★
struct EndpointVolumeInfo {
    bool ok = false;
    double scalar = 0.0;   // 0..1（1.0 = 100%）
    bool muted = false;
    std::string error;     // ok=false 时的原因
};

[[nodiscard]] EndpointVolumeInfo query_endpoint_volume(const std::string& device_id);

// ---- DSD 载体可用性（Q-1 的一部分：把"能不能放 DSD"变成可判据的事实）----
//
// 判据口径（2026-10-20，写死在这里，避免每个调用方各写一套）：
//   · **DoP** 走现有 PCM 通路（计划 §8.3 D-4②）⇒ DoP64 可用 ⇔ 端点接受 **176.4k、≥24 有效位、≥2 声道**；
//     DoP128 同理 ⇔ 352.8k。**与位宽容器无关**（24 位容器或 32 容器/24 有效都算 ✓）。
//   · **native DSD** 在 WASAPI 上没有标准容器（D-4①，从未实测）⇒ 这里**恒为 false**，
//     并在 note 里说明"只能走 ASIO"。—— 这是**声明"不知道/不支持"**，不是猜。
struct DsdCarrierSupport {
    bool dop64 = false;
    bool dop128 = false;
    bool native = false;      // WASAPI：恒 false（ASIO 侧另行探测）
    std::string note;          // 一句话说明（给 --list 与报告用）
};
[[nodiscard]] DsdCarrierSupport evaluate_dsd_carriers(const EndpointCapabilities& caps);

// 候选 PCM 格式清单（唯一一份，供 --list 与协商共用）
[[nodiscard]] std::vector<ExclusiveFormat> candidate_pcm_formats();
// 文本化（唯一一份 ⇒ 同一端点两次调用输出逐字节相同）
[[nodiscard]] std::string format_exclusive_caps(const std::vector<ExclusiveFormat>& v);

// ★ 位深档位 → (容器, 有效位)（2026-10-29）★
//   显式档三枚：16 / 24 / 32（容器 = 有效 = 该值）；
//   另有 "16 in 32" / "24 in 32" 两档：**容器固定 32、有效位 16/24**。
//   为什么必须要这两档：MOTU 那类驱动只收 DWORD 对齐的容器 —— 24 位容器（nBlockAlign=6）
//   被驱动以 STATUS_INVALID_PARAMETER 拒绝，而 24-in-32 在 KS 层是**接受**的
//   （见 docs/宿主机实测-2026-10-29.md §5.2）。
//   返回 false = 该档不是显式档（旁通 0 / auto 1 由调用方另行处理）。
// 用户口径（2026-11-04）：**只保留 "24 in 32"**，取消 "16 in 32"
//   —— 16 位本来就有独立的 16 档，in-32 那档没有额外价值，反而多一个要解释的选项。
inline constexpr unsigned kBitsMode24In32 = 10024;

[[nodiscard]] bool bits_mode_to_format(unsigned bits_mode, unsigned& container_bits,
                                       unsigned& valid_bits);

struct OutputConfig {
    std::string device_id;  // 空 = 默认渲染端点
    unsigned sample_rate = 48000;
    unsigned channels = 2;
    unsigned bits = 24;
    unsigned valid_bits = 0;  // 0 = 与 bits 相同
    // ★ 跳过 IsFormatSupported，直接 Initialize（2026-11-04）★
    //   依据 docs/方案-WASAPI独占24in32.md §1：`IsFormatSupported(独占, 24-in-32)` 返回
    //   0x88890008（说不支持），但 `Initialize` 实际**能成功**（18 组矩阵全过）。
    //   ⇒ 这类格式"别问能力、直接开"，开不成功再退。
    //   ★ 红线：绝不能靠 Initialize 去改速率（那是蓝屏路径），速率必须事先已是目标值。
    //   放在结构体**最后**：既有 `ExclusiveFormat{r, 2, b, false, 0}` 这类聚合初始化不受影响。
    bool skip_probe = false;
    bool is_float = false;
    // 独占缓冲时长（ms）。0 = 用默认（40 ms）。
    // 为什么可调：M1-b 要**实测**缓冲时长与欠载的关系，取稳定点。
    unsigned buffer_ms = 0;
};

// 协商结果：设备**真正接受**的格式，以及为什么改了
struct ChosenOutput {
    bool ok = true;      // false = 该端点在独占模式下不接受任何候选格式
    OutputConfig config; // ok=false 时无意义
    std::string note;    // 空 = 与请求一致；否则说明退让了什么
    std::string error;   // ok=false 时说明原因（含枚举失败的原因）
};

// 在**独占**候选阶梯里挑一个设备真正接受的：请求 → 32/24有效 → 24 → 16 → 32 → 常见率。
// 全都不行 ⇒ ok=false（**不退回共享模式**：那会让系统混音器改我们的信号）。
[[nodiscard]] ChosenOutput choose_output_format(const OutputConfig& preferred);

class WasapiOutput {
public:
    WasapiOutput();
    ~WasapiOutput();
    WasapiOutput(const WasapiOutput&) = delete;
    WasapiOutput& operator=(const WasapiOutput&) = delete;

    [[nodiscard]] bool open(const OutputConfig& config, std::string* error = nullptr);
    void close();
    [[nodiscard]] bool is_open() const noexcept;

    // ★ 当前阶段（诊断用；2026-10-26 查"切曲卡死"）★
    //   worker 卡在某个 Win32 调用里时，光看 written/pos 冻结是分不出是哪一个的。
    //   这里把"正在做什么 + 什么时候进去的"记下来，界面/看门狗一采就知道卡在哪一步。
    [[nodiscard]] const char* stage_name() const noexcept;   // "idle" / "wait" / "getbuffer" / "release" / "submit"
    [[nodiscard]] unsigned long long stage_ms() const noexcept;   // 进入该阶段的 GetTickCount64（0 = 空闲）

    // open() 之后：**实际**协商到的格式
    [[nodiscard]] const OutputConfig& negotiated() const noexcept { return negotiated_; }
    [[nodiscard]] std::size_t buffer_frames() const noexcept { return buffer_frames_; }
    [[nodiscard]] double buffer_ms() const noexcept;
    [[nodiscard]] double device_period_ms() const noexcept { return device_period_ms_; }

    // 启动前先填一段静音，避免首帧事件迟到导致起播欠载
    [[nodiscard]] bool prefill(std::string* error = nullptr);
    // ★ 空闲帧生成器（2026-10-21 加）★ 预填与收尾排空都用它。
    //   **不设 = 写裸 0**（PCM 的正确静音，行为与以前完全一致）。
    //   设了 = 由调用方生成"合法的空闲帧"：DoP **必须**设 —— 裸 0 里没有 0x05/0xFA 标记，
    //   DAC 会掉出 DoP 锁、退回 PCM 解 ⇒ 听感是"混着调制噪声的白噪声"（旧仓库 §4.2 同一个坑）。
    using IdleFn = std::function<std::size_t(hrp::dsp::ChannelBuffer& out, std::size_t frames)>;
    void set_idle(IdleFn fn);
    // 返回 false 表示 Start 失败（此时设备永远不会消费缓冲，必须报出来）
    [[nodiscard]] bool start();
    void stop();

    // 等待设备腾出空间；返回可写帧数（0 = 超时或失败）
    std::size_t wait_for_space(unsigned timeout_ms);

    // ★ 可取消的等待（2026-10-22）★
    // 为什么需要它：独占模式下 `GetBuffer` 会**无限阻塞**，而 `IAudioClient::Stop()` **不能**解除
    // 已阻塞的调用 ⇒ 播放线程 join 不回来，界面卡在"播放中"（实测）。
    // 这里把"等设备事件"拆成**短等 + 检查取消标志**：取消一置位，几十毫秒内返回 0。
    // 返回 0 有两种含义：超时 / 被取消 —— 用 `cancel_requested()` 区分。
    std::size_t wait_for_space_or_cancel(unsigned timeout_ms, const std::atomic<bool>* cancel);
    // 当前真正可写的帧数（不阻塞）
    [[nodiscard]] std::size_t writable_frames();

    // 提交 frames 帧（平面 double [-1,1]）。会按协商到的位深/有效位打包。
    // 返回 false = `GetBuffer` 失败：数据**没有**送出去，调用方**不能**把它算作已提交。
    [[nodiscard]] bool submit(const hrp::dsp::ChannelBuffer& buf, std::size_t frames);
    // 提交 frames 帧静音（收尾排空用；PCM 的空闲就是裸 0）
    [[nodiscard]] bool submit_silence(std::size_t frames);

    struct Stats {
        std::uint64_t buffers = 0;         // 提交次数（音频 + 静音排空）
        std::uint64_t frames = 0;          // 提交帧数（音频 + 静音排空）
        // 分开计数：判据要能区分"音频真的送完了"与"被静音排空占了位置"
        std::uint64_t audio_submits = 0;
        std::uint64_t silence_submits = 0;
        std::uint64_t timeouts = 0;        // 等待超时次数（欠载的直接证据）
        std::uint64_t wakes = 0;           // 被设备唤醒次数
        std::uint64_t no_space = 0;        // 唤醒后仍无空间（设备不消费的典型征兆）
        // ★ 预填自报（2026-10-26 审核 C10）★ 独占模式下 GetCurrentPadding 的语义存疑：
        //   若它真的返回"整个缓冲"，prefill() 算出的可用空间就是 0，循环立刻 break ⇒
        //   "起播前填静音"变成空操作，而文档却把它当防欠载措施。这两个数字能一次定性。
        std::uint64_t prefill_frames = 0;   // prefill 实际写进去的帧数（0 = 什么都没写）
        unsigned prefill_padding = 0;       // prefill 之前读到的 padding
        unsigned long prefill_hr = 0;       // prefill 里 GetBuffer 的 HRESULT（0 = 没失败）
        bool prefill_called = false;        // 区分"没调用"与"调用了但写了 0 帧"
    std::uint64_t cancelled = 0;       // 等待被取消次数（停止时应有）
        std::uint64_t discontinuities = 0; // 共享模式的欠载计数（本仓库只做独占，保留字段供将来）
        // ★ 提交失败必须被看见 ★：`GetBuffer` 失败时数据**没有**送出去。
        // 以前它是静默 `return`（不记任何东西），于是"送到设备的字节"会悄悄少一截 ——
        // 实测症状：转储比源少 3528 帧、且在块边界处内容错位（一次 508 帧的部分提交整块丢失）。
        std::uint64_t submit_failures = 0;
        // ★ 失败原因（人可读）★ 2026-10-26 审核 C3：量化白名单拒绝时，光有计数看不出为什么
        std::string submit_error;
        unsigned long last_submit_hr = 0;  // 最近一次失败的错误码（HRESULT）
        double render_seconds = 0.0;       // 渲染循环的墙钟耗时（不含收尾排空与 Stop）
        // ★ 内容转储的自报 ★（SP_DUMP_PCM）
        std::string dump_path;             // 空 = 没要求转储
        std::uint64_t dump_bytes = 0;      // 实际写入字节数
        std::string dump_error;            // 非空 = 要求了但没写成（写清原因）
    };
    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
    void set_render_seconds(double s) noexcept { stats_.render_seconds = s; }
    [[nodiscard]] const std::string& diagnostics() const noexcept { return diagnostics_; }
    // 最近一次 WaitForSingleObject 的返回码（WAIT_TIMEOUT = 0x102）
    [[nodiscard]] unsigned last_wait_result() const noexcept { return last_wait_result_; }
    // 上一次 wait_for_space_or_cancel 是否**因为取消**而返回（false = 超时）
    [[nodiscard]] bool cancel_requested() const noexcept { return cancel_requested_; }

private:
    // 把"空闲帧"写进设备字节缓冲（预填与收尾排空共用）。返回实际写入帧数。
    std::size_t fill_idle_bytes(std::uint8_t* data, std::size_t frames);
    struct Impl;
    Impl* impl_ = nullptr;
    // ★ 诊断阶段（2026-10-26 查"切曲卡死"）★ 0=idle 1=wait 2=getbuffer 3=release
    //   worker 卡在某个 Win32 调用里时，只看到 written/pos 冻结是分不出哪一个的；
    //   记下"正在做什么 + 什么时候进去的"，看门狗一采就知道。
    std::atomic<int> stage_{0};
    std::atomic<unsigned long long> stage_ms_{0};
    void set_stage(int s) noexcept {
        // 用 steady_clock（头文件不依赖 windows.h）：只用来算"卡了多久"
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
        stage_ms_.store(static_cast<unsigned long long>(ms), std::memory_order_relaxed);
        stage_.store(s, std::memory_order_relaxed);
    }
    void clear_stage() noexcept {
        stage_.store(0, std::memory_order_relaxed);
        stage_ms_.store(0, std::memory_order_relaxed);
    }
    OutputConfig negotiated_{};
    std::size_t buffer_frames_ = 0;
    double device_period_ms_ = 0.0;
    Stats stats_{};
    unsigned last_wait_result_ = 0;
    bool cancel_requested_ = false;
    std::string diagnostics_;
    IdleFn idle_{};   // 设了就代替"裸 0"来生成预填/排空帧
};

// 事件驱动渲染循环。回调返回实际填充的帧数：> 0 继续；0 表示源结束（正常收尾）。
class AudioRenderer {
public:
    using FillFn = std::function<std::size_t(hrp::dsp::ChannelBuffer& out, std::size_t frames)>;
    // 每次**成功提交之后**调用（此时数据已交给设备）。
    // 为什么不让调用方在 FillFn 里打印：那会在数据还压在自己手里时做 I/O，
    // 而设备正在消耗缓冲 —— 足以造成欠载。
    using TickFn = std::function<void()>;

    // 阻塞渲染直到回调返回 0、连续失败次数过多、出错，或 should_stop() 返回 true。
    // max_frames > 0 时提交到该帧数即停（便于自动化测试）。
    //
    // should_stop：每个循环开头询问一次。给的是"用户按了 Ctrl+C"这类外部请求 ——
    //   有它才能优雅收尾（把设备缓冲排空 + 打印自报），而不是让进程被硬杀、
    //   连"播到哪了"都不知道（实测踩过：管道下 stdout 是块缓冲，硬杀会丢光输出）。
    // stalled：★ 看门狗 ★ 在**没有任何进展**（提交帧数与成功唤醒次数都不涨）超过
    //   `stall_ms` 时置为 true，并在 error 里说明。没有它，驱动不回事件时循环会
    //   一直等下去（表现为"卡住不动、也不报错"）。
    [[nodiscard]] bool run(WasapiOutput& out, const FillFn& fill, std::size_t max_frames,
                           unsigned timeout_ms, std::string* error, const TickFn& tick = {},
                           const std::function<bool()>& should_stop = {},
                           unsigned stall_ms = 5000, bool* stalled = nullptr);
};

}  // namespace hrp::io
