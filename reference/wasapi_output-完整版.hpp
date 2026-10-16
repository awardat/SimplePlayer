#pragma once

// ============================================================================
// WASAPI 输出（Phase 3：让前面的 DSP 真的能出声）
// ============================================================================
// 分成两层，因为**渲染循环是 GUI 和 CLI 都要用的**，不该塞在命令行工具里：
//   · `WasapiOutput` —— 设备抽象：打开/协商格式/等空间/提交，只做"把帧送到设备"；
//   · `AudioRenderer` —— 事件驱动循环：等设备要数据 -> 调回调取帧 -> 提交。
//
// ## 独占 vs 共享（一个容易误解的点）
// **共享模式下 WASAPI 不做采样率转换**：客户端必须按混音格式（采样率+位深）喂数据。
//   所以"共享模式"不是"随便给什么都能播"，而是"我们必须自己重采样到混音率"。
//   两种模式都需要我们这边把格式弄对，区别只在于：
//     · 独占：格式由 **我们** 指定（音质/位完美可控，但设备可能拒绝）；
//     · 共享：格式由 **系统混音器** 指定（一定成功，但要跟它对齐）。
//
// ## 为什么用事件驱动而不是轮询
// 轮询会引入不确定的唤醒抖动（要么睡过头导致欠载，要么空转烧 CPU）。
// AUDCLNT_STREAMFLAGS_EVENTCALLBACK + WaitForSingleObject 让设备在需要数据时唤醒我们，
// 这是低延迟播放的标准做法。
//
// ## 位深转换是我们自己的责任
// 设备缓冲是交错整数/浮点，内部是**平面 double**（§13 决定 1）。转换在此完成，
// 缩放沿用解码端的可逆约定：`round(x * 2^(n-1))` 并在溢出时钳位。

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <hrp/channel_buffer.hpp>

namespace hrp::io {

enum class ShareMode { Exclusive, Shared };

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
    unsigned bits = 24;
    bool is_float = false;
};

struct OutputConfig {
    std::string device_id;                 // 空 = 默认渲染端点
    ShareMode mode = ShareMode::Exclusive;
    // 独占模式下由我们指定；共享模式下被忽略（改用混音格式）
    unsigned sample_rate = 48000;
    unsigned channels = 2;
    unsigned bits = 24;
    // **有效位宽**（0 = 与 bits 相同）。它是独立于容器位宽的格式属性：
    //   容器 32 位 + 有效 24 位  =>  wBitsPerSample=32, wValidBitsPerSample=24
    // 为什么需要：DoP 的参照实现（foo_input_sacd 的 dop_converter）用的是 **24 位**样本，
    // 在只支持 16/32 的设备上对应的正是"32 位容器 + 24 位有效"。
    // 我们过去**永远**把有效位宽设成等于容器位宽 -> 这个格式从未被请求过。
    // 数据侧无需改动：DoP 字放高 24 位、低 8 位补 0，恰好就是该格式里"无效位"的位置。
    unsigned valid_bits = 0;
    // 输出增益（dB）。0 = 不衰减。独占模式**绕过 Windows 音量**，
    // 因此本播放器是满幅直出；需要与共享模式播放器对齐听感或避免下游过载时用它。
    double gain_db = 0.0;
    bool is_float = false;
    // 0 = 用设备默认周期
    unsigned period_ms = 0;
    // 传 0/0 给 Initialize，让驱动自己决定缓冲与周期（很多播放器这么做）
    bool zero_period = false;
};

// 枚举渲染端点（活动）。**没有端点时返回空表而不是报错** ——
// 开发用的虚拟机就属于这种情况，应当优雅处理。
[[nodiscard]] std::vector<AudioEndpointInfo> enumerate_endpoints(std::string* error);
// 查询某个端点在独占模式下是否接受该格式。
// valid_bits = 0 表示与容器位宽相同；传 24 即查询"32 位容器 + 24 位有效"这一格式。
[[nodiscard]] bool exclusive_format_supported(const std::string& device_id, unsigned rate,
                                              unsigned channels, unsigned bits, bool is_float,
                                              unsigned valid_bits = 0);

// ============================================================================
// 端点能力探测（**唯一一份**：hrp-audioinfo 与 hrp-play --list 共用）
// ============================================================================
// 为什么必须有这一处：两个工具原先各自维护了一份候选格式表，实测就**分叉**了 ——
// 同一台机器上同一个端点，`hrp-audioinfo` 报 4 项、`hrp-play --list` 报 16 项，
// 用户看到的是"两个程序说法不同"。现在清单、探测、文本化都只有一份。
//
// 关于 DSD：**WASAPI 没有标准的 native DSD 格式**（那是 ASIO 的领域，见 hrp-asioinfo），
// 所以"WASAPI 上的 DSD 能力"就等于"**DoP 载体率**能不能独占输出"：
//   载体率 = DSD 率 / 16  ⇒  DSD64→176400、DSD128→352800、DSD256→705600。
// 载体容器需要 ≥24 位（我们按"32 位容器 + 24 位有效"请求），所以这里对每位宽都试。

