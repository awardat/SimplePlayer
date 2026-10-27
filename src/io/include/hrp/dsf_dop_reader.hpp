#pragma once

// ============================================================================
// DoP 播放源（M4-U4 的播放侧接入）—— 与 WavReader/FlacReader **同接口**
// ============================================================================
// ## 为什么可以复用现有输出路径
// DoP 的一条帧就是"**24 位 PCM 字**"（16 位 DSD 载荷 + 8 位标记）⇒ 它天然是"24 位 PCM 音频"。
// 而本项目的输出路径是 `double planar → 量化到 24 位`，且**量化器对 24 位整数是精确往返的**
// （这正是 WAV 写出去读回来逐字节相同的原因）⇒
//   把 DoP 的字解成 `v / 2^23` 的 double，送进现有路径，写出去的字节**仍然是原来那些字** ✓✓。
// ⇒ **不需要新的输出 API**，只需要一个"长得像 reader 的 DoP 源"。
//
// ## 两条必须守住的纪律
//   ① **DoP 流绝不能被 SRC 重采样**（它不是音频，是装成 PCM 的 1 位流）⇒ 调用方必须强制 `--src off`；
//      本类在 `note()` 里明说，播放器侧要**拒绝**任何非 off 的 SRC 请求。
//   ② `rate()` = **载体率**（DSD/16，DSD64 ⇒ 176,400），`bits()` = **24**；不是 DSD 率、不是 1 位。
//
// ## 判据（tests/test_dsf_dop_reader.cpp）
//   · 解码后再量化 ⇒ 与 DsfDopStream 写出的 DoP 字**逐字节相同**（含负数 ✓）
//   · 载体率/位深/帧数正确；末块不满也能收尾
//   · DoP 的标记由 DsfDopStream 保证（U4 的判据），本层只管"字 → double → 字"的往返

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <hrp/channel_buffer.hpp>
#include <hrp/dop_stream.hpp>
#include <hrp/dsf_reader.hpp>

namespace hrp::io {

class DsfDopReader {
  public:
    [[nodiscard]] bool open(const std::string& path, std::string* error = nullptr) {
        if (!stream_.open(path, error)) { return false; }
        frames_left_ = stream_.total_frames();
        return true;
    }

    [[nodiscard]] const std::string& kind() const noexcept { return kind_; }
    [[nodiscard]] unsigned channels() const noexcept { return stream_.channels(); }
    // ★ 载体率（不是 DSD 率）★
    [[nodiscard]] unsigned rate() const noexcept { return stream_.carrier_rate(); }
    // ★ 尾部残余（2026-10-26 审核 C9）★ 不足一个 DoP 帧的位会被丢弃，必须能自报
    [[nodiscard]] bool ended_short() const noexcept { return stream_.ended_short(); }
    [[nodiscard]] std::uint64_t dropped_bits() const noexcept { return stream_.dropped_bits(); }
    // ★ 无缝拼接的标记相位（2026-10-26）★ 下一首必须接着上一首的奇偶，否则边界会连出两个 0x05
    [[nodiscard]] std::uint64_t marker_phase() const noexcept { return stream_.marker_phase(); }
    [[nodiscard]] std::uint64_t marker_phase_at_end() const noexcept { return stream_.marker_phase_at_end(); }
    void set_marker_phase(std::uint64_t phase) noexcept { stream_.set_marker_phase(phase); }
    // ★ 24 位（DoP 的字宽）★
    [[nodiscard]] unsigned bits() const noexcept { return 24u; }
    [[nodiscard]] std::size_t frame_count() const noexcept {
        return static_cast<std::size_t>(stream_.total_frames());
    }
    [[nodiscard]] bool frame_count_known() const noexcept { return true; }
    [[nodiscard]] std::uint64_t total_frames() const noexcept { return stream_.total_frames(); }
    [[nodiscard]] std::uint64_t frames_read() const noexcept { return read_; }
    [[nodiscard]] const DsfFormat& format() const noexcept { return stream_.format(); }

    // 自报（不变量 3）：明说"DoP 流不能被重采样"
    [[nodiscard]] std::string note() const {
        return stream_.note() + "；★ 这是 DoP 流（装成 PCM 的 1 位流）⇒ **不得重采样**（必须 --src off）";
    }

    // ★ 合法的 DoP 空帧（2026-10-21）★ 预填/收尾排空用；标记接着同一条流继续交替。
    //   输出路径把它量化成 24 位 —— 与 DoP 字同一条路，不会混进别的格式。
    void idle(hrp::dsp::ChannelBuffer& out, std::size_t frames) {
        out.set_frames(frames);
        stream_.idle(out, frames);
    }

    // 读 frames 帧到 out（planar double，值 = 24 位字 / 2^23，**精确可逆**）
    std::size_t read_frames(hrp::dsp::ChannelBuffer& out, std::size_t frames) {
        const unsigned ch = channels();
        if (ch == 0 || frames == 0) { return 0; }
        buf_.resize(frames * ch * 3u);
        const std::size_t got = stream_.read(buf_.data(), frames);
        if (got == 0) { return 0; }
        out.set_frames(got);
        for (unsigned c = 0; c < ch; ++c) {
            double* dst = out.channel(c);
            for (std::size_t f = 0; f < got; ++f) {
                const std::uint8_t* w = buf_.data() + (f * ch + c) * 3u;
                // 小端 24 位 → int32（符号扩展）
                const std::int32_t v = static_cast<std::int32_t>(
                    (static_cast<std::uint32_t>(w[0]) |
                     (static_cast<std::uint32_t>(w[1]) << 8) |
                     (static_cast<std::uint32_t>(w[2]) << 16)));
                const std::int32_t s = (v & 0x800000) ? (v | static_cast<std::int32_t>(0xFF000000u)) : v;
                dst[f] = static_cast<double>(s) / 8388608.0;   // 2^23
            }
        }
        read_ += got;
        frames_left_ -= got;
        return got;
    }

  private:
    DsfDopStream stream_;
    std::string kind_ = "DSF/DoP";
    std::uint64_t frames_left_ = 0;
    std::uint64_t read_ = 0;
    std::vector<std::uint8_t> buf_;
};

}  // namespace hrp::io
