#pragma once

// ============================================================================
// ASIO PCM 输出（M2）
// ============================================================================
// 只做 **PCM**：本项目明确不做 DSD/DoP（`README.md` §1），所以这里既不请求
// `ASIOSTInt32LSB` 之外的 DSD 载体格式，也不探测 `future(kAsioCanDoIoFormat)`。
//
// ## 数据流
// 源（主线程）→ **环形缓冲**（planar double）→ `bufferSwitch` 回调（**驱动线程**）→ 设备缓冲。
// 回调里**不分配、不打印、不阻塞**（音频线程纪律，M1-f 同样适用）；所有 I/O 与日志都在主线程。
//
// ## 为什么必须环形缓冲而不是"回调里读文件"
// ASIO 的 `bufferSwitch` 在驱动线程上按固定周期被调用（本机实测缓冲 256 帧 @44.1k = 172 次/秒），
// 在回调里读文件会让磁盘抖动直接变成欠载；而且回调里做任何阻塞都会拖垮驱动的时间线。
//
// ## 采样类型由驱动决定，我们只适配
// `getChannelInfo` 返回该通道的 `ASIOSampleType`（`ASIOSTInt32LSB` / `ASIOSTInt24LSB` / …），
// **不是**我们能选的。所以按类型分别打包：
//   · `ASIOSTInt16LSB` / `Int24LSB` / `Int32LSB` ⇒ 容器位深 16/24/32、有效位 = 容器
//   · `ASIOSTInt32LSB16/18/20/24` ⇒ 32 位容器 + 有效位左对齐（与 WASAPI 的 v24 同一套约定）
//   · `ASIOSTFloat32LSB` / `Float64LSB` ⇒ 浮点
// 其余类型明确拒绝（不静默按 32 位写 —— 那是"听感像失真但指标全绿"的经典来源）。
//
// ## 自报清单（M2 判据之一）
// 结果里必须同时给出：驱动名、**请求率**与**读回率**（`ASIOGetSampleRate`）、
// **采样类型**（`getChannelInfo`）、**缓冲长度**（`ASIOGetBufferSize`）、通道数、回调次数、
// 欠载次数，以及 `driver_vs_written`（用 `ASIOGetSamplePosition` 的驱动样本时钟
// 除以我们写入的帧数 —— ≈1.0 才说明"我们写的量"与"驱动消费的量"单位一致）。
//
// ## 转储
// 设 `SP_DUMP_PCM` 就把**交给驱动的字节**写下来（宽字符路径），并自报路径/字节数/失败原因。
// 转储在主线程进行（回调里不能做 I/O），因此它记录的是"写入环形的内容"。

#include <hrp/asio_info.hpp>

