#pragma once

// ============================================================================
// WAV 写入（离线重采样器的输出侧）
// ============================================================================
// 为什么需要它：本项目到 M3 为止**只往设备写**，没有任何文件写入器。
// 离线重采样（`sp-resample`）要"输入文件 + 目标位深 + 目标采样率 → 输出文件"，
// 于是必须有写入侧。它与读侧（`wav_reader`）构成**可判据的往返**：
//
//     读：v / 2^(bits−1)（`scale_for` 是精确的 2 的幂）
//     写：llround(x · 2^(bits−1))（`quantize_sample`，与设备侧**同一条规则**）
//   ⇒ **同格式往返逐字节相同**。这条不是"应该"，而是可判据的（见 tests/test_wav_writer.cpp）。
//
// ★ 与设备侧共用同一条量化规则 ★（`pcm_format.hpp` 的 `quantize_sample`）：
//   容器 16/24/32 位；`valid_bits < bits` 时**左对齐**、低 `bits − valid_bits` 位恒 0。
//   这条规则曾经咬过人（写满 32 位不符合 wValidBitsPerSample 的约定）⇒ 不另写一份。
//
// 头部形态：
//   · `valid_bits == bits` 且 声道 ≤ 2 ⇒ **普通 PCM**（fmt 块 16 字节）
//   · 否则（`valid_bits < bits` 或 声道 > 2）⇒ **WAVE_FORMAT_EXTENSIBLE**（fmt 块 40 字节，
//     含 `wValidBitsPerSample` 与 sub-format GUID）—— 与读侧的解析一一对应。
//
// 收尾必须调用 `close()`：RIFF 与 data 的长度在收尾时**回填**（流式写入时事先不知道总长）。
// 超过 4 GB 的输出会**明确失败**（RIFF 的 32 位长度放不下；RF64 不在范围内）。

#include <cstdint>
#include <cstdio>
#include <string>

#include <hrp/channel_buffer.hpp>

namespace hrp::io {

struct WavWriteSpec {
    unsigned channels = 2;
    unsigned sample_rate = 48000;
    unsigned bits = 24;         // **容器**位宽：16 / 24 / 32
    unsigned valid_bits = 0;    // 0 = 与容器相同；< bits ⇒ 左对齐、低位恒 0
};

class WavWriter {
  public:
    WavWriter() = default;
    ~WavWriter();
    WavWriter(const WavWriter&) = delete;
    WavWriter& operator=(const WavWriter&) = delete;

    // 建文件并写头部（长度字段先占位，close 时回填）。
    [[nodiscard]] bool open(const std::string& path, const WavWriteSpec& spec,
                            std::string* error = nullptr);

    // 写入 frames 帧（planar double，取值范围 [-1, 1]）。量化规则见文件头。
    [[nodiscard]] bool write_frames(const hrp::dsp::ChannelBuffer& buf, std::size_t frames,
                                    std::string* error = nullptr);

    // 回填 RIFF/data 长度并关闭。**必须调用**，否则头部长度是 0（文件读起来是空数据）。
    [[nodiscard]] bool close(std::string* error = nullptr);

    [[nodiscard]] bool is_open() const noexcept { return file_ != nullptr; }
    [[nodiscard]] std::uint64_t frames_written() const noexcept { return frames_written_; }
    [[nodiscard]] const WavWriteSpec& spec() const noexcept { return spec_; }
    [[nodiscard]] std::uint64_t data_bytes() const noexcept { return data_bytes_; }
    [[nodiscard]] const std::string& path() const noexcept { return path_; }

  private:
    [[nodiscard]] bool write_bytes(const void* p, std::size_t n, std::string* error);

    std::FILE* file_ = nullptr;
    WavWriteSpec spec_{};
    std::string path_;
    std::uint64_t frames_written_ = 0;
    std::uint64_t data_bytes_ = 0;
    std::uint16_t block_align_ = 0;
    bool extensible_ = false;
};

}  // namespace hrp::io
