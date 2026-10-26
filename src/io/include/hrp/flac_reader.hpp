#pragma once

// ============================================================================
// FLAC 读取（基于 dr_flac 单头文件解码器）
// ============================================================================
// 为什么用 dr_flac 而不是自己写解码器：FLAC 解码涉及帧头、子帧类型、LPC、Rice 编码、
// CRC、seek table 等，自己实现的风险远高于收益，而且没有参考实现就无法自证正确。
//
// ## 三条实测定下来的做法
//
// 1. **用 `drflac_open_file_with_metadata_w`（宽字符 + 元数据回调）**
//    旧实现自己写 read/seek/tell 回调，其中 `tell_proc` 用 `std::ftell`（Windows 上 32 位）
//    ⇒ >2 GB 的 FLAC 会定位失败；而 dr_flac **本身就带宽字符打开**（实测存在
//    `drflac_open_file_w` / `drflac_open_file_with_metadata_w`）。用官方接口 ⇒ 手写回调整个消失，
//    非 ASCII 路径与 64 位定位都不再是我们的问题。
//    元数据回调同时拿到 **STREAMINFO 的 MD5**（`drflac_streaminfo::md5[16]`）。
//
// 2. **用 `s32` 接口，不用 `f32`**
//    实测（2026-10-18，四个夹具）：dr_flac 的 `drflac_read_pcm_frames_s32` 对 16 位文件返回
//    `v16 << 16`、对 24 位文件返回 `v24 << 8` —— 即**已经左对齐到 32 位容器**，
//    与我们的"32 位容器 / 有效位左对齐"约定天然一致。
//    于是内部统一走 `dequantize_sample(v32, 32)`（= v32 / 2^31），与 WAV 路径**同一套缩放**：
//    16 位 WAV 是 v16/2^15，而 16 位 FLAC 的 v16<<16 再 /2^31 恰好也是 v16·2^-15 ⇒ 两条路径可位精确对照。
//    若改用 `f32`，则会多一次 dr_flac 内部的浮点归一化（不可逆、且无法校验 MD5）。
//
// 3. **`open()` 必须预检"打得开但读不出"**
//    实测：`fix_pcm32.flac`（32 位 FLAC，`flac -t` 通过、`flac -d` 能正确解出 5 帧）用 dr_flac
//    三种接口读都返回 **0 帧**，而且**没有任何错误信号** —— 直接播就会变成"静默 0 秒"。
//    所以这里打开后立刻试读 1 帧：`totalPCMFrameCount > 0` 却读出 0 ⇒ **明确失败**。
//    当前支持 16/24 位（含 32 容器 24 有效）；32 位 FLAC 属**已声明的限制**。
//
// 接口与 WavReader 保持一致的形状，便于上层统一处理。

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <hrp/channel_buffer.hpp>
#include <hrp/pcm_format.hpp>
#include <hrp/utf8_path.hpp>

// third_party 以 SYSTEM 方式包含，dr_flac.h 自身的警告会被抑制
#include <dr_flac.h>

namespace hrp::io {

// ★ "读完的帧数少于头里声明的帧数" ⇒ 损坏/截断（2026-10-26 审核 C4）★
//
// 为什么需要它：dr_flac 遇到**帧 CRC 不匹配**时会 `continue`/`goto next_iteration`
// （third_party/dr_flac.h 里三处），即"假装这一帧不存在"，**不会向上报错**。
// 于是中途坏一个字节的 FLAC：open 成功、读取正常结束、只是**少了若干帧**
// （审核实测：12,828,396 帧的文件少 4,096 帧 ≈ 92.9 ms），而调用方看不到任何错误。
//
// 判据只能建在"声明 vs 实得"上（dr_flac 不给我们 CRC 结论）：
//   声明帧数已知、且读完仍少于声明 ⇒ **明确报"可能损坏"**，不许当正常曲终。
[[nodiscard]] constexpr bool flac_stream_ended_short(std::size_t frames_read,
                                                     std::size_t frame_count,
                                                     bool frame_count_known) noexcept {
    return frame_count_known && frame_count > 0 && frames_read < frame_count;
}
struct FlacFormat {
    unsigned channels = 0;
    unsigned sample_rate = 0;
    unsigned bits_per_sample = 0;
    std::size_t frame_count = 0;  // STREAMINFO 里的总采样帧数
    bool frame_count_known = false;
    // STREAMINFO 里的 MD5（原始 PCM 字节流的摘要；全 0 = 文件没写）
    std::array<unsigned char, 16> md5{};
    bool md5_present = false;

    [[nodiscard]] bool valid() const noexcept { return channels > 0 && sample_rate > 0; }
};

class FlacReader {
public:
    FlacReader() = default;
    ~FlacReader() { close(); }
    FlacReader(const FlacReader&) = delete;
    FlacReader& operator=(const FlacReader&) = delete;

