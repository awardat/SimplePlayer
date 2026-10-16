#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace hrp::io::asio {

// 数据来源方式。
enum class BufferMode {
    Segmented,  // **默认**：读取线程 + 环形缓冲（内存占用与文件长度无关）
    Memory,     // --load-all：整段载入内存（确定性高，但内存与文件长度成正比）
};

// 自定义"DSD 字节源"。给定了它就用它，不再去打开 DSD 文件。
// 用途：让 PCM(WAV/FLAC) 经重新调制后走同一条 ASIO 输出路径 ——
// 这也是将来 hrp-play --asio 统一入口需要的东西。
struct ByteSource {
    // 产出 MSB-first 打包的 DSD 字节，语义同 DsdReader::read_raw_bytes
    std::function<std::size_t(std::uint8_t* const*, std::size_t)> read;
    unsigned channels = 0;
    unsigned output_rate = 0;  // 源产出的 DSD 比特率（= 要交给驱动的率）
    double source_seconds = 0.0;  // 源素材时长（仅用于报告与内存模式估算；0 = 未知）
    bool pcm_input = false;       // 仅用于报告"输入是 PCM 还是 DSD"
};

struct DsdPlaybackOptions {
    std::string path;             // DSF/DFF 文件（用 source 时忽略）
    // 要播的秒数：**0 = 整个文件**（默认）。
    // Segmented 模式下内存占用与文件长度无关，所以整文件是安全默认值；
    // Memory 模式整文件就需要与文件等量的内存（会明确报出所需 MB）。
    double seconds = 0.0;
    BufferMode buffer_mode = BufferMode::Segmented;
    // 重新调制到更高的 DSD 率（DSD64 -> DSD128/256）。这也是 native DSD 下"换率"的正解：
    // 直接改采样率是做不到的（驱动不接受与数据不符的率），必须重新调制。
    bool sdm = false;
    // sdm 时的目标 DSD 率；0 = 文件率的 2 倍（保守的一步，通常 DSD64 -> DSD128）。
    double target_dsd_rate = 0.0;
    // 调制器阶数与噪声整形极点（暴露出来是为了能直接对比听感）。
    // 注意：实测 >2 阶会发散（误差反馈拓扑的固有限制），发散了会明确报出。
    int modulator_order = 2;
    double modulator_rho = 1.0;
    double dsd_rate = 2822400.0;  // 非 sdm 时的期望率（须与文件一致）
    bool list_only = false;       // 只探测并打印计划，不真正开流
    // 给定则用它作为 DSD 字节源（PCM->SDM 等），不再打开 path
    ByteSource source;
};

struct DsdPlaybackResult {
    bool ok = false;
    std::string error;
    std::string driver_name;
    std::string note;        // 非致命说明（例如"请求的率与文件不符，已用文件自身的率"）
    long channels = 0;
    long buffer_size = 0;    // ASIO 缓冲（DSD 样本数）
    long channel_type = 0;   // ASIOSampleType：32/33 = 1 比特 DSD；40 = 8 比特 DSD
    long callbacks = 0;
    double seconds_played = 0.0;
    bool bits_reversed = false;  // 驱动为 LSB-first 时生产线程做了逐字节反转
    double file_seconds = 0.0;   // 文件总时长（未知时为 0）
    double ring_seconds = 0.0;   // Segmented：环形缓冲能缓存多少秒
    double memory_mb = 0.0;      // Memory：实际载入的内存量（MB）
    long underruns = 0;          // 回调时数据供不上的次数（应为 0）
    // ★ 单位判据（客观、不靠听）★
    // DSD 的 bufferSize 到底按"DSD 样本"还是"字节"解释？我按 /8 换算。
    // 若驱动在播放期间推进的样本数 / 我们写入的样本数 ≈ 8，说明我们只写了 1/8，
    // 驱动播完就播陈旧数据 —— 听感就是明显失真（而且欠载计数永远为 0，抓不到）。
    // 查询用 ASIOGetSamplePosition（驱动自己的样本时钟）。
    double driver_vs_written = 0.0;  // 0 = 未取到；1.0 = 一致；8.0 = 少写 8 倍
    bool memory_mode = false;    // 实际用的数据来源方式
    bool pcm_input = false;      // 输入素材是 PCM（经重新调制）还是 DSD
    bool remodulated = false;    // 是否走了重新调制（DSD -> SDM）
    unsigned output_dsd_rate = 0;  // 实际输出的 DSD 率
    unsigned carrier_rate = 0;   // 重新调制时的载体率（= 目标率/16）
    std::string remod_diagnostics;  // 重新调制管线的参数与抽取器诊断
    bool modulator_diverged = false;  // 调制器发散过（此时输出就是噪声，必须声张）
    // 自证串：源消费量 / 输出量 / 期望比值 / 各中间级帧数。
    // 为什么必须打印：听感上的"倍速"几乎总是**源消费量与输出量不成比例**，
    // 而这个比值只看代码是看不出来的（本项目历史上就因此漏过一个 2.32 倍的 bug）。
    std::string selfcheck;
};

// 用 ASIO native DSD 播放文件的一段（整段先载入内存，回调里零 I/O）。
[[nodiscard]] DsdPlaybackResult play_dsd_native(const DsdPlaybackOptions& options);

// PCM 素材源：打开 WAV/FLAC，建立"重新调制到目标 DSD 率"，交出可交给
// play_dsd_native 的 ByteSource。
//
// 为什么不把 DSD 也包进来：DSD 素材直接给 play_dsd_native 传 path 就够了 ——
// 它内部已包含"直通 or 重新调制"的选择。这里只补它做不到的那一半：
// **把 PCM 变成 DSD 字节流**。两个工具（hrp-asioplay / hrp-play --asio）共用它，
// 避免各自复制一份。
class PcmSource {
public:
    PcmSource();
    ~PcmSource();
    PcmSource(const PcmSource&) = delete;
    PcmSource& operator=(const PcmSource&) = delete;

    // target_dsd_rate 必须 > 0（PCM 变成 DSD 的唯一通路就是重新调制）。
    [[nodiscard]] bool open(const std::string& path, unsigned target_dsd_rate, int modulator_order,
                            double modulator_rho, std::string* error);

    [[nodiscard]] const ByteSource& source() const noexcept { return source_; }
    [[nodiscard]] const std::string& description() const noexcept { return description_; }
    [[nodiscard]] const std::string& diagnostics() const noexcept { return diagnostics_; }
    [[nodiscard]] unsigned input_rate() const noexcept { return input_rate_; }
    [[nodiscard]] unsigned channels() const noexcept { return channels_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    ByteSource source_;
    std::string description_;
    std::string diagnostics_;
    unsigned input_rate_ = 0;
    unsigned channels_ = 0;
};

}  // namespace hrp::io::asio
