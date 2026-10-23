// WAV 写入（见头文件的规则说明）

#include <hrp/wav_writer.hpp>

#include <cstring>
#include <vector>

#include <hrp/file_offset.hpp>
#include <hrp/utf8_path.hpp>
#include <hrp/pcm_format.hpp>

namespace hrp::io {
namespace {

constexpr std::uint16_t kFormatPcm = 1;
constexpr std::uint16_t kFormatExtensible = 0xFFFE;

void put_u16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
}
void put_u32(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}

[[nodiscard]] bool bits_supported(unsigned bits) noexcept {
    return bits == 16 || bits == 24 || bits == 32;
}

}  // namespace

WavWriter::~WavWriter() {
    if (file_ != nullptr) {
        std::fclose(file_);
    }
}

bool WavWriter::write_bytes(const void* p, std::size_t n, std::string* error) {
    if (file_ == nullptr) {
        if (error != nullptr) { *error = "写入器未打开"; }
        return false;
    }
    if (std::fwrite(p, 1, n, file_) != n) {
        if (error != nullptr) { *error = "写文件失败（磁盘满或路径不可写）：" + path_; }
        return false;
    }
    return true;
}

bool WavWriter::open(const std::string& path, const WavWriteSpec& spec, std::string* error) {
    auto fail = [error](const std::string& msg) {
        if (error != nullptr) { *error = msg; }
        return false;
    };
    if (file_ != nullptr) {
        return fail("写入器已经打开（先 close）");
    }
    if (!bits_supported(spec.bits)) {
        return fail("容器位宽只支持 16 / 24 / 32（收到 " + std::to_string(spec.bits) + "）");
    }
    if (spec.channels == 0 || spec.channels > 64) {
        return fail("通道数必须在 1..64（收到 " + std::to_string(spec.channels) + "）");
    }
    if (spec.sample_rate == 0 || spec.sample_rate > 20000000u) {
        return fail("采样率非法（收到 " + std::to_string(spec.sample_rate) + "）");
    }
    const unsigned valid = (spec.valid_bits == 0 || spec.valid_bits > spec.bits) ? spec.bits
                                                                                : spec.valid_bits;
    if (valid != spec.bits && spec.bits != 32) {
        // 只有"32 位容器 + 更少有效位"是本项目用到的形态（24-in-32）；
        // 其它组合没有实测过，明确拒绝而不是猜。
        return fail("有效位少于容器位宽只支持 32 位容器（24-in-32）；收到 " +
                    std::to_string(spec.bits) + " 位容器 / " + std::to_string(valid) + " 位有效");
    }
    spec_ = spec;
    spec_.valid_bits = valid;
    block_align_ = static_cast<std::uint16_t>(spec_.channels * (spec_.bits / 8u));
    extensible_ = (valid != spec_.bits) || (spec_.channels > 2);
    path_ = path;
    // ★ 同 dsf_reader 的坑：UTF-8 路径必须走 open_utf8_write（_wfopen + 长路径）★
    //   否则写到含非 ASCII 的目录（如 `D:\Lossless\DSD.古典\`）会失败。
    //   2026-10-23 用户实测发现的同一类缺陷（`.dsf` 那条更严重，因为播放直接打不开）。
    file_ = hrp::core::open_utf8_write(path);
    if (file_ == nullptr) {
        return fail("打不开输出文件（路径或权限）：" + path);
    }
    // ---- 头部（长度字段先占位；close 回填）----
    const std::uint32_t byte_rate = spec_.sample_rate * block_align_;
    std::uint8_t hdr[12 + 8 + 40 + 8] = {};
    std::memcpy(hdr, "RIFF", 4);
    put_u32(hdr + 4, 0);              // 回填：36 + fmt + data
    std::memcpy(hdr + 8, "WAVE", 4);
    std::memcpy(hdr + 12, "fmt ", 4);
    const std::uint32_t fmt_size = extensible_ ? 40u : 16u;
    put_u32(hdr + 16, fmt_size);
    put_u16(hdr + 20, extensible_ ? kFormatExtensible : kFormatPcm);
    put_u16(hdr + 22, static_cast<std::uint16_t>(spec_.channels));
    put_u32(hdr + 24, spec_.sample_rate);
    put_u32(hdr + 28, byte_rate);
    put_u16(hdr + 32, block_align_);
    put_u16(hdr + 34, static_cast<std::uint16_t>(spec_.bits));
    if (extensible_) {
        put_u16(hdr + 36, 22);        // cbSize
        put_u16(hdr + 38, static_cast<std::uint16_t>(valid));   // wValidBitsPerSample
        put_u32(hdr + 40, 0);         // dwChannelMask（0 = 未指定）
        // sub-format GUID：KSDATAFORMAT_SUBTYPE_PCM，前两字节是真正的格式标签
        put_u16(hdr + 44, kFormatPcm);
        static const std::uint8_t kGuidTail[14] = {0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                                   0x80, 0x00, 0x00, 0xAA, 0x00, 0x38,
                                                   0x9B, 0x71};
        std::memcpy(hdr + 46, kGuidTail, sizeof(kGuidTail));
    }
    const std::size_t fmt_bytes = 20 + fmt_size;
    std::memcpy(hdr + fmt_bytes, "data", 4);
    put_u32(hdr + fmt_bytes + 4, 0);  // 回填：data 字节数
    if (!write_bytes(hdr, fmt_bytes + 8, error)) {
        std::fclose(file_);
        file_ = nullptr;
        return false;
    }
    frames_written_ = 0;
    data_bytes_ = 0;
    return true;
}