    [[nodiscard]] bool open(const std::string& path, std::string* error = nullptr) {
        close();
        auto fail = [&](const std::string& m) {
            if (error != nullptr) {
                *error = m;
            }
            close();
            return false;
        };
        const std::wstring wide = hrp::core::utf8_to_wide(path);
        if (wide.empty()) {
            return fail("路径为空：" + path);
        }
        flac_ = ::drflac_open_file_with_metadata_w(wide.c_str(), &FlacReader::on_metadata, this,
                                                  nullptr);
        if (flac_ == nullptr) {
            return fail("不是有效的 FLAC，或解码器无法打开：" + path);
        }
        format_.channels = flac_->channels;
        format_.sample_rate = flac_->sampleRate;
        format_.bits_per_sample = flac_->bitsPerSample;
        format_.frame_count = static_cast<std::size_t>(flac_->totalPCMFrameCount);
        format_.frame_count_known = flac_->totalPCMFrameCount > 0;

        // ★ 预检（见文件头第 3 条）：打得开但读不出，必须在打开时就失败
        std::int32_t probe[8] = {};
        const drflac_uint64 got = ::drflac_read_pcm_frames_s32(flac_, 1, probe);
        if (got == 0 && format_.frame_count > 0) {
            return fail("解码器打开了该 FLAC 但**读不出任何帧**（文件本身合法：`flac -t` 通过）。" +
                        std::to_string(format_.bits_per_sample) +
                        " 位 FLAC 是已知限制：实测 dr_flac 对 32 位 FLAC 会这样返回 0 帧且无错误信号。"
                        "当前支持 16/24 位 FLAC。");
        }
        if (!::drflac_seek_to_pcm_frame(flac_, 0)) {
            return fail("解码器无法回到起始帧：" + path);
        }
        frames_read_ = 0;
        return true;
    }

    void close() {
        if (flac_ != nullptr) {
            ::drflac_close(flac_);
            flac_ = nullptr;
        }
        format_ = FlacFormat{};
        frames_read_ = 0;
        interleaved_s32_.clear();
        interleaved_s32_.shrink_to_fit();
    }

    [[nodiscard]] bool is_open() const noexcept { return flac_ != nullptr; }
    // ★ 曲末帧数少于声明 ⇒ 可能损坏（2026-10-26 审核 C4）★ 由调用方决定怎么报
    [[nodiscard]] bool ended_short() const noexcept { return short_eof_; }

    [[nodiscard]] const FlacFormat& format() const noexcept { return format_; }

    // 交错 int32（**左对齐到 32 位容器**，见文件头第 2 条）。
    // 供 MD5 校验与需要原始整数的场合使用。返回实际读到的帧数。
    std::size_t read_frames_s32(std::int32_t* interleaved, std::size_t max_frames) {
        if (flac_ == nullptr || max_frames == 0 || format_.channels == 0) {
            return 0;
        }
        const drflac_uint64 got = ::drflac_read_pcm_frames_s32(
            flac_, static_cast<drflac_uint64>(max_frames), interleaved);
        const auto frames = static_cast<std::size_t>(got);
        frames_read_ += frames;
        // ★ 提前结束 = 损坏/截断（dr_flac 会静默跳过 CRC 坏帧）★ 2026-10-26 审核 C4
        if (flac_stream_ended_short(frames_read_, format_.frame_count, format_.frame_count_known) &&
            frames < max_frames) {
            short_eof_ = true;
        }
        return frames;
    }

    // 解出至多 max_frames 帧到平面 double [-1,1)（out 的通道数须 >= 源通道数）
    std::size_t read_frames(hrp::dsp::ChannelBuffer& out, std::size_t max_frames) {
        if (flac_ == nullptr || max_frames == 0) {
            return 0;
        }
        const unsigned src_ch = format_.channels;
        if (src_ch == 0 || out.channels() < src_ch) {
            return 0;
        }
        const std::size_t need = max_frames * static_cast<std::size_t>(src_ch);
        if (interleaved_s32_.size() < need) {
            interleaved_s32_.resize(need);
        }
        const std::size_t frames = read_frames_s32(interleaved_s32_.data(), max_frames);
        if (frames == 0) {
            out.set_frames(0);
            return 0;
        }
        // 与 WAV 路径**同一套缩放**：v32 / 2^31（见文件头第 2 条）
        for (std::size_t i = 0; i < frames; ++i) {
            for (unsigned c = 0; c < src_ch; ++c) {
                out.channel(c)[i] = hrp::io::dequantize_sample(
                    static_cast<std::int64_t>(interleaved_s32_[i * src_ch + c]), 32);
            }
        }
        for (unsigned c = src_ch; c < out.channels(); ++c) {
            double* dst = out.channel(c);
            for (std::size_t i = 0; i < frames; ++i) {
                dst[i] = 0.0;
            }
        }
        out.set_frames(frames);
        return frames;
    }

    [[nodiscard]] bool seek_frame(std::size_t frame) {
        if (flac_ == nullptr) {
            return false;
        }
        if (::drflac_seek_to_pcm_frame(flac_, static_cast<drflac_uint64>(frame)) == 0) {
            return false;
        }
        frames_read_ = frame;
        return true;
    }



private:
    // dr_flac 的元数据回调（C 函数指针，必须 static）。只关心 STREAMINFO 的 MD5。
    static void on_metadata(void* user, drflac_metadata* meta) {
        auto* self = static_cast<FlacReader*>(user);
        if (self == nullptr || meta == nullptr) {
            return;
        }
        if (meta->type == DRFLAC_METADATA_BLOCK_TYPE_STREAMINFO) {
            std::memcpy(self->format_.md5.data(), meta->data.streaminfo.md5, 16);
            self->format_.md5_present = true;
        }
    }

    drflac* flac_ = nullptr;
    FlacFormat format_{};
    std::size_t frames_read_ = 0;
    bool short_eof_ = false;   // 声明帧数没读满（损坏/截断）
    std::vector<std::int32_t> interleaved_s32_;
};

}  // namespace hrp::io
