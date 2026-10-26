#include <hrp/file_offset.hpp>
#include <hrp/utf8_path.hpp>
#include <hrp/wav_reader.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hrp::io {
namespace {

constexpr std::uint16_t kFormatPcm = 1;
constexpr std::uint16_t kFormatFloat = 3;
constexpr std::uint16_t kFormatExtensible = 0xFFFE;

[[nodiscard]] std::uint16_t rd_u16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) |
                                      (static_cast<std::uint16_t>(p[1]) << 8));
}
[[nodiscard]] std::uint32_t rd_u32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}
[[nodiscard]] bool fourcc_is(const std::uint8_t* p, const char* tag) noexcept {
    return std::memcmp(p, tag, 4) == 0;
}

// 缩放因子：1/2^(bits-1)，见头文件说明
[[nodiscard]] double scale_for(unsigned bits) noexcept {
    return 1.0 / static_cast<double>(static_cast<std::uint64_t>(1) << (bits - 1));
}

}  // namespace

WavReader::~WavReader() { close(); }

void WavReader::close() {
    if (file_ != nullptr) {
        std::fclose(file_);
        file_ = nullptr;
    }
    format_ = WavFormat{};
    data_offset_ = 0;
    data_bytes_ = 0;
    data_consumed_ = 0;
    frames_read_ = 0;
    raw_.clear();
    raw_.shrink_to_fit();
}

bool WavReader::open(const std::string& path, std::string* error) {
    close();
    path_ = path;
    file_ = hrp::core::open_utf8_read(path);
    if (file_ == nullptr) {
        if (error != nullptr) {
            *error = "无法打开文件：" + path;
        }
        return false;
    }
    if (!parse_header(error)) {
        close();
        return false;
    }
    return true;
}