struct DopCapability {
    unsigned dsd_rate = 0;       // 2822400 / 5644800 / 11289600
    std::string name;            // "DSD64" / "DSD128" / "DSD256"
    unsigned carrier_rate = 0;   // 176400 / 352800 / 705600
    unsigned carrier_bits = 0;   // 实际可用的容器位宽（32 或 24；0 = 两种都不行）
};

struct EndpointCapabilities {
    std::string device_id;
    bool probed = false;         // false = COM/激活失败（error 说明原因）
    std::string error;
    std::vector<ExclusiveFormat> exclusive_supported;
    std::vector<DopCapability> dop;
};

// 候选 PCM 格式清单（唯一一份）：常见采样率 × {16, 24, 32 位整数}
[[nodiscard]] std::vector<ExclusiveFormat> candidate_pcm_formats();
// 探测一个端点：一次 COM 会话内把候选格式与 DoP 载体都问一遍
[[nodiscard]] EndpointCapabilities probe_endpoint_capabilities(const std::string& device_id);
// 文本化（唯一一份 ⇒ 两个工具对同一端点会输出**逐字节相同**的行，ctest 可以直接比）
[[nodiscard]] std::string format_pcm_caps(const std::vector<ExclusiveFormat>& v);
[[nodiscard]] std::string format_dop_caps(const std::vector<DopCapability>& v);

// 协商结果：设备**真正接受**的格式，以及为什么改了
struct ChosenOutput {
    OutputConfig config;
    std::string note;   // 空 = 与请求一致
};

// 在候选格式里挑一个设备真正接受的（独占优先，最后退回共享模式）。
// 理由：把"请求 24 位被拒"变成自动降级 + 明确说明，而不是让调用方自己去试。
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

    // open() 之后：**实际**协商到的格式（独占时可能与请求不同 -> 视为失败；
    // 共享时就是混音格式，调用方需要据此重采样）
    [[nodiscard]] const OutputConfig& negotiated() const noexcept { return negotiated_; }
    [[nodiscard]] std::size_t buffer_frames() const noexcept { return buffer_frames_; }
    [[nodiscard]] double buffer_ms() const noexcept;
    [[nodiscard]] double device_period_ms() const noexcept { return device_period_ms_; }

    // 启动前先填一段静音，避免首帧事件迟到导致起播欠载
    [[nodiscard]] bool prefill(std::string* error = nullptr);
    // 返回 false 表示 Start 失败（此时设备永远不会消费缓冲，必须报出来）
    [[nodiscard]] bool start();
    void stop();

    // 等待设备腾出空间；返回可写帧数（0 = 超时）
    std::size_t wait_for_space(unsigned timeout_ms);
    // 当前真正可写的帧数（不阻塞）
    [[nodiscard]] std::size_t writable_frames();

    // 提交 frames 帧（平面 double [-1,1]）。channels 必须等于协商到的通道数。
    void submit(const hrp::dsp::ChannelBuffer& buf, std::size_t frames);

    struct Stats {
        std::uint64_t buffers = 0;         // 提交次数
        std::uint64_t frames = 0;          // 提交帧数
        std::uint64_t timeouts = 0;        // 等待超时次数
        std::uint64_t wakes = 0;           // 被设备唤醒次数
        std::uint64_t no_space = 0;        // 唤醒后仍无空间（设备不消费的典型征兆）
        // 渲染循环本身的墙钟耗时（不含收尾排空与 Stop）。
        // 收尾/关闭在某些驱动上要几秒，算进去会让"实时倍率"看起来失真。
        double render_seconds = 0.0;
        std::uint64_t discontinuities = 0; // 设备报的数据不连续（欠载/溢出）
        // ★ 电平：测在**送进设备的那一份数据**上 ★
        // 测量点就是 write_interleaved 的入参 —— 那也是 HRP_DUMP_PCM 转储的点，
        // 而转储已被"与源逐字节比对"证明就是送出去的字节。
        // 放在这里的好处：自动覆盖所有调用方与所有分支（含 DoP 载体），
        // 不依赖对上层 fill 契约的理解。
        double sample_peak_db = -1000.0;  // 样品峰值（dBFS）
        double true_peak_db = -1000.0;    // 真峰值（dBTP，4 倍过采样）
        std::uint64_t clip_samples = 0;   // |x| >= 1.0 的累计样点数
        bool true_peak_over = false;      // 真峰值曾超过 0 dBTP（闩锁）

        // ★ 峰值保持窗口（"保持 N 秒"，默认 5 s）★
        // 上面三个是**全程**量（只增不减）：它们回答"这一趟有没有过载"，
        // 但拿来做实时显示就成了"到一个峰以后一直保持到下一个峰"（用户实测的原话）。
        // 下面这几个是**窗口内**的量：超过 hold 秒没有新峰就释放。
        // 时间基准是**已提交的音频时间**（frames/采样率），不是墙钟。
        double window_peak_db = -1000.0;
        double window_true_peak_db = -1000.0;
        std::uint64_t window_clip_samples = 0;
        double window_held_seconds = 0.0;  // 当前最大值已保持多久（用来显示"还有多久释放"）
        double window_audio_seconds = 0.0; // 已提交的音频时间（窗口的右端）

        // ★ 内容转储的自报 ★（HRP_DUMP_PCM）
        // 为什么必须有这两个字段：转储以前是**完全静默**的 —— 设了环境变量却没生成文件
        // （路径写错、或变量在进程启动后才设）时，用户只会看到"文件不存在"，
        // 无从判断是"没转储"还是"转储失败"。实测就是这样卡住的（用户在 hrp-null 上
        // 拿到一句"打不开：.\out.raw"）。
        std::string dump_path;              // 空 = 没要求转储
        std::uint64_t dump_bytes = 0;       // 实际写入字节数
        std::string dump_error;             // 非空 = 要求了但没写成（写清原因）
    };
    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
    // 设峰值保持时长（秒）。0 或负数 = 不保持（只报最近一次提交的值）。
    // 必须在**打开设备之前**设；打开后设只影响后续提交。
    void set_peak_hold_seconds(double s) noexcept;
    [[nodiscard]] double peak_hold_seconds() const noexcept { return peak_hold_seconds_; }
    void set_render_seconds(double s) noexcept;
    [[nodiscard]] const std::string& diagnostics() const noexcept { return diagnostics_; }
    // 最近一次 WaitForSingleObject 的返回码（WAIT_TIMEOUT=0x102，其它值说明等待本身失败）
    [[nodiscard]] unsigned last_wait_result() const noexcept { return last_wait_result_; }

