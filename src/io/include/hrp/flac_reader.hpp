#pragma once

// ============================================================================
// FLAC 读取（基于 dr_flac 单头文件解码器）
// ============================================================================
// 为什么用 dr_flac 而不是自己写解码器：
//   · 单头文件、公共领域/MIT-0，**无构建系统依赖**，符合本项目的绿色约定；
//   · FLAC 解码涉及帧头解析、子帧类型、LPC、Rice 编码、CRC 校验、seek table 等，
//     自己实现的风险远高于收益（而且没有参考实现就无法自证正确）。
//
// 为什么用 f32 而不是 s32 接口：
//   dr_flac 的 f32 输出**明确归一化到 [-1,1]**，语义无歧义；
//   而 s32 输出是否按位左对齐到 32 位在不同文档说法不一致 —— 猜错会得到
//   整体增益错误（听感上"音量不对"，且不会崩，属于最难发现的错误）。
//   代价只有 32 位 FLAC 会有约 1e-7 的相对损失（转换到内部 double 后），可忽略。
//
// 为什么要自定义 IO 而不是 drflac_open_file：
//   dr_flac **没有**宽字符打开接口，而 Windows 上窄路径按 ANSI 代码页解释，
//   非 ASCII 文件名（实测日文）必然打不开。所以自己用 `_wfopen`（见 utf8_path.hpp）
//   打开文件，再把 read/seek/tell 回调交给 dr_flac。
//
// 接口与 WavReader 保持一致，便于上层统一处理。

#include <cstddef>
#include <cstdio>
#include <string>
#include <vector>

#include <hrp/channel_buffer.hpp>
#include <hrp/utf8_path.hpp>

// third_party 以 SYSTEM 方式包含，dr_flac.h 自身的警告会被抑制
#include <dr_flac.h>

namespace hrp::io {

struct FlacFormat {
    unsigned channels = 0;
    unsigned sample_rate = 0;
    unsigned bits_per_sample = 0;
    std::size_t frame_count = 0;  // STREAMINFO 里的总采样帧数
    bool frame_count_known = false;

    [[nodiscard]] bool valid() const noexcept {
        return channels > 0 && sample_rate > 0;
    }
};

class FlacReader {
public:
    FlacReader() = default;
    ~FlacReader() { close(); }
    FlacReader(const FlacReader&) = delete;
    FlacReader& operator=(const FlacReader&) = delete;

    [[nodiscard]] bool open(const std::string& path, std::string* error = nullptr) {
        close();
        flac_ = open_callbacks(path);
        if (flac_ == nullptr) {
            if (error != nullptr) {
                *error = "不是有效的 FLAC 或解码器无法打开：" + path;
            }
            return false;
        }
        format_.channels = flac_->channels;
        format_.sample_rate = flac_->sampleRate;
        format_.bits_per_sample = flac_->bitsPerSample;
        format_.frame_count = static_cast<std::size_t>(flac_->totalPCMFrameCount);
        format_.frame_count_known = flac_->totalPCMFrameCount > 0;
        return true;
    }

    void close() {
        if (flac_ != nullptr) {
            drflac_close(flac_);
            flac_ = nullptr;
        }
        if (file_ != nullptr) {
            std::fclose(file_);
            file_ = nullptr;
        }
        format_ = FlacFormat{};
        frames_read_ = 0;
        interleaved_.clear();
        interleaved_.shrink_to_fit();
    }

    [[nodiscard]] bool is_open() const noexcept { return flac_ != nullptr; }
    [[nodiscard]] const FlacFormat& format() const noexcept { return format_; }

    // 解出至多 max_frames 帧到平面 double [-1,1]（通道数须 >= 源通道数）
    std::size_t read_frames(hrp::dsp::ChannelBuffer& out, std::size_t max_frames) {
        if (flac_ == nullptr || max_frames == 0) {
            return 0;
        }
        const unsigned ch = format_.channels;
        if (ch == 0 || out.channels() < ch) {
            return 0;
        }
        const std::size_t need = max_frames * static_cast<std::size_t>(ch);
        if (interleaved_.size() < need) {
            interleaved_.resize(need);
        }
        const drflac_uint64 got =
            drflac_read_pcm_frames_f32(flac_, static_cast<drflac_uint64>(max_frames),
                                       interleaved_.data());
        if (got == 0) {
            return 0;
        }
        const std::size_t frames = static_cast<std::size_t>(got);
        for (std::size_t i = 0; i < frames; ++i) {
            for (unsigned c = 0; c < ch; ++c) {
                out.channel(c)[i] = static_cast<double>(interleaved_[i * ch + c]);
            }
        }
        for (unsigned c = ch; c < out.channels(); ++c) {
            double* dst = out.channel(c);
            for (std::size_t i = 0; i < frames; ++i) {
                dst[i] = 0.0;
            }
        }
        frames_read_ += frames;
        out.set_frames(frames);
        return frames;
    }

    [[nodiscard]] bool seek_frame(std::size_t frame) {
        if (flac_ == nullptr) {
            return false;
        }
        if (drflac_seek_to_pcm_frame(flac_, static_cast<drflac_uint64>(frame)) == 0) {
            return false;
        }
        frames_read_ = frame;
        return true;
    }

    [[nodiscard]] std::size_t frames_read() const noexcept { return frames_read_; }

private:
    // ---- dr_flac 自定义 IO：建立在 _wfopen 之上，因此支持非 ASCII 路径 ----
    [[nodiscard]] static std::size_t read_proc(void* user, void* out, std::size_t bytes) {
        return std::fread(out, 1, bytes, static_cast<std::FILE*>(user));
    }
    [[nodiscard]] static drflac_bool32 seek_proc(void* user, int offset,
                                                drflac_seek_origin origin) {
        // dr_flac 的 origin 有三个值（SET/CUR/END），而且它打开时会**从文件尾部**定位
        // 去读 metadata —— 漏掉 END 会让定位落在错误位置，直接导致打开失败。
        int whence = SEEK_SET;
        if (origin == DRFLAC_SEEK_CUR) {
            whence = SEEK_CUR;
        } else if (origin == DRFLAC_SEEK_END) {
            whence = SEEK_END;
        }
        return std::fseek(static_cast<std::FILE*>(user), offset, whence) == 0 ? DRFLAC_TRUE
                                                                             : DRFLAC_FALSE;
    }
    [[nodiscard]] static drflac_bool32 tell_proc(void* user, drflac_int64* cursor) {
        const long pos = std::ftell(static_cast<std::FILE*>(user));
        if (pos < 0) {
            return DRFLAC_FALSE;
        }
        *cursor = static_cast<drflac_int64>(pos);
        return DRFLAC_TRUE;
    }

    [[nodiscard]] drflac* open_callbacks(const std::string& path) {
        std::FILE* fp = hrp::core::open_utf8_read(path);
        if (fp == nullptr) {
            return nullptr;
        }
        drflac* f = drflac_open(read_proc, seek_proc, tell_proc, fp, nullptr);
        if (f == nullptr) {
            std::fclose(fp);
            return nullptr;
        }
        file_ = fp;
        return f;
    }

    drflac* flac_ = nullptr;
    std::FILE* file_ = nullptr;
    FlacFormat format_{};
    std::size_t frames_read_ = 0;
    std::vector<float> interleaved_;
};

}  // namespace hrp::io