bool WavReader::parse_header(std::string* error) {
    auto fail = [error](const std::string& msg) {
        if (error != nullptr) {
            *error = msg;
        }
        return false;
    };

    std::uint8_t hdr[12];
    if (std::fread(hdr, 1, sizeof(hdr), file_) != sizeof(hdr)) {
        return fail("文件太短，读不到 RIFF 头");
    }
    if (!fourcc_is(hdr, "RIFF")) {
        return fail("不是 RIFF 文件（缺少 RIFF 标识）");
    }
    if (!fourcc_is(hdr + 8, "WAVE")) {
        return fail("不是 WAVE 文件（RIFF 类型不是 WAVE）");
    }

    bool have_fmt = false;
    bool have_data = false;
    std::uint16_t block_align = 0;

    // 逐块扫描。未知块按长度跳过；奇数长度按 RIFF 规则补 1 字节。
    for (;;) {
        std::uint8_t ch[8];
        if (std::fread(ch, 1, sizeof(ch), file_) != sizeof(ch)) {
            break;  // 到文件尾
        }
        const std::uint32_t size = rd_u32(ch + 4);
        // 64 位定位（B3）：Windows 上 long 是 32 位，块位置一旦超过 2 GB 就会回绕
        const std::int64_t payload = hrp::core::tell_file(file_);
        if (payload < 0) {
            return fail("文件定位失败");
        }

        if (fourcc_is(ch, "fmt ")) {
            if (size < 16) {
                return fail("fmt 块过短（<16 字节）");
            }
            std::uint8_t f[40] = {};
            const std::size_t want = std::min<std::size_t>(size, sizeof(f));
            if (std::fread(f, 1, want, file_) != want) {
                return fail("fmt 块被截断");
            }
            std::uint16_t tag = rd_u16(f + 0);
            format_.channels = rd_u16(f + 2);
            format_.sample_rate = rd_u32(f + 4);
            format_.bits_per_sample = rd_u16(f + 14);
            block_align = rd_u16(f + 12);
            format_.valid_bits = format_.bits_per_sample;

            if (tag == kFormatExtensible) {
                // 扩展格式：真实格式在 sub-format GUID 的前两字节
                if (size < 40) {
                    return fail("WAVE_FORMAT_EXTENSIBLE 的 fmt 块不足 40 字节");
                }
                format_.valid_bits = rd_u16(f + 18);
                if (format_.valid_bits == 0) {
                    format_.valid_bits = format_.bits_per_sample;
                }
                tag = rd_u16(f + 24);
            }
            format_.format_tag = tag;
            format_.is_float = (tag == kFormatFloat);
            // 8 位 PCM 在 WAV 里是无符号
            format_.is_unsigned = (!format_.is_float && format_.bits_per_sample == 8);
            have_fmt = true;
            // 跳到块尾（含补齐字节）
            const std::int64_t next = payload + static_cast<std::int64_t>(size) +
                                      static_cast<std::int64_t>(size & 1u);
            if (!hrp::core::seek_file(file_, next, hrp::core::SeekOrigin::begin)) {
                return fail("文件定位失败（跳过 fmt 块）");
            }
        } else if (fourcc_is(ch, "data")) {
            data_offset_ = static_cast<std::uint64_t>(payload);
            data_bytes_ = size;
            have_data = true;
            // 不跳过：data 之后的块（少见）暂不关心，位置留在 data 起点
            break;
        } else {
            const std::int64_t next = payload + static_cast<std::int64_t>(size) +
                                      static_cast<std::int64_t>(size & 1u);
            if (!hrp::core::seek_file(file_, next, hrp::core::SeekOrigin::begin)) {
                break;  // 跳过失败：按到尾部处理
            }
        }
    }

    if (!have_fmt) {
        return fail("找不到 fmt 块");
    }
    if (!have_data) {
        return fail("找不到 data 块");
    }
    if (format_.channels == 0 || format_.channels > 64) {
        return fail("通道数非法：" + std::to_string(format_.channels));
    }
    if (format_.sample_rate == 0 || format_.sample_rate > 20000000u) {
        return fail("采样率非法：" + std::to_string(format_.sample_rate));
    }
    if (format_.format_tag != kFormatPcm && format_.format_tag != kFormatFloat) {
        return fail("不支持的格式标签：" + std::to_string(format_.format_tag) +
                    "（目前只支持 PCM 与 IEEE float）");
    }
    const unsigned bps = format_.bytes_per_sample();
    if (bps == 0) {
        return fail("位宽非法");
    }
    // ★ 只接受 16/24/32 位整数 PCM（用户口径 2026-10-26，审核 C3）★
    //   为什么在**这里**就拒：再往里走就是量化器，而量化器只认 16/24/32；
    //   让它"勉强通过"的后果是 8 位写 4 字节（堆越界）或 float 被静默整数化成 int32
    //   —— 后者直接违反不变量 2「要么等于源格式，要么明确失败」。
    //   拒绝要说明"是什么、支持什么"，不能只说"不支持"。
    if (format_.is_float) {
        return fail("不支持 float WAV（" + std::to_string(format_.bits_per_sample) +
                    " 位浮点）：本播放器只送整数 PCM（16/24/32 位），"
                    "不做浮点→整数转换（否则就不是『逐位送进设备』了）。"
                    "请用整数格式导出，或换 flac。");
    }
    if (format_.bits_per_sample != 16 && format_.bits_per_sample != 24 &&
        format_.bits_per_sample != 32) {
        return fail("不支持的整数位宽：" + std::to_string(format_.bits_per_sample) +
                    "（只接受 16/24/32 位整数 PCM；8 位与 64 位明确拒绝，不做升降位转换）");
    }
    if (block_align == 0) {
        block_align = static_cast<std::uint16_t>(bps * format_.channels);
    }

    // 帧数：data 块大小给出。size 为 0 或 0xFFFFFFFF 视为"到文件尾"（流式 WAV）
    if (data_bytes_ != 0 && data_bytes_ != 0xFFFFFFFFu) {
        format_.frame_count = static_cast<std::size_t>(data_bytes_ / block_align);
        format_.frame_count_known = true;
        // 以块对齐为准，避免尾部不完整帧被读进来
        data_bytes_ = static_cast<std::uint64_t>(format_.frame_count) * block_align;
    } else {
        format_.frame_count = 0;
        format_.frame_count_known = false;
    }

    // 64 位定位（B3）：data 块起点可以出现在 2 GB 之后
    if (!hrp::core::seek_file(file_, static_cast<std::int64_t>(data_offset_),
                              hrp::core::SeekOrigin::begin)) {
        return fail("定位到 data 块失败");
    }
    raw_.resize(static_cast<std::size_t>(block_align) * 4096u);
    return true;
}