bool WavWriter::write_frames(const hrp::dsp::ChannelBuffer& buf, std::size_t frames,
                             std::string* error) {
    if (file_ == nullptr) {
        if (error != nullptr) { *error = "写入器未打开"; }
        return false;
    }
    if (frames == 0) {
        return true;
    }
    if (buf.channels() < spec_.channels) {
        if (error != nullptr) { *error = "缓冲区通道数不足"; }
        return false;
    }
    const std::size_t bytes_per = spec_.bits / 8u;
    std::vector<std::uint8_t> row(frames * spec_.channels * bytes_per);
    for (std::size_t i = 0; i < frames; ++i) {
        for (unsigned c = 0; c < spec_.channels; ++c) {
            const double x = buf.channel(c)[i];
            const std::int64_t v = quantize_sample(x, spec_.bits, spec_.valid_bits);
            std::uint8_t* p = row.data() + (i * spec_.channels + c) * bytes_per;
            // 小端；容器位宽决定字节数（16 → 2、24 → 3、32 → 4）
            for (std::size_t b = 0; b < bytes_per; ++b) {
                p[b] = static_cast<std::uint8_t>(
                    (static_cast<std::uint64_t>(v) >> (8u * b)) & 0xFFu);
            }
        }
    }
    if (!write_bytes(row.data(), row.size(), error)) {
        return false;
    }
    frames_written_ += frames;
    data_bytes_ += row.size();
    return true;
}

bool WavWriter::close(std::string* error) {
    if (file_ == nullptr) {
        return true;  // 幂等
    }
    auto fail = [error](const std::string& msg) {
        if (error != nullptr) { *error = msg; }
        return false;
    };
    // 文件布局（写头部时用的就是这套偏移，回填必须与之一致）：
    //   0..11   RIFF + 长度 + WAVE
    //   12..15  "fmt "
    //   16..19  fmt 长度
    //   20..    fmt 负载（16 或 40 字节）
    //   data_chunk_off      "data"
    //   data_chunk_off + 4  data 长度   ← 回填点
    const std::uint32_t fmt_size = extensible_ ? 40u : 16u;
    const std::uint64_t data_chunk_off = 20u + fmt_size;
    const std::uint64_t riff_size = 4u + (8u + fmt_size) + (8u + data_bytes_);
    // ★ RIFF 的 32 位长度放不下 >4 GB ⇒ **明确失败**（RF64 不在范围内）★
    // ⚠ 这里曾经算错偏移（多加了 12），把 data 长度写进了**数据区**：最后一个样本被写成
    //   `0A 00`，而 data 长度字段仍是 0 ⇒ 读侧 `frame_count = 0`、末尾样本错。
    //   教训：回填偏移必须与写头部时的偏移用**同一套算式**（下面就是）。
    if (data_bytes_ > 0xFFFFFFFFull || riff_size > 0xFFFFFFFFull) {
        std::fclose(file_);
        file_ = nullptr;
        return fail("输出超过 4 GB，RIFF 的 32 位长度放不下（RF64 不在范围内）：" + path_);
    }
    std::uint8_t b4[4] = {};
    // 回填 RIFF 长度（偏移 4）
    put_u32(b4, static_cast<std::uint32_t>(riff_size));
    if (!hrp::core::seek_file(file_, 4, hrp::core::SeekOrigin::begin) || !write_bytes(b4, 4, error)) {
        std::fclose(file_);
        file_ = nullptr;
        return fail("回填 RIFF 长度失败");
    }
    // 回填 data 长度
    put_u32(b4, static_cast<std::uint32_t>(data_bytes_));
    if (!hrp::core::seek_file(file_, static_cast<std::int64_t>(data_chunk_off + 4u),
                              hrp::core::SeekOrigin::begin) ||
        !write_bytes(b4, 4, error)) {
        std::fclose(file_);
        file_ = nullptr;
        return fail("回填 data 长度失败");
    }
    if (std::fclose(file_) != 0) {
        file_ = nullptr;
        return fail("关闭输出文件失败：" + path_);
    }
    file_ = nullptr;
    return true;
}

}  // namespace hrp::io