private:
    struct Impl;
    Impl* impl_ = nullptr;
    OutputConfig negotiated_{};
    std::size_t buffer_frames_ = 0;
    double device_period_ms_ = 0.0;
    Stats stats_{};
    unsigned last_wait_result_ = 0;
    std::string diagnostics_;
    double peak_hold_seconds_ = 5.0;  // 峰值保持时长（"保持 N 秒"）
};

// 事件驱动渲染循环。回调返回实际填充的帧数：
//   > 0 继续；0 表示源结束（正常收尾）；抛异常/返回前设置 error 则中止。
class AudioRenderer {
public:
    // 返回填充的帧数；0 = 数据结束
    using FillFn = std::function<std::size_t(hrp::dsp::ChannelBuffer& out, std::size_t frames)>;
    // 每次**成功提交之后**调用（此时数据已交给设备）。
    // 为什么不让调用方在 FillFn 里打印：那会在数据还压在自己手里时做 I/O，
    // 设备此时正在消耗缓冲 —— 实测在虚拟机里足以造成欠载（DoP 一欠载就掉锁）。
    using TickFn = std::function<void()>;
    // 填充**空闲帧**（收尾排空用）。不给就用裸 0（对 PCM 正确）。
    // 为什么需要它：DoP 这类"带协议的空闲"不能是裸 0 —— 全 0 里没有 0x05/0xFA 标记，
    // 而有些驱动的 DoP 判定看到无效标记就把流当 PCM（听感是"音乐 + 宽频沙沙声"）。
    // 实测：收尾那两轮排空曾是 14112 帧全 0（转储逐字节可证），标记在这里断掉。
    // 由 io 层规定"空闲长什么样"是不对的 —— DoP 语义属于调用方，所以做成回调。
    using IdleFn = std::function<void(hrp::dsp::ChannelBuffer& out, std::size_t frames)>;

    // 阻塞渲染直到回调返回 0、超时次数过多或出错。
    // max_seconds > 0 时到时停止（便于自动化测试）。
    [[nodiscard]] bool run(WasapiOutput& out, const FillFn& fill, std::size_t max_frames,
                           unsigned timeout_ms, std::string* error, const TickFn& tick = {},
                           const IdleFn& idle = {});
};

}  // namespace hrp::io
