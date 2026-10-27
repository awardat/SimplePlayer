#pragma once

// ============================================================================
// DSF → DoP 的整条数字链路（M4-U4 的集成：把 U1 的解析和 DoP 打包串起来）
// ============================================================================
// 输入：`.dsf`（LSB-first、按块交错）
// 输出：**交错 24 位小端** 的 DoP 帧（每帧 ch×3 字节），可以直接交给现有的 PCM 写路径
//       —— 这正是计划 §8.3 D-4② 说的"DoP 走现有 PCM 通路，难点在打包不在协商"。
//
// ## 这条链路上每一步都可能**静默出错**（不报错、不欠载、听感是噪声）⇒ 每一段都要有判据：
//   ① 按块交错 → 每通道连续        （U1 的判据）
//   ② LSB-first → MSB-first 位序反转 （U1/U4 的判据，D-1）
//   ③ 每帧 16 个 1 位样本 + 交替标记 （U4 的判据，Q-4）
//   ④ 末块不满（真样本就有）        （U1 的判据）
// ⇒ 端到端判据：**读 → 打包 → 解包 ⇒ 与原始流逐字节相同**（本文件配套的测试）
//
// ## 自报（不变量 3）
//   载体率（= DSD 率 / 16）、通道、总帧数、末块字节数、头/数据是否一致 —— 全部可打印。

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <hrp/channel_buffer.hpp>
#include <hrp/dop.hpp>
#include <hrp/dsf_reader.hpp>

namespace hrp::io {

class DsfDopStream {
  public:
    // 打开并校验"能不能做 DoP"：通道 ≥ 2、DSD 率/16 是标准 PCM 率（44.1k 族：176.4k/352.8k…）
    [[nodiscard]] bool open(const std::string& path, std::string* error = nullptr) {
        std::string err;
        if (!reader_.open(path, &err)) {
            if (error != nullptr) { *error = err; }
            return false;
        }
        const DsfFormat& f = reader_.format();
        if (f.channels < 2) {
            if (error != nullptr) { *error = "DoP 需要至少 2 声道（当前 " + std::to_string(f.channels) + "）"; }
            reader_.close();
            return false;
        }
        if (f.dsd_multiple_of_44k1() == 0) {
            if (error != nullptr) {
                *error = "DoP 的载体必须是整数分频（当前 DSD 率 " + std::to_string(f.dsd_rate) +
                         " 不是 44.1k 的整数倍）";
            }
            reader_.close();
            return false;
        }
        carrier_rate_ = f.dsd_rate / static_cast<unsigned>(kDopBitsPerFrame);
        // 载体必须是"像样的 PCM 率"：至少 44.1k，且能被 44.1k 整除（DoP 的常见载体：176.4k / 352.8k / 705.6k）
        if (carrier_rate_ < 44100u || carrier_rate_ % 44100u != 0u) {
            if (error != nullptr) {
                *error = "DoP 载体率不合法：" + std::to_string(carrier_rate_) + " Hz";
            }
            reader_.close();
            return false;
        }
        total_frames_ = f.data_samples / static_cast<std::uint64_t>(kDopBitsPerFrame);
        // ★ 尾部不足一个 DoP 帧的位会被丢弃 —— 必须**自报**（2026-10-26 审核 C9）★
        //   以前直接整除，丢了也不说：用户只会觉得"结尾短了一点点"，没有任何线索。
        dropped_bits_ = f.data_samples % static_cast<std::uint64_t>(kDopBitsPerFrame);
        if (dropped_bits_ != 0) { short_ = true; }
        raw_.assign(static_cast<std::size_t>(f.channels) * kChunkBytes, 0);
        bits_.assign(static_cast<std::size_t>(f.channels) * kChunkBytes, 0);
        words_.assign(static_cast<std::size_t>(f.channels) * kChunkFrames * 3u, 0);
        frames_read_ = 0;
        return true;
    }