#include <cstddef>
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace hrp::io::asio {

// ★ 探测一个 ASIO 驱动支持哪些采样率（2026-10-21 加，给 `--src auto` 用）★
// 做什么：init 驱动 → 对候选率逐个 **setSampleRate 再 getSampleRate 读回** → 还原原率 → exit。
//   ★ 为什么不能只调 `canSampleRate`：实测 MUSILAND 驱动对它返回 ASE_OK，但真设 352800 后回读是
//   176400（PCM 上限 176.4k，352.8k 只给 DSD）⇒ 只信它会让 auto 选到跑不起来的档。
// 副作用：探测期间**确实会改设备采样率**，结束时还原；不建缓冲、不启动流。
//   因此只允许在**播放前的启动阶段**调用。
// 为什么需要它：ASIO 没有 WASAPI 那种能力枚举，`--src auto` 原先因此被明确拒绝（保留项）。
// 有了这条就能按 16×→2× 逐档问"驱动到底落不落得上"，把 auto 接起来。
[[nodiscard]] bool probe_driver_rates(const std::string& driver, std::vector<double>* rates,
                                      std::string* error);

// ---- 端口组（2026-10-29）----
// 把"驱动给的通道名"聚成组：多路设备在 ASIO 里是一台设备，在 WASAPI 里每对 IO 是一个端点，
// 用户要的就是"选哪一对"。分组按名字（驱动给的名字就是 WASAPI 端点名的来源），
// 不固定切 2 路 —— 单声道/非成对端口按 2 切会切错。
// **唯一一份实现**：sp-list 与 GUI 都调这里，避免两处各写一遍分组逻辑。
struct AsioPortGroup {
    std::string name;         // 驱动给的通道名（同组内相同）
    long first_channel = 0;   // **方向内** 0 基起始通道
    long channels = 0;        // 组内通道数
    long sample_type = 0;     // 组内一致时的采样类型；不一致取第一个
    bool type_uniform = true; // 组内各通道采样类型是否一致
    bool bank_disabled = false;  // 驱动报告该方向未启用（名字是 Bank Disabled）
};

[[nodiscard]] std::vector<AsioPortGroup> output_port_groups(const DriverReport& report);
[[nodiscard]] std::vector<AsioPortGroup> input_port_groups(const DriverReport& report);

struct PcmPlaybackOptions {
    std::string driver;  // 注册表键名或 CLSID 字符串；空 = 第一个可用驱动
    double rate = 0.0;   // 0 = 用驱动当前率
    long channels = 2;   // 要用的输出通道数
    // ★ 输出端口：从哪个硬件输出通道开始（2026-10-29 用户要求）★
    //   多路设备（MOTU 14 出）在 ASIO 里是**一台**设备，WASAPI 里每对 IO 一个端点。
    //   要在 ASIO 上指定"用哪一对"，就是给起始通道（0 / 2 / 4 …）。
    //   **0 = 原路线**（从通道 0 开始），所以不指定端口时行为与以前完全一致。
    long first_output_channel = 0;
    // ★ 是否把驱动**输入通道也注册**（2026-10-29 实测必要）★
    //   MOTU：同一份探针，注册 14 进 + 14 出 ⇒ 回调 85 次；`--out-only 2`（不注册输入）⇒ 回调 0 次。
    //   我们只写输出、从不读输入，注册它们纯粹是为了满足驱动的传输前提。
    //   `false` 只留给"纯输出驱动"与 A/B 排障。
    bool register_inputs = true;
    // ★ 切率后等待设备稳定（毫秒，2026-10-29）★ MOTU 实测切换后有约 3 秒锁定过渡；
    //   过渡期间流能跑、回调能来，但硬件不出声。0 = 不等（仅排障用）。
    // ★ 切率后等硬件锁时钟（2026-10-29 用户实测：约 3 秒）★
    //   现在这个等待放在**同一实例**的 setSampleRate 之后（不再是"预热实例等完就释放"）。
    //   0 = 不等（排障用）。
    unsigned settle_ms = 3000;
    // ★ 切率"滞后一次 init"的补偿（2026-10-29 宿主机实测）★
    //   需要改采样率时，先起一个只做 init + setSampleRate 的临时会话，让"滞后的一次"由它承担，
    //   真正的会话就是生效的那次。这是 MOTU 这类驱动的必需补偿；关掉只为 A/B。
    bool prewarm_on_rate_change = true;
    // ★ `IASIO::init(sysRef)` 的"系统引用"（Windows 上是宿主窗口句柄）★
    //   参考探针传的是 `GetConsoleWindow()`，我们原来一律传 nullptr。
    //   有些驱动用这个句柄建自己的隐藏窗口/挂消息泵，nullptr 会让它走不同分支；
    //   控制台宿主传 GetConsoleWindow()，GUI 传主窗口 HWND。nullptr 仍允许（兼容）。
    void* host_window = nullptr;
    // ★ 是否把**该设备全部输出通道**都注册（2026-10-29 排障用）★
    //   参考探针成功时注册的是 14 进 + **14 出**；我们平时只注册选中的那一对。
    //   打开后未选中的输出通道会写**静音**（0 字节对所有 PCM 类型都是静音）。
    //   有些驱动可能要"整条输出总线都交给它"才肯产生回调 —— 需要实测确认，默认关。
    bool register_all_outputs = false;
    // ★ 强制有效位（"16 in 32" / "24 in 32"，2026-10-29 用户要求）★
    //   ASIO 的容器由驱动决定（MOTU 恒为 ASIOSTInt32LSB），所以要表达"24 位有效"只能
    //   覆盖 `valid_bits`：量化仍按该有效位、结果左对齐到 32 位容器（低 8 位为 0）。
    //   0 = 不覆盖（按驱动报的类型）。仅当它 < 容器位宽时生效。
    unsigned valid_bits_override = 0;
    std::uint64_t max_frames = 0;  // 0 = 直到源结束
    unsigned ring_ms = 500;        // 环形缓冲时长（毫秒）
    unsigned timeout_ms = 5000;    // 启动/收尾的等待上限
    // ★ 2026-10-23 删除 `dsd_probe` 字段 ★ 它只被 CLI 设成真，而那条路径（.dsf + --asio 且不带 --dop）
    //   现在会在更早处走 play_dsd_native() 并 return ⇒ play_pcm 里那段"只探测不送流"的分支**永远走不到**。
    //   DSD 能力的探测能力仍在 play_dsd_native() 内部（它自己切 DSD、读采样类型、失败即明确报）。

    // ---- 可观察性（都是"看起来没生效"这类问题的解药）----
    // 分步自报：每到一个关键步骤调用一次（打开驱动 / 协商 / 建缓冲 / 启动 / 收尾）。
    // 有它才能在出问题时看出**死在哪一步**，而不是只有一行"=== 播放 ===" 之后什么都没有。
    std::function<void(const std::string&)> on_step;
    // ★ 打开阶段结束的里程碑（2026-10-23 加，见计划 §1.3 的 E 条）★
    //   在 `ASIOStart` 成功之后调用一次。调用方用它给"打开"设上限：
    //   ASIO 驱动是 COM 对象，init/建缓冲/启动必须在同一个线程，所以正确做法是
    //   **整段会话放在一个工作线程**，主线程只等这个回调（超时即判打开失败）。
    //   与 on_step 并存而不是替代它：文本步骤给人看，这个里程碑给程序判。
    std::function<void()> on_opened;
    // 播放进度（**接口**，不是输出）：回调频率由 progress_ms 节流。
    // ★ 命令行播放器**故意不打印进度**（2026-10-18 用户口径）：它订阅这个钩子只为将来
    //   做 GUI —— GUI 需要"播到哪了"来做进度条，而不需要往控制台刷百分比。
    //   所以这个钩子必须留着：删掉它，GUI 就得回去解析控制台文本。
    std::function<void(double seconds_played, unsigned long long callbacks,
                       unsigned long long underruns)>
        on_progress;
    unsigned progress_ms = 2000;  // 钩子的最小调用间隔（ms）；0 = 不调用
    // ★ 看门狗 ★：驱动连续多久没有回调就判定为"流没真正跑起来"。
    // 没有它，驱动不回调时生产循环会一直等下去（实测：表现是"卡住不动、也不报错"）。
    unsigned stall_ms = 5000;
    // 外部中断请求（例如用户按了 Ctrl+C）：返回 true 时**优雅收尾**并自报。
    std::function<bool()> should_stop;
    // ★ 暂停标志（2026-12-09）★ 非空且为真 ⇒ 主循环**不生产数据**、不累加 `from_source`。
    //   为什么必须由 play_pcm 自己知道：暂停若靠 fill 返回静音来实现，主循环会把这些静音
    //   当成"从源取到的帧数"，攒满 `max_frames` 就误判"播完"（用户实测：暂停超过剩余时长
    //   就自动跳下一曲，日志里出现 `ASIO 结束：OK`）。
    const std::atomic<bool>* pause = nullptr;
};

// ---- native DSD 播放（M4-U3）----
// 口径来自真机实测（计划 §8.7-⑤）：驱动在 DSD 模式下把流当作 **176,400 样本/秒、每样本 8 个 DSD 位**，
// 缓冲 32,768 样本/通道（= 185.7 ms）；`bufferInfos[i].buffers[idx]` 是**字节指针**，每回调拷 bufferSize 字节。
struct DsdNativeOptions {
    std::string driver;              // 注册表名或 CLSID；空 = 第一个
    // sysRef（同 PcmPlaybackOptions::host_window）：Windows 上是宿主窗口句柄
    void* host_window = nullptr;
    double rate = 176400.0;          // ★ 载体率（不是 DSD 率）★
    long channels = 2;
    // 输出端口（同 PcmPlaybackOptions::first_output_channel）：0 = 从通道 0 开始（原路线）
    long first_output_channel = 0;
    std::uint64_t max_frames = 0;    // 每通道的字节数上限；0 = 由 pull 决定
    unsigned timeout_ms = 5000;
    unsigned ring_ms = 500;          // 每通道字节环形缓冲的时长
    // ★ 收尾要把采样率恢复到哪（2026-10-20 补）★ 0 = 用"切换之前驱动报的值"。
    //   为什么要单独给：如果**上一次**会话把驱动留在 2.8244 MHz（旧版本不恢复），
    //   那么"切前的值"本身就是错的 ⇒ 必须由调用方给一个**实测过的**系统默认值（默认端点的混音率）。
    double restore_rate = 0.0;
    // 生产者（**在安全点/主线程调用**，可以做文件 I/O）：把至多 frames 字节/通道写进 dst[ch]
    std::function<std::size_t(std::uint8_t* const* dst, std::size_t frames)> pull;
    std::function<void(const std::string&)> on_step;
    // ★ 中断钩子（2026-10-20 补）★ native 路径原来**没有**它 ⇒ Ctrl+C 被吞掉，只能等整首放完。
    //   返回 true ⇒ 生产者优雅收尾（排空设备缓冲后停止），结果里 interrupted = true（用户中断不算失败）。
    std::function<bool()> should_stop;
    // ★ 暂停标志（2026-12-09）★ 非空且为真 ⇒ 主循环**不生产数据**、不累加 `from_source`。
    //   为什么必须由 play_pcm 自己知道：暂停若靠 fill 返回静音来实现，主循环会把这些静音
    //   当成"从源取到的帧数"，攒满 `max_frames` 就误判"播完"（用户实测：暂停超过剩余时长
    //   就自动跳下一曲，日志里出现 `ASIO 结束：OK`）。
    const std::atomic<bool>* pause = nullptr;
};
struct DsdNativeResult {
    bool ok = false;
    std::string error;
    std::string note;
    std::string driver_name;
    std::string registry_name;
    // 实际使用的输出端口（自报：不指定时是 0，指定了就说明用哪一对）
    long first_output_channel = 0;
    std::string output_port_name;   // 探测到的端口名（按通道名分组时填）
    double actual_rate = 0.0;
    long sample_type = 0;
    std::string sample_type_name;
    long buffer_frames = 0;          // 驱动给的 bufferSize（每通道字节数）
    std::uint64_t frames_written = 0;
    std::uint64_t callbacks = 0;
    std::uint64_t driver_samples = 0;
    double driver_vs_written = 0.0;  // ★ D-2：驱动样本 ÷ 每通道写入字节（≈1 = 一字节一样本）★
    std::string io_format_name;
    // ★ 收尾见证（2026-10-20 补）★ 原来收尾**从不切回 PCM**，也不恢复采样率
    //   ⇒ 驱动停在 DSD、系统回不到默认 PCM（用户实测：面板一直显示 2.824M DSD）。
    bool interrupted = false;        // 用户中断（Ctrl+C）—— 不算失败
    double rate_before = 0.0;        // 切 DSD 之前驱动报的采样率
    double restore_target = 0.0;     // 收尾实际恢复到的目标（options.restore_rate 或 rate_before）
    double rate_after = 0.0;         // 收尾回读的采样率（应 == restore_target）
    std::string io_format_name_after;  // 收尾回读的 IO 格式（应 == PCM）
    bool restored = false;           // 回读= PCM 且采样率已恢复
    // ★ D-2 实测（2026-10-21 补）★ 驱动自己的样本时钟 —— 唯一能回答"我们到底喂了几倍的量"的数：
    //   驱动样本率 × 8 位 = 实际码率。DSD64 应为 352,800 样本/秒（= 2.8224 Mbit/s）。
    double driver_rate = 0.0;        // 播放期间驱动样本/墙钟秒
    double our_rate = 0.0;           // 我们每秒送出的**位**数（每通道字节 × 8 / 墙钟）
};

struct PcmPlaybackResult {
    bool ok = false;
    std::string error;
    std::string note;  // 非致命说明（例如"驱动改了采样率"）

    // ---- 自报清单（判据要逐项检查）----
    std::string driver_name;
    std::string registry_name;
    // 实际使用的输出端口（自报：不指定时是 0，指定了就说明用哪一对）
    long first_output_channel = 0;
    long output_channels_used = 0;
    long input_channels_registered = 0;   // 实际注册了几个输入通道（自报）
    long output_channels_registered = 0;  // 实际注册了几个输出通道（all 模式 = 整条总线）
    long output_ready_ok = 0;             // outputReady() 成功次数（自报）
    long output_ready_err = 0;
    // asioMessage 各选择器的调用次数（自报）：0 = 驱动没进流式通路；
    // 有 7 却仍不回调 = 驱动/设备侧（不是我们答错了选择器）。
    long asio_message_total = 0;
    long asio_message_timeinfo = 0;   // selector 7
    long asio_message_timecode = 0;   // selector 8
    // 时钟源（自报）：有些驱动要宿主先查一次时钟源才进流式；我们只查不设
    long clock_sources = 0;
    long clock_query_result = 0;
    long sample_rate_retries = 0;  // setSampleRate 退避重试了几次（0 = 一次成功）
    long callback_drain_ms = 0;    // 收尾等"在途回调"归零花了多少毫秒
    long settle_ms_used = 0;   // 切率后实际等了多久（0 = 没切率/没等）
    double settle_rate = 0.0;  // 等待结束时回读的采样率
    bool prewarm_used = false; // 是否做了"预热会话"（切率滞后补偿）
    double prewarm_rate = 0.0; // 预热会话切到的采样率
    std::string output_port_name;   // 探测到的端口名（按通道名分组时填）
    double requested_rate = 0.0;
    double actual_rate = 0.0;  // setSampleRate 之后立刻 ASIOGetSampleRate 读回
    // ★ 流真正跑起来之后再回读一次 ★
    // 为什么需要：实测（2026-10-18）请求 44100 Hz 时，setSampleRate 之后立刻读回是 **96000 Hz**
    // （驱动可能把换率推迟到 createBuffers/start 才生效，也可能拒绝了但没报错）。
    // 只信"设置后立刻读回"会让 44.1k 的样值被塞进 96k 的流里 —— 那是**静默的格式变化**
    // （不变量 2 禁止），听感上是变调。所以这里在 start 之后再读一次，并以它为准。
    double actual_rate_streaming = 0.0;
    long can_sample_rate_result = 0;  // ASIOError
    long set_sample_rate_result = 0;  // ASIOError
    bool set_sample_rate_called = false;
    long sample_type = 0;      // getChannelInfo 读回
    std::string sample_type_name;
    long buffer_frames = 0;  // ASIOGetBufferSize 读回
    long channels = 0;
    long min_buffer = 0;
    long max_buffer = 0;
    long preferred_buffer = 0;

    // ---- 计数 ----
    std::uint64_t callbacks = 0;
    std::uint64_t frames_written = 0;      // 回调真正写进设备缓冲的帧数
    std::uint64_t frames_from_source = 0;  // 源交给我们的帧数
    std::uint64_t underruns = 0;           // 环形供不上而补静音的次数（应为 0）
    double seconds = 0.0;                  // 墙钟耗时

    // ---- 驱动当前的 IO / 总线格式（**只回读，不设置**）----
    // 为什么要有它：声卡面板的"总线状态"显示 PCM 还是 DSD，取决于**驱动被请求的 IO 格式**。
    // 老方案的 ASIO 路径是 DSD 专用的：它在 createBuffers **之前**调用
    //   ASIOFuture(kAsioSetIoFormat, {kASIODSDFormat})
    // 把总线切到 DSD，面板因此显示 DSD（PCM 素材也会先被重新调制成 DSD）。
    // 本项目只发 PCM（明确不做 DSD/DoP/SDM），所以我们**只回读**当前格式并自报 ——
    // 这类"面板上看到什么"的问题应该由我们自己的输出回答，而不是让人去猜。
    long io_format_type = 0;    // kASIOPCMFormat=0 / kASIODSDFormat=1 / kASIOFormatInvalid=-1
    std::string io_format_name; // "PCM" / "DSD" / "invalid/unspecified"
    bool io_format_query_ok = false;
    std::string io_format_error;  // 查询不被支持时的说明（不是失败）

    // ---- 状态标志 ----
    bool interrupted = false;  // 被外部请求中止（Ctrl+C）——此时 ok 仍可为 true（数据完整）
    bool stalled = false;      // 看门狗判定"驱动没有回调"⇒ 流没真正跑起来

    // 自证：驱动样本时钟 / 写入帧数。0 = 没取到；1.0 = 一致；8.0 = 少写 8 倍（单位错）
    double driver_vs_written = 0.0;

    // ---- 转储 ----
    std::string dump_path;
    std::uint64_t dump_bytes = 0;
    std::string dump_error;
};

// 源回调：主线程调用，写入 frames 帧**交错** double [-1,1)；返回实际产出帧数（0 = 结束）。
using PcmFillFn = std::function<std::size_t(double* interleaved, std::size_t frames)>;

// 播放直到源返回 0、达到 max_frames 或出错。阻塞调用（内部做主线程生产 + 等待）。
[[nodiscard]] PcmPlaybackResult play_pcm(const PcmFillFn& fill, long source_channels,
                                         const PcmPlaybackOptions& options);

[[nodiscard]] DsdNativeResult play_dsd_native(const DsdNativeOptions& options);

// 采样类型 -> 名字与位深/有效位（判据与自报共用同一份映射）
struct SampleTypeInfo {
    const char* name = "unknown";
    unsigned container_bits = 0;  // 0 = 不支持
    unsigned valid_bits = 0;      // 0 = 与容器相同
    bool is_float = false;
    // ★ DSD 载体（计划 §8.3 D-1）★
    bool is_dsd = false;          // 32/33 = 1 位 DSD；40 = 8 位 DSD
    int bit_order = 0;            // +1 = MSB first；-1 = LSB first；0 = 不适用
    // DSD 的"每字节几个 1 位样本"：32/33 是 1，40 是 8
    [[nodiscard]] unsigned dsd_bits_per_byte() const noexcept {
        return (container_bits == 8) ? 8u : 1u;
    }
    // 是否"纯 1 位流"（每字节 1 个样本）—— DoP/原生都按字节搬运，这个值决定打包方式
    [[nodiscard]] bool dsd_is_1bit_per_byte() const noexcept { return is_dsd && container_bits == 1; }
};
[[nodiscard]] SampleTypeInfo describe_sample_type(long asio_sample_type);

// 驱动 IO / 总线格式的只读名字映射（kASIOPCMFormat / kASIODSDFormat）
[[nodiscard]] const char* describe_io_format(long asio_io_format_type);

}  // namespace hrp::io::asio
