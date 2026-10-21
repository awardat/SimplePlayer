// 播放源（M5 第 2 片：从 tools/player/main.cpp 抽出来，CLI 与 GUI 共用）
//
// 这一层回答一个问题：**"下一块音频从哪来"**。它不碰设备、不碰 DSP、不知道 ASIO/WASAPI。
//
// ★ 两段式（M1-f 的纪律，别退回去）★
//   take()   —— **只做内存拷贝**，可以在实时路径（驱动的 fill 回调）里调用；
//   top_up() —— 才做文件 I/O 与解码，只能在安全点（tick，submit 之后）调用。
//   合成一个函数是对 M1-f 的回归：磁盘抖动与大文件解码会发生在"设备正等数据"的那一刻。
//
// 支持的格式：WAV / FLAC / DSF（DSF 以 **DoP** 的形式呈现：rate() 是**载体率**、bits() = 24）。
// DSF 还额外提供 `idle_frames()` —— **合法的 DoP 空帧**（标记继续交替、载荷 0x6969），
// 供 prefill / drain / 暂停使用（见 docs/DoP规范-v1.1.md：缺 1 个标记 DAC 就掉回 PCM）。

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include <hrp/channel_buffer.hpp>
#include <hrp/dsf_dop_reader.hpp>
#include <hrp/flac_reader.hpp>
#include <hrp/utf8_path.hpp>
#include <hrp/wav_reader.hpp>

namespace hrp::player {

// 一个已打开的媒体文件（按魔数选择解码器）
class Reader {
  public:
    [[nodiscard]] bool open(const std::string& path, std::string* error) {
        std::FILE* probe = hrp::core::open_utf8_read(path);
        if (probe == nullptr) {
            if (error != nullptr) { *error = "打不开：" + path; }
            return false;
        }
        unsigned char magic[4] = {};
        const std::size_t got = std::fread(magic, 1, 4, probe);
        std::fclose(probe);
        if (got == 4 && std::memcmp(magic, "fLaC", 4) == 0) {
            kind_ = "FLAC";
            if (!flac_.open(path, error)) { return false; }
            const hrp::io::FlacFormat& f = flac_.format();
            channels_ = f.channels;
            rate_ = f.sample_rate;
            bits_ = f.bits_per_sample;
            frame_count_ = f.frame_count;
            frame_count_known_ = f.frame_count_known;
            return true;
        }
        // ★ M4：.dsf ⇒ DoP（DoP 的字就是 24 位 PCM，走现有输出路径 ✓）★
        if (got == 4 && std::memcmp(magic, "DSD ", 4) == 0) {
            kind_ = "DSF/DoP";
            if (!dop_.open(path, error)) { return false; }
            channels_ = dop_.channels();
            rate_ = dop_.rate();          // ★ 载体率（DSD64 ⇒ 176400），不是 DSD 率
            bits_ = dop_.bits();          // ★ 24 位（DoP 字宽）
            frame_count_ = dop_.frame_count();
            frame_count_known_ = true;
            return true;
        }
        if (got == 4 && std::memcmp(magic, "RIFF", 4) == 0) {
            kind_ = "WAV";
            if (!wav_.open(path, error)) { return false; }
            const hrp::io::WavFormat& f = wav_.format();
            channels_ = f.channels;
            rate_ = f.sample_rate;
            bits_ = f.bits_per_sample;
            frame_count_ = f.frame_count;
            frame_count_known_ = f.frame_count_known;
            return true;
        }
        if (error != nullptr) { *error = "只支持 WAV（RIFF）/ FLAC（fLaC）/ DSF（DSD ）：" + path; }
        return false;
    }

    [[nodiscard]] const std::string& kind() const noexcept { return kind_; }
    [[nodiscard]] unsigned channels() const noexcept { return channels_; }
    [[nodiscard]] unsigned rate() const noexcept { return rate_; }
    [[nodiscard]] unsigned bits() const noexcept { return bits_; }
    [[nodiscard]] std::size_t frame_count() const noexcept { return frame_count_; }
    [[nodiscard]] bool frame_count_known() const noexcept { return frame_count_known_; }
    [[nodiscard]] bool is_dsd() const noexcept { return kind_ == "DSF/DoP"; }