    [[nodiscard]] bool is_open() const noexcept { return reader_.is_open(); }
    void close() { reader_.close(); }
    [[nodiscard]] const DsfFormat& format() const noexcept { return reader_.format(); }
    [[nodiscard]] unsigned channels() const noexcept { return reader_.format().channels; }
    // DoP 载体率（= DSD 率 / 16）
    [[nodiscard]] unsigned carrier_rate() const noexcept { return carrier_rate_; }
    // ★ 尾部残余自报（审核 C9）★
    [[nodiscard]] std::uint64_t dropped_bits() const noexcept { return dropped_bits_; }
    [[nodiscard]] bool ended_short() const noexcept { return short_; }

    [[nodiscard]] std::uint64_t total_frames() const noexcept { return total_frames_; }
    // ★ 无缝拼接用的**标记相位**（2026-10-26）★
    //   DoP 规范要求标记逐帧严格交替（0x05/0xFA）。拼下一首时如果相位从 0 重来，
    //   边界两侧可能连着两个 0x05 ⇒ 接收端掉出 DoP 锁（出噪声）。
    //   所以"下一首"必须**接着上一首的相位**开始（相位只需奇偶，取模 2）。
    [[nodiscard]] std::uint64_t marker_phase() const noexcept { return phase_ % 2u; }
    // ★ 拼下一首时该从哪个相位开始（2026-10-27 修）★
    //   标记是在**打包进缓冲时**就写死的，所以这条流"输出完"时的相位 = 全部读完时的相位。
    //   预读会提前读，因此 attach 时不能用"当前 phase"，必须用 **phase + 剩余帧数**（取奇偶）。
    //   实测症状：按当前 phase 接 ⇒ 边界两侧标记可能相同 ⇒ 接收端掉出 DoP 锁 ⇒ 只剩噼啪声。
    [[nodiscard]] std::uint64_t marker_phase_at_end() const noexcept {
        const std::uint64_t left = (total_frames_ > frames_read_) ? (total_frames_ - frames_read_) : 0;
        return (phase_ + left) % 2u;
    }
    void set_marker_phase(std::uint64_t phase) noexcept { phase_ = phase % 2u; }
    [[nodiscard]] std::uint64_t frames_read() const noexcept { return frames_read_; }
    [[nodiscard]] bool at_end() const noexcept { return frames_read_ >= total_frames_; }

    // 读 frames 个 DoP 帧，写到 dst：**交错 24 位小端**（每帧 ch×3 字节，通道 0 在前）。
    // 返回实际写出的帧数（尾部可能少于请求；0 = 到末尾）。
    std::size_t read(std::uint8_t* dst, std::size_t frames) {
        if (dst == nullptr || frames == 0 || !reader_.is_open()) { return 0; }
        if (frames_read_ >= total_frames_) { return 0; }
        const std::size_t ch = reader_.format().channels;
        const std::size_t want = static_cast<std::size_t>(
            (static_cast<std::uint64_t>(frames) < (total_frames_ - frames_read_))
                ? frames : (total_frames_ - frames_read_));
        std::size_t done = 0;
        while (done < want) {
            const std::size_t n = std::min(kChunkFrames, want - done);
            // ① 读 n*2 字节/通道（末块不满时 DsfReader 会少给 ⇒ 按实际读到的处理）
            const std::size_t got = reader_.read(raw_.data(), n * 2u);
            const std::size_t got_frames = got / 2u;
            if ((got % 2u) != 0) { short_ = true; }   // 奇数字节：多出的那 1 字节不是完整 DoP 帧
            if (got_frames == 0) { break; }
            // ② 位序反转（DSF 的 LSB-first → DoP 的 MSB-first）
            // ★ 步长必须是**本次实读的字节数 got**，不是固定的 kChunkBytes ★
            //   （DsfReader::read 的布局是 [ch0: got 字节][ch1: got 字节]…；用固定步长会让通道 1 读到未初始化区）
            for (std::size_t c = 0; c < ch; ++c) {
                dsf_reverse_bits(raw_.data() + c * got, got);
            }
            // ③ 打包（每通道连续视角）
            std::vector<const std::uint8_t*> in(ch);
            std::vector<std::uint8_t*> out(ch);
            for (std::size_t c = 0; c < ch; ++c) {
                in[c] = raw_.data() + c * got;                 // 同上：步长 = got
                out[c] = words_.data() + c * kChunkFrames * 3u;
            }
            const std::size_t packed = dop_pack_at(in.data(), got, got_frames,
                                                   static_cast<unsigned>(ch), out.data(),
                                                   static_cast<std::size_t>(phase_ + done));
            // ④ 交错写出
            for (std::size_t f = 0; f < packed; ++f) {
                for (std::size_t c = 0; c < ch; ++c) {
                    const std::uint8_t* w = out[c] + f * 3u;
                    std::uint8_t* d = dst + (done + f) * ch * 3u + c * 3u;
                    d[0] = w[0];
                    d[1] = w[1];
                    d[2] = w[2];
                }
            }
            done += packed;
            if (packed < got_frames) { break; }
        }
        frames_read_ += done;
        phase_ += done;
        return done;
    }

