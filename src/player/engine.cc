// Engine 的实现 —— 把顺序写死在这里（见 engine.hpp 文件头的四条理由）

#include <chrono>
#include <cstdlib>
#include <hrp/engine.hpp>

namespace hrp::player {

bool Engine::prepare(std::size_t block_frames, std::string* error) {
    if (src_.channels() == 0) {
        if (error != nullptr) { *error = "源没有打开（channels == 0）"; }
        return false;
    }
    // ★ 先开设备，再定块长 ★
    //   WASAPI 独占要求"块帧数 = 设备周期的整数倍"，只有 open 之后才知道设备周期；
    //   先按调用方给的块长去提交会直接失败（实测 96000 Hz / block=1920 ⇒ 第一块就失败）。
    // ★ SRC：在**开设备之前**建好，并按目标率打开 ★
    //   真旁通判据：target == 0 或 target == 源率 ⇒ 不建 SrcStream、不卷积、不延迟。
    if (src_target_rate_ != 0 && src_target_rate_ != src_.rate()) {
        auto stream = std::make_unique<hrp::dsp::SrcStream>();
        hrp::dsp::ResamplerConfig cfg;
        cfg.in_rate = static_cast<double>(src_.rate());
        cfg.out_rate = static_cast<double>(src_target_rate_);
        cfg.taps_per_phase = src_taps_;
        cfg.attenuation_db = 160.0;
        cfg.phases = 0;
        if (!stream->prepare(cfg, src_.channels(), 16384, error)) { return false; }
        src_stream_ = std::move(stream);
        out_rate_ = src_target_rate_;
    }
    if (!sink_.open(src_.channels(), out_rate_ != 0 ? out_rate_ : src_.rate(), error)) { return false; }
    const std::size_t preferred = sink_.preferred_block();
    if (preferred > 0) {
        block_ = preferred;                       // 设备说了算
    } else if (block_frames > 0) {
        block_ = block_frames;
    } else {
        block_ = 1024;
    }
    buf_ = hrp::dsp::ChannelBuffer(src_.channels(), block_);
    fill_ = hrp::dsp::ChannelBuffer(src_.channels(), block_);
    pending_frames_ = 0;
    // 两段式：预读第一块（I/O 在这里发生，不在 tick 的拷贝里）
    src_.set_block_frames(block_);
    src_.prefetch();
    open_ = true;
    transport_.set_loaded(true);
    transport_.set_total_frames(static_cast<std::uint64_t>(src_.frame_count()));
    return true;
}

bool Engine::prepare_reuse(std::string* error) {
    if (src_.channels() == 0) {
        if (error != nullptr) { *error = "源没有打开（channels == 0）"; }
        return false;
    }
    if (!sink_.is_reusable_for(src_.channels(), src_.rate())) {
        if (error != nullptr) { *error = "设备格式与源不匹配，不能复用（需要重新协商）"; }
        return false;
    }
    const std::size_t preferred = sink_.preferred_block();
    block_ = (preferred > 0) ? preferred : (block_ > 0 ? block_ : 1024);
    buf_ = hrp::dsp::ChannelBuffer(src_.channels(), block_);
    fill_ = hrp::dsp::ChannelBuffer(src_.channels(), block_);
    pending_frames_ = 0;
    src_.set_block_frames(block_);
    src_.prefetch();
    // 位置/统计从零起算（新曲目）
    transport_ = Transport();
    at_end_ = false;
    open_ = true;
    transport_.set_loaded(true);
    transport_.set_total_frames(static_cast<std::uint64_t>(src_.frame_count()));
    return true;
}

bool Engine::play(std::string* error) {
    if (!open_) {
        if (error != nullptr) { *error = "还没 prepare"; }
        return false;
    }
    if (!transport_.play(error)) { return false; }
    gate_.resume();
    return true;
}

bool Engine::pause(std::string* error) {
    if (!open_) {
        if (error != nullptr) { *error = "还没 prepare"; }
        return false;
    }
    if (!transport_.pause(error)) { return false; }
    // 从暂停恢复时 gate 也要跟着放开（Transport 已经切回 Playing）
    if (transport_.playing()) {
        gate_.resume();
    } else {
        gate_.pause();
    }
    return true;
}

void Engine::stop() noexcept {
    transport_.stop();
    gate_.resume();
    level_.reset();   // 停止后界面立刻归零，不要留着最后一块的峰值
    pending_frames_ = 0;   // 停止时丢弃未提交的余量（它是"还没送出去"的，不是丢音频）
    if (open_) {
        sink_.close();
        open_ = false;
    }
}

bool Engine::tick(std::string* error) {
    if (!open_) {
        if (error != nullptr) { *error = "还没 prepare"; }
        return false;
    }
    if (at_end_) { return false; }   // 源已取尽：不再推进（设备仍开着，等 owner 决定复用还是关闭）
    if (transport_.idle()) {
        // 停止状态：不再推进，调用方应先 play()。这里不偷偷开始播。
        return true;
    }

    // ★ 先问设备能不能收，**再**决定要不要取源 ★
    //   顺序反过来就会丢样：取了却写不出去，只能丢掉这一块或自己缓存（两者都容易算错位置）。
    //   超时（没空间）时这一轮什么都不做，直接返回"还有内容"，下一轮再试。
    // 等待上限要**大于等于设备周期**（本机独占 48000 帧 / 500 ms）：
    //   取 120 ms 时每块都超时 ⇒ 一块也写不出去（实测：written 停在 48000、starvations 一路涨）。
    //   ★ 注意 ★ 这个上限也决定了"停止"的最坏延迟；要让停止更跟手，正确做法是给
    //   `WasapiOutput::wait_for_space()` 加**可取消**的等待（见计划 §10.17 的下一步）。
    // ★ 分段耗时（2026-12-31 诊断：复用后每块 ~107 ms 而应为 100 ms）★
    //   wait_us_last = 等设备事件花了多久；work_us_last = 取数+提交花了多久。
    const auto t_wait0 = std::chrono::steady_clock::now();
    const bool ready = sink_.wait_ready(900);
    stats_.wait_us_last = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t_wait0).count());
    if (!ready) {
        stats_.work_us_last = 0;
        if (!transport_.paused()) { ++stats_.starvations; }
        return true;
    }
    const auto t_work0 = std::chrono::steady_clock::now();
    auto mark_work = [this, t_work0]() {
        stats_.work_us_last = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - t_work0).count());
    };

    // ① 取数（暂停时**完全跳过** —— 这就是"源不前进"）
    //   ★ SRC 就插在这一级 ★（src → SRC → 增益 → 设备）。没有 SRC 时走原来的直通路径：
    //   `top_up()` 只做 I/O、`take()` 只拷贝，**一个样值都不动**。
    //   源率 == 目标率时 `SrcStream` 内部是**真旁通**（不建 Resampler、不卷积、不引入延迟），
    //   所以"选了几倍但正好相等"不会偷偷加一级滤波。
    // ★ 取数：先攒在 `fill_`（临时），再拷进 `buf_` 的未满部分（2026-10-27）★
    //   为什么要临时缓冲：`take()` 只能从 0 开始写，不能写到 `buf_` 的偏移上。
    //   为什么不能直接提交短块：独占模式的 GetBuffer 只接受整块，短块会被拒 ⇒ tick 返回 false
    //   ⇒ 上层当成曲终（实测 DoD 拼接时 已送出 停在 1,746,360，而源已产出 1,763,328）。
    if (transport_.paused()) {
        // 暂停：交给 Sink 出空闲帧（语义 A：设备保持打开、不取源、位置冻结）
        const std::size_t idle_n = block_ - pending_frames_;
        stats_.idle_frames += static_cast<std::uint64_t>(idle_n);
        if (!sink_.write_idle(idle_n, error)) {
            // ★ 暂停期的提交失败**不等于曲终**（2026-12-07 用户实测）★
            //   现象："暂停时间超过曲目剩余播放时间 ⇒ 自动切到下一曲开始播放"。
            //   原因：这里原来 `return false`，而 `tick` 返回 false 的语义是"源已取尽/曲终"
            //   ⇒ worker 置 done ⇒ 界面当成曲终去切下一首。
            //   暂停时源**一个样本都没取**，不可能曲终；所以只记一次饥饿并继续。
            ++stats_.starvations;
            if (error != nullptr) { error->clear(); }   // 别把"静音提交失败"当终态错误传上去
            mark_work();
            return true;
        }
        mark_work();
        return true;
    }
    const std::size_t want = block_ - pending_frames_;
    const std::size_t got_now = gate_.fill(
        fill_, want,
        [this](hrp::dsp::ChannelBuffer& d, std::size_t n) -> std::size_t {
            if (src_stream_) {
                auto pull = [this](hrp::dsp::ChannelBuffer& dst, std::size_t m) -> std::size_t {
                    src_.top_up();               // I/O 只在这里发生
                    return src_.take(dst, m);
                };
                if (src_.at_end()) { src_stream_->mark_input_end(); }
                return src_stream_->fill(pull, d, n);
            }
            src_.top_up();                       // I/O 只在这里发生
            return src_.take(d, n);              // 只拷贝
        },
        [](hrp::dsp::ChannelBuffer& d, std::size_t n) { (void)d; (void)n; });
    if (got_now > 0) {
        for (unsigned c = 0; c < buf_.channels(); ++c) {
            std::memcpy(buf_.channel(c) + pending_frames_, fill_.channel(c),
                        got_now * sizeof(double));
        }
        pending_frames_ += got_now;
    }
    // 未满一块且源还没结束 ⇒ 本轮不提交（下一轮接着攒）
    if (pending_frames_ < block_ && !src_.at_end()) { mark_work(); return true; }
    std::size_t got = pending_frames_;

    if (got == 0) {
        // 源暂时没数据：如果是**真的结束**（且块已排空）⇒ 曲终
        if (src_.at_end()) {
            transport_.stop();
            // ★ 只标记"唱完了"，**不关设备**（2026-10-26）★
            //   原来这里 `sink_.close()`：关设备在本机要 ~4 秒，而它发生在 **worker 线程**里 ⇒
            //   `done` 迟迟不置位（界面停在"播放中"、计时冻结），随后 GUI 又走一次停止/释放再关一遍。
            //   现在把"关设备"留给 owner 的 `stop()`：GUI 因此能在曲末**立即**复用同一台设备切下一曲，
            //   这本来就是"无间隙切曲"的设计意图。
            // ★ 曲终这一拍**已经消费了设备事件**（上面 wait_ready 刚返回 true），
            //   独占模式的事件驱动要求每次事件都对应一次 GetBuffer/ReleaseBuffer ——
            //   以前这里直接 return false、什么都不写 ⇒ 设备不再给事件 ⇒
            //   "曲终后流排空"，随后复用同一设备的新 worker 的 wait_ready 永远超时
            //   （2026-12-31 用户实测：10 秒 written 恒 0，wait 超时 11 次）。
            //   所以这里补写一块空闲帧：设备继续跑，保活与复用才有事件可等。
            std::string werr;
            const std::size_t idle_n = block_ - pending_frames_;
            stats_.idle_frames += static_cast<std::uint64_t>(idle_n);
            if (!sink_.write_idle(idle_n, &werr)) {
                ++stats_.starvations;   // 写空闲帧失败不是曲终/致命，交给保活重试
            }
            at_end_ = true;
            mark_work();
            return false;
        }
        ++stats_.starvations;
        src_.note_starvation();
        mark_work();
        return true;
    }

    stats_.source_frames += static_cast<std::uint64_t>(got);

    // ③ 增益（0 dB 时整级不进入 —— 真旁通）
    if (gain_.enabled()) { gain_.process(buf_, got); }

    // ③b 电平（**只读测量**）：放在增益之后，所以界面看到的就是"你听到的电平"。
    //     它不改任何样值，0 dB 旁通时照样测 —— 测量不是处理。
    level_.measure(buf_, got);

    // ④ 提交
    // ★ 提交；若设备拒绝短块（独占模式只收整块）且已到曲末 ⇒ 补静音重试一次 ★
    //   顺序很重要：**先按原样写**（保持"逐位不多不少"），只有被拒才补 —— 
    //   否则每个文件末尾都会被加上静音，位精确就不成立了。
    bool wrote = sink_.write(buf_, got, error);
    if (!wrote && src_.at_end() && got > 0 && got < block_) {
        const std::size_t pad = block_ - got;
        const std::size_t filled = src_.idle_frames(fill_, pad);   // DoP 用合法空帧；PCM 返回 0
        for (unsigned c = 0; c < buf_.channels(); ++c) {
            if (filled == pad) {
                std::memcpy(buf_.channel(c) + got, fill_.channel(c), pad * sizeof(double));
            } else {
                std::memset(buf_.channel(c) + got, 0, pad * sizeof(double));
            }
        }
        wrote = sink_.write(buf_, block_, error);
        if (wrote) {
            got = block_;   // 真正送出去的是整块（多出来的是静音）
            stats_.tail_padded_frames += static_cast<std::uint64_t>(pad);
        }
    }
    if (!wrote) { mark_work(); return false; }
    stats_.written_frames += static_cast<std::uint64_t>(got);
    transport_.advance(static_cast<std::uint64_t>(got));
    pending_frames_ = 0;   // 本块已提交
    mark_work();
    return true;
}

bool Engine::idle_tick(std::string* error) {
    if (!open_) {
        if (error != nullptr) { *error = "还没 prepare"; }
        return false;
    }
    // 没空间就下轮再试；wait_ready 可取消（owner 置 stop 时 ~20ms 内返回）
    if (!sink_.wait_ready(900)) { return true; }
    const std::size_t idle_n = block_ - pending_frames_;
    if (idle_n == 0) { return true; }
    stats_.idle_frames += static_cast<std::uint64_t>(idle_n);
    if (!sink_.write_idle(idle_n, error)) {
        // 与暂停分支同理：这里的提交失败不是曲终，只记一次饥饿
        ++stats_.starvations;
        if (error != nullptr) { error->clear(); }
    }
    return true;
}

}  // namespace hrp::player