    std::size_t read_frames(hrp::dsp::ChannelBuffer& out, std::size_t max_frames) {
        if (kind_ == "DSF/DoP") { return dop_.read_frames(out, max_frames); }
        if (kind_ == "FLAC") { return flac_.read_frames(out, max_frames); }
        return wav_.read_frames(out, max_frames);
    }

    // ★ 合法的 DoP 空帧 ★ 只有 DSF/DoP 有；其它格式返回 0（调用方不该用它）
    std::size_t idle_frames(hrp::dsp::ChannelBuffer& out, std::size_t frames) {
        if (kind_ != "DSF/DoP") { return 0; }
        dop_.idle(out, frames);
        return frames;
    }

  private:
    std::string kind_;
    hrp::io::WavReader wav_;
    hrp::io::FlacReader flac_;
    hrp::io::DsfDopReader dop_;
    unsigned channels_ = 0;
    unsigned rate_ = 0;
    unsigned bits_ = 0;
    std::size_t frame_count_ = 0;
    bool frame_count_known_ = false;
};

// ---------------------------------------------------------------------------
// 两段式源：take() 只拷贝（实时安全）；top_up()/prefetch() 才做 I/O。
// ---------------------------------------------------------------------------
class Source {
  public:
    [[nodiscard]] bool open(const std::string& path, std::string* error) {
        return reader_.open(path, error);
    }
    [[nodiscard]] const std::string& kind() const noexcept { return reader_.kind(); }
    [[nodiscard]] unsigned channels() const noexcept { return reader_.channels(); }
    [[nodiscard]] unsigned rate() const noexcept { return reader_.rate(); }
    [[nodiscard]] unsigned bits() const noexcept { return reader_.bits(); }
    [[nodiscard]] std::size_t frame_count() const noexcept { return reader_.frame_count(); }
    [[nodiscard]] bool frame_count_known() const noexcept { return reader_.frame_count_known(); }
    [[nodiscard]] bool is_dsd() const noexcept { return reader_.is_dsd(); }

    // 分配预读块（帧数须不小于实时路径单次取用的量）
    void set_block_frames(std::size_t n) {
        block_frames_ = (n == 0) ? 1 : n;
        front_ = hrp::dsp::ChannelBuffer(reader_.channels(), block_frames_);
        front_frames_ = 0;
        front_pos_ = 0;
        eof_ = false;
    }

    // I/O：装好第一块（播放开始前调用）
    void prefetch() {
        if (front_pos_ < front_frames_ || eof_) { return; }
        const std::size_t got = reader_.read_frames(front_, block_frames_);
        if (got == 0) {
            eof_ = true;
            front_frames_ = 0;
            front_pos_ = 0;
            return;
        }
        front_frames_ = got;
        front_pos_ = 0;
    }

    // I/O：当前块读完才装下一块（安全点调用）
    void top_up() { prefetch(); }

    // 只拷贝：返回实际交出的帧数（0 = 当前块已空或已到末尾）
    std::size_t take(hrp::dsp::ChannelBuffer& out, std::size_t frames) {
        if (front_pos_ >= front_frames_ || frames == 0) { return 0; }
        const std::size_t avail = front_frames_ - front_pos_;
        const std::size_t n = std::min(frames, avail);
        for (unsigned ch = 0; ch < reader_.channels(); ++ch) {
            std::memcpy(out.channel(ch), front_.channel(ch) + front_pos_, n * sizeof(double));
        }
        front_pos_ += n;
        produced_ += n;
        return n;
    }

    [[nodiscard]] bool at_end() const noexcept { return eof_ && front_pos_ >= front_frames_; }
    [[nodiscard]] std::uint64_t produced() const noexcept { return produced_; }
    [[nodiscard]] std::size_t starvation() const noexcept { return starvation_; }
    void note_starvation() noexcept { ++starvation_; }

    // ★ DoP 空帧 ★ 直通给 reader_；非 DSF 返回 0
    std::size_t idle_frames(hrp::dsp::ChannelBuffer& out, std::size_t frames) {
        return reader_.idle_frames(out, frames);
    }

  private:
    Reader reader_;
    hrp::dsp::ChannelBuffer front_;
    std::size_t block_frames_ = 0;
    std::size_t front_frames_ = 0;
    std::size_t front_pos_ = 0;
    bool eof_ = false;
    std::uint64_t produced_ = 0;
    std::size_t starvation_ = 0;
};

}  // namespace hrp::player