    // ★ 合法的 DoP 空帧（2026-10-21）★ 预填与收尾排空用。
    //   载荷 = DSD 静音图案 0x6969；标记**接着同一条流的相位**继续交替
    //   （裸 0 是非法 DoP：没有标记，接收端会掉出 DoP 锁 ⇒ 退回 PCM 解 ⇒ 噪声）。
    //   `out` 是 planar double（值 = 24 位字 / 2^23，量化器对它精确往返）。
    void idle(hrp::dsp::ChannelBuffer& out, std::size_t frames) {
        const unsigned ch = out.channels();
        for (std::size_t f = 0; f < frames; ++f) {
            const std::uint32_t marker =
                static_cast<std::uint32_t>(dop_marker_for(static_cast<std::size_t>(phase_ + f)));
            const std::uint32_t word = (static_cast<std::uint32_t>(marker) << 16) | 0x6969u;
            const double v = static_cast<double>(word) / 8388608.0;   // 2^23
            for (unsigned c = 0; c < ch; ++c) { out.channel(c)[f] = v; }
        }
        phase_ += frames;
    }

    // 自报（不变量 3 的 DSD 版）：一行说明，含载体率与几何
    [[nodiscard]] std::string note() const {
        const DsfFormat& f = reader_.format();
        std::string s = "DSF " + std::to_string(f.dsd_rate) + " Hz / " + std::to_string(f.channels) +
                        " ch / 1 bit；DoP 载体 " + std::to_string(carrier_rate_) + " Hz / 24 位" +
                        "（16 个 1 位样本/帧，标记 0x05/0xFA 交替）";
        if (!f.sample_count_matches) {
            s += "；★ 头里的样本数与数据不一致（数据 " + std::to_string(f.data_samples) +
                 " / 头 " + std::to_string(f.sample_count) + "）⇒ 以数据为准";
        }
        if (f.leftover_bytes != 0 || f.partial_bytes != 0) {
            s += "；末块 " + std::to_string(f.partial_bytes) + " 字节/通道";
        }
        return s;
    }

  private:
    static constexpr std::size_t kChunkFrames = 4096;                          // 每次处理 4096 帧
    static constexpr std::size_t kChunkBytes = kChunkFrames * 2u;              // 每帧 2 字节/通道

    DsfReader reader_;
    unsigned carrier_rate_ = 0;
    std::uint64_t total_frames_ = 0;
    std::uint64_t dropped_bits_ = 0;   // 尾部不足一个 DoP 帧的位数（审核 C9）
    bool short_ = false;               // 尾部有残余（奇数字节或不足一帧）
    std::uint64_t frames_read_ = 0;
    // ★ 整条流的帧相位（2026-10-21）★ 标记必须**连续交替**：预填的空帧、数据、收尾排空
    //   共用这一个计数。原来每次 dop_pack 都从 0 起算 ⇒ 只要某次帧数是奇数就会连着两个 0x05。
    std::uint64_t phase_ = 0;
    std::vector<std::uint8_t> raw_;
    std::vector<std::uint8_t> bits_;
    std::vector<std::uint8_t> words_;
};

}  // namespace hrp::io
