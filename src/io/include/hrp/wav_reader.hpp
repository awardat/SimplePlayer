#pragma once

// ============================================================================
// WAV 读取（Phase 3：IO 层）
// ============================================================================
// 定位：把文件里的样本解成内部的**平面 double**（每通道一段连续内存，§13 决定 1），
// 供阶段链直接消费。解码器只做"格式 → double"，不做任何 DSP。
//
// ## 为什么缩放用 1/2^(n-1) 而不是 1/(2^(n-1)-1)
// 有符号 PCM 的整数范围是 [-2^(n-1), 2^(n-1)-1]（负半轴多一个值）。
//   · 用 1/(2^(n-1)-1)：−full-scale 会映到 −1.00003…，**超出 [-1,1]**；
//   · 用 1/2^(n-1)：映到 [-1, 1-2^(1-n)]，落在 [-1,1] 内，且 round(x*2^(n-1)) 可**精确还原**。
// 后者才是可逆的，也避免了"×32767"这类经典错误。
//
// ## 流式而非整文件载入
// 长曲目（DSD 转出的 705.6 kHz WAV 可达数 GB）不能整段读进内存。
// `read_frames` 每次只解一块，内部只保留文件游标与计数。
//
// ## 支持的格式
//   · PCM 8/16/24/32 位（8 位在 WAV 里是**无符号**，须减 128）
//   · IEEE float 32/64 位
//   · WAVE_FORMAT_EXTENSIBLE（0xFFFE）：取 sub-format GUID 的前两字节判定真实格式
//   · 未知块（LIST/INFO/fact…）按长度跳过，奇数长度按 RIFF 规则补 1 字节
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include <hrp/channel_buffer.hpp>

namespace hrp::io {

struct WavFormat {
    unsigned channels = 0;
    unsigned sample_rate = 0;
    unsigned bits_per_sample = 0;   // 容器位宽（含填充位）
    unsigned valid_bits = 0;        // 有效位宽（extensible 里可能小于容器位宽）
    bool is_float = false;
    bool is_unsigned = false;       // 8 位 PCM 为 true
    std::uint16_t format_tag = 0;   // 解析后的真实格式（1=PCM, 3=float）
    std::size_t frame_count = 0;    // data 块给出的帧数（未知时为 0）
    bool frame_count_known = false;

    [[nodiscard]] bool valid() const noexcept {
        return channels > 0 && sample_rate > 0 && bits_per_sample > 0 && format_tag != 0;
    }
    [[nodiscard]] unsigned bytes_per_sample() const noexcept { return (bits_per_sample + 7u) / 8u; }
};

class WavReader {
public:
    WavReader() = default;
    ~WavReader();
    WavReader(const WavReader&) = delete;
    WavReader& operator=(const WavReader&) = delete;

    // 打开并解析头部（不读音频数据）。失败时填 error。
    [[nodiscard]] bool open(const std::string& path, std::string* error = nullptr);
    void close();
    [[nodiscard]] bool is_open() const noexcept { return file_ != nullptr; }
    [[nodiscard]] const WavFormat& format() const noexcept { return format_; }

    // 读取至多 max_frames 帧到平面 double（[-1,1]）。返回实际帧数；0 表示已到结尾。
    // out 的通道数须 >= format().channels，容量须 >= max_frames。
    std::size_t read_frames(hrp::dsp::ChannelBuffer& out, std::size_t max_frames);

    // 定位到指定帧（从 data 块起点算）。越界返回 false。
    [[nodiscard]] bool seek_frame(std::size_t frame);

    [[nodiscard]] std::size_t frames_read() const noexcept { return frames_read_; }
    [[nodiscard]] const std::string& path() const noexcept { return path_; }

private:
    [[nodiscard]] bool parse_header(std::string* error);
    void decode_frames(const std::uint8_t* raw, std::size_t frames,
                                            hrp::dsp::ChannelBuffer& out) const;

    std::FILE* file_ = nullptr;
    std::string path_;
    WavFormat format_{};
    std::uint64_t data_offset_ = 0;   // data 块负载在文件中的偏移
    std::uint64_t data_bytes_ = 0;    // data 块负载字节数
    std::uint64_t data_consumed_ = 0; // 已消费字节数
    std::size_t frames_read_ = 0;
    std::vector<std::uint8_t> raw_;   // 复用的解码缓冲（不在音频线程分配）
};

}  // namespace hrp::io