void WavReader::decode_frames(const std::uint8_t* raw, std::size_t frames,
                                hrp::dsp::ChannelBuffer& out) const {
    const unsigned ch_count = format_.channels;
    const unsigned bps = format_.bytes_per_sample();
    const std::size_t stride = static_cast<std::size_t>(bps) * ch_count;
    const double scale = scale_for(format_.bits_per_sample);

    for (unsigned ch = 0; ch < ch_count; ++ch) {
        if (ch >= out.channels()) {
            break;
        }
        double* dst = out.channel(ch);
        const std::uint8_t* p = raw + static_cast<std::size_t>(ch) * bps;
        for (std::size_t i = 0; i < frames; ++i) {
            double v = 0.0;
            if (format_.is_float) {
                if (bps == 4) {
                    float f = 0.0F;
                    std::memcpy(&f, p, 4);
                    v = static_cast<double>(f);
                } else {
                    std::memcpy(&v, p, 8);
                }
            } else if (format_.is_unsigned) {
                // 8 位无符号：减 128 后再缩放
                v = (static_cast<double>(p[0]) - 128.0) * scale;
            } else if (bps == 2) {
                const auto raw16 = static_cast<std::int16_t>(rd_u16(p));
                v = static_cast<double>(raw16) * scale;
            } else if (bps == 3) {
                // 24 位小端，符号扩展
                std::int32_t s = static_cast<std::int32_t>(p[0]) |
                                 (static_cast<std::int32_t>(p[1]) << 8) |
                                 (static_cast<std::int32_t>(p[2]) << 16);
                if ((s & 0x00800000) != 0) {
                    s |= static_cast<std::int32_t>(0xFF000000);  // 负值回填高位
                }
                v = static_cast<double>(s) * scale;
            } else {
                const auto raw32 = static_cast<std::int32_t>(rd_u32(p));
                v = static_cast<double>(raw32) * scale;
            }
            dst[i] = v;
            p += stride;
        }
    }
    if (out.channels() > ch_count) {
        for (unsigned ch = ch_count; ch < out.channels(); ++ch) {
            double* dst = out.channel(ch);
            for (std::size_t i = 0; i < frames; ++i) {
                dst[i] = 0.0;
            }
        }
    }
}

std::size_t WavReader::read_frames(hrp::dsp::ChannelBuffer& out, std::size_t max_frames) {
    if (file_ == nullptr || max_frames == 0) {
        return 0;
    }
    const std::size_t stride = static_cast<std::size_t>(format_.bytes_per_sample()) *
                               format_.channels;
    std::uint64_t remaining = 0;
    if (format_.frame_count_known) {
        remaining = data_bytes_ - data_consumed_;
    } else {
        remaining = 0xFFFFFFFFFFFFFFFFull;  // 未知长度：按 EOF 收敛
    }
    if (remaining == 0) {
        return 0;
    }
    const std::size_t want = static_cast<std::size_t>(
        std::min<std::uint64_t>(remaining / stride, static_cast<std::uint64_t>(max_frames)));
    if (want == 0) {
        return 0;
    }
    const std::size_t bytes = want * stride;
    if (raw_.size() < bytes) {
        raw_.resize(bytes);
    }
    const std::size_t got_bytes = std::fread(raw_.data(), 1, bytes, file_);
    const std::size_t got = got_bytes / stride;
    if (got == 0) {
        return 0;
    }
    decode_frames(raw_.data(), got, out);
    data_consumed_ += static_cast<std::uint64_t>(got) * stride;
    frames_read_ += got;
    out.set_frames(got);
    return got;
}

bool WavReader::seek_frame(std::size_t frame) {
    if (file_ == nullptr || !format_.valid()) {
        return false;
    }
    const std::size_t stride = static_cast<std::size_t>(format_.bytes_per_sample()) *
                               format_.channels;
    const std::uint64_t byte_off = static_cast<std::uint64_t>(frame) * stride;
    if (format_.frame_count_known && byte_off > data_bytes_) {
        return false;
    }
    // 64 位定位（B3）：data_offset_ + byte_off 会超过 2 GB，而 `static_cast<long>` 在 Windows 上
    // 是 32 位 —— 实测过 2.5 GB 的 WAV 在这里溢出成负数、fseek 失败（open() 与帧数却都正常，
    // 所以这个缺陷只在"往深处跳"时才暴露）。
    const std::int64_t target = static_cast<std::int64_t>(data_offset_ + byte_off);
    if (!hrp::core::seek_file(file_, target, hrp::core::SeekOrigin::begin)) {
        return false;
    }
    data_consumed_ = byte_off;
    frames_read_ = frame;
    return true;
}

}  // namespace hrp::io
