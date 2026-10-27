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
#include <memory>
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
    // ★ 源提前结束（声明帧数没读完 ⇒ 可能损坏）★ 2026-10-26 审核 C4
    //   目前只有 FLAC 能判（dr_flac 会静默跳过 CRC 坏帧，不给错误信号）。
    [[nodiscard]] bool ended_short() const noexcept {
        if (kind_ == "FLAC") { return flac_.ended_short(); }
        if (kind_ == "DSF/DoP") { return dop_.ended_short(); }   // 尾部残余（审核 C9）
        return false;
    }
    // DoP 尾部残余（审核 C9）：不足一个 DoP 帧的位数
    [[nodiscard]] std::uint64_t dop_dropped_bits() const noexcept {
        return kind_ == "DSF/DoP" ? dop_.dropped_bits() : 0;
    }
    // ★ DoP 标记相位（无缝拼接用；非 DoP 恒 0）★
    // ★ 这一首**读完时**的相位（拼下一首必须用它：预读会提前读，当前相位不等于结束相位）★
    [[nodiscard]] std::uint64_t dop_marker_phase_at_end() const noexcept {
        return kind_ == "DSF/DoP" ? dop_.marker_phase_at_end() : 0;
    }
    [[nodiscard]] std::uint64_t dop_marker_phase() const noexcept {
        return kind_ == "DSF/DoP" ? dop_.marker_phase() : 0;
    }
    void set_dop_marker_phase(std::uint64_t phase) noexcept {
        if (kind_ == "DSF/DoP") { dop_.set_marker_phase(phase); }
    }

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
        auto r = std::make_unique<Reader>();
        const bool ok = r->open(path, error);
        if (!ok) { return false; }
        reader_ = std::move(r);
        path_ = path;
        return true;
    }
    [[nodiscard]] const std::string& path() const noexcept { return path_; }

    // ---- 无缝播放（2026-10-26 用户口径）----
    // 把"下一曲"挂到当前源上：当前曲读到尽头时，`top_up()` **在同一次调用里**接上它，
    // `take()` 于是跨曲边界连续交样 —— 音频线程看到的始终是**一个连续的源**，
    // 不需要 stop/start，也不需要重开设备。
    //
    // 为什么必须在库层做：界面上"切下一曲"是显示逻辑，可以晚一个块；但音频一旦断，
    // 就是听得见的缝。缝只能消在"取数"这一层。
    //
    // 约束（硬性）：**采样率 / 声道 / 位深 / 是否 DSD 必须完全一致**。
    // 独占模式的格式是锁死的，格式一变就必须重开设备 ⇒ 那种情况调用方要**明确说出来**，
    // 库层不偷偷降级、也不假装无缝。
    // ★ 注意（2026-10-27）：产品里**已不再调用**这个能力 ★
    //   无缝播放（预读下一曲 + 跨边界拼接）已按用户口径移除 —— 实测收益（消除一块以内的间隙）
    //   抵不过代价（DoP 噼啪、ASIO 间隔变差、以及"边界短块"带来的额外复杂度）。
    //   代码与判据保留：它被测例覆盖着，删掉它要动 take() 的热路径，风险大于收益；
    //   若将来重启，先补"转储与释放重开路径逐字节一致"这条判据。
    [[nodiscard]] bool attach_next(std::unique_ptr<Source> next, std::string* error) {
        if (next == nullptr) {
            if (error != nullptr) { *error = "下一曲为空"; }
            return false;
        }
        if (next->channels() != channels() || next->rate() != rate() ||
            next->bits() != bits() || next->is_dsd() != is_dsd()) {
            if (error != nullptr) {
                *error = "格式不一致（当前 " + std::to_string(rate()) + "Hz/" +
                         std::to_string(channels()) + "ch/" + std::to_string(bits()) + "位" +
                         (is_dsd() ? "/DSD" : "") + "，下一曲 " + std::to_string(next->rate()) +
                         "Hz/" + std::to_string(next->channels()) + "ch/" +
                         std::to_string(next->bits()) + "位" + (next->is_dsd() ? "/DSD" : "") +
                         "）⇒ 不能无缝，必须重开设备";
            }
            return false;
        }
        next->set_block_frames(block_frames_);
        // ★ DoP 拼接：标记相位必须**接着上一首**（2026-10-26）★
        //   DoP 规范要求 0x05/0xFA 严格交替；若下一首从相位 0 重来，
        //   边界两侧可能连着两个相同标记 ⇒ 接收端掉出 DoP 锁（出噪声）。
        if (is_dsd()) { next->set_dop_phase(reader_->dop_marker_phase_at_end()); }
        next->prefetch();
        next_ = std::move(next);
        return true;
    }
    [[nodiscard]] bool has_next() const noexcept { return next_ != nullptr; }
    // 越过曲边界的次数：界面据此把"当前曲"切到下一首（audio 已经过去了，显示可以晚一点）
    [[nodiscard]] unsigned boundary_switches() const noexcept { return boundary_switches_; }
    [[nodiscard]] const std::string& kind() const noexcept { return reader_->kind(); }
    [[nodiscard]] unsigned channels() const noexcept { return reader_->channels(); }
    [[nodiscard]] unsigned rate() const noexcept { return reader_->rate(); }
    [[nodiscard]] unsigned bits() const noexcept { return reader_->bits(); }
    [[nodiscard]] std::size_t frame_count() const noexcept { return reader_->frame_count(); }
    [[nodiscard]] bool frame_count_known() const noexcept { return reader_->frame_count_known(); }
    [[nodiscard]] bool is_dsd() const noexcept { return reader_->is_dsd(); }
    // ★ 曲末"少读了帧" ⇒ 可能损坏（FLAC 特有；其它格式暂无对应判据，明确说 false）★
    [[nodiscard]] bool ended_short() const noexcept { return reader_->ended_short(); }
    [[nodiscard]] std::uint64_t dop_dropped_bits() const noexcept { return reader_->dop_dropped_bits(); }
    void set_dop_phase(std::uint64_t phase) noexcept { reader_->set_dop_marker_phase(phase); }
    [[nodiscard]] std::uint64_t dop_phase() const noexcept { return reader_->dop_marker_phase(); }

    // 分配预读块（帧数须不小于实时路径单次取用的量）
    void set_block_frames(std::size_t n) {
        block_frames_ = (n == 0) ? 1 : n;
        front_ = hrp::dsp::ChannelBuffer(reader_->channels(), block_frames_);
        front_frames_ = 0;
        front_pos_ = 0;
        eof_ = false;
    }

    // I/O：装好第一块（播放开始前调用）
    void prefetch() {
        if (front_pos_ < front_frames_ || eof_) { return; }
        const std::size_t got = reader_->read_frames(front_, block_frames_);
        if (got == 0) {
            eof_ = true;
            front_frames_ = 0;
            front_pos_ = 0;
            // ★ 无缝的关键一步 ★：当前曲读到尽头 ⇒ **在同一次 top_up 里**接上下一曲。
            //   如果等到下一次 take() 再切，中间会漏掉一个块（听起来就是一跳）。
            adopt_next_if_any();
            return;
        }
        front_frames_ = got;
        front_pos_ = 0;
    }

    // I/O：当前块读完才装下一块（安全点调用）
    void top_up() { prefetch(); }

    // 只拷贝：返回实际交出的帧数（0 = 当前块已空或已到末尾）
    // ★ 跨曲连续：当前块用完后**不返回 0**，而是接着从已接上的下一曲取（同一次调用内拼满）★
    //   仍然**不做 I/O**：块用完但还没到末尾时，返回已拿到的帧数，由调用方 top_up() 取下一块。
    std::size_t take(hrp::dsp::ChannelBuffer& out, std::size_t frames) {
        std::size_t done = 0;
        while (done < frames) {
            if (front_pos_ < front_frames_) {
                const std::size_t avail = front_frames_ - front_pos_;
                const std::size_t n = std::min(frames - done, avail);
                for (unsigned ch = 0; ch < reader_->channels(); ++ch) {
                    std::memcpy(out.channel(ch) + done, front_.channel(ch) + front_pos_,
                                n * sizeof(double));
                }
                front_pos_ += n;
                produced_ += n;
                done += n;
                continue;
            }
            if (eof_) {
                // 走到这里说明 adopt 已经在 prefetch 里做过了（或者下一曲也是空的）
                if (next_ != nullptr) { adopt_next_if_any(); continue; }
                break;
            }
            break;   // 当前块空但要等 top_up()（实时路径不做 I/O）
        }
        return done;
    }

    [[nodiscard]] bool at_end() const noexcept {
        return eof_ && front_pos_ >= front_frames_;
    }
    [[nodiscard]] std::uint64_t produced() const noexcept { return produced_; }
    [[nodiscard]] std::size_t starvation() const noexcept { return starvation_; }
    void note_starvation() noexcept { ++starvation_; }

    // ★ DoP 空帧 ★ 直通给 reader_；非 DSF 返回 0
    std::size_t idle_frames(hrp::dsp::ChannelBuffer& out, std::size_t frames) {
        return reader_->idle_frames(out, frames);
    }

  private:
    // 把 next_ 的整个状态搬进来（当前曲 = 下一曲），并清空 next_
    void adopt_next_if_any() {
        if (next_ == nullptr) { return; }
        Source* n = next_.get();
        reader_ = std::move(n->reader_);
        front_ = std::move(n->front_);
        block_frames_ = n->block_frames_;
        front_frames_ = n->front_frames_;
        front_pos_ = n->front_pos_;
        eof_ = n->eof_;
        path_ = n->path_;
        next_.reset();
        ++boundary_switches_;
        // 新曲的块如果还没装（空文件/已读完），这里补一次（仍在 I/O 上下文里）
        if (front_pos_ >= front_frames_ && !eof_) { prefetch(); }
    }

    std::unique_ptr<Reader> reader_;   // unique_ptr：无缝播放时整块搬走（Reader 持有 FILE*，不可拷贝）
    hrp::dsp::ChannelBuffer front_;
    std::size_t block_frames_ = 0;
    std::size_t front_frames_ = 0;
    std::size_t front_pos_ = 0;
    bool eof_ = false;
    std::uint64_t produced_ = 0;
    std::size_t starvation_ = 0;
    std::string path_;
    std::unique_ptr<Source> next_;        // 已预读的下一曲（格式必须一致）
    unsigned boundary_switches_ = 0;
};

}  // namespace hrp::player
