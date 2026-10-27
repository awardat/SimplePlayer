// Engine 的时序判据 —— 用**假设备**（FakeSink），不需要声卡
//
// 钉住的四件事（都是"错了会静默"的那类）：
//   ① 顺序：先 top_up 再 take（I/O 不在实时路径）、增益在提交之前、曲终要等源真空；
//   ② 暂停（语义 A）：**不取源**、Sink 收到空闲帧、位置冻结；恢复后**不丢不重**；
//   ③ 0 dB = 真旁通：Sink 收到的样值与源**逐位**相同（不是 ×1.0 之后再差一位）；
//   ④ 失败要明确：没 prepare / 写失败必须返回错误，不假装成功。
//
// 牙（验过）：把 tick 里"暂停时也取源"改回来 ⇒ 用例 ② 失败（源被推进）；
//            把 gain 的 enabled() 判断去掉（永远乘）⇒ 用例 ③ 的"-6 dB 减半"还能过，
//            但 0 dB 那条仍在（因为 GainStage 内部 enabled_ 为假时 process 无操作）——
//            所以这条判据的牙是"把 configure(0) 改成 enabled=true" ⇒ ③ 失败（见计划记录）。

#include "test_framework.hpp"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <hrp/engine.hpp>
#include <hrp/player_source.hpp>
#include <hrp/sink.hpp>
// 仅为了让 WasapiSink（header-only）在这里**被编译一次**：它依赖 wasapi_pcm.hpp，
// 若接口变动而没人包含它，编译器不会报错 —— 那种债不能在出包前才被发现。
#include <hrp/wasapi_sink.hpp>

namespace {

std::filesystem::path fixture_dir() {
    std::filesystem::path p = std::filesystem::current_path() / "sp_test_fixtures";
    std::filesystem::create_directories(p);
    return p;
}

// 16 位 WAV：左 = i、右 = -i（便于检测丢样/重样/声道错位）
std::string make_ramp_wav(std::size_t frames, const std::string& tag) {
    const unsigned ch = 2, rate = 48000, bits = 16;
    const unsigned block = ch * bits / 8;
    const std::uint32_t data_bytes = static_cast<std::uint32_t>(frames * block);
    std::vector<std::uint8_t> out;
    auto put32 = [&](std::uint32_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFF));
    };
    auto put16 = [&](std::uint16_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    };
    out.insert(out.end(), {'R', 'I', 'F', 'F'});
    put32(36u + data_bytes);
    out.insert(out.end(), {'W', 'A', 'V', 'E'});
    out.insert(out.end(), {'f', 'm', 't', ' '});
    put32(16);
    put16(1);
    put16(static_cast<std::uint16_t>(ch));
    put32(rate);
    put32(rate * block);
    put16(static_cast<std::uint16_t>(block));
    put16(static_cast<std::uint16_t>(bits));
    out.insert(out.end(), {'d', 'a', 't', 'a'});
    put32(data_bytes);
    for (std::size_t i = 0; i < frames; ++i) {
        const auto v = static_cast<std::int16_t>(static_cast<int>(i % 20000));
        put16(static_cast<std::uint16_t>(v));
        put16(static_cast<std::uint16_t>(-v));
    }
    const auto path = fixture_dir() / ("eng_" + tag + ".wav");
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
    return path.string();
}

// 假设备：记录收到什么（音频帧的样值、空闲帧数、打开/关闭次数）
struct FakeSink : hrp::player::Sink {
    unsigned channels = 0;
    unsigned rate = 0;
    std::uint64_t audio_frames = 0;
    std::uint64_t idle_frames = 0;
    std::uint64_t opens = 0;
    std::uint64_t closes = 0;
    bool fail_write = false;
    // ★ 模拟"独占模式只接受整块"（2026-10-27）★ 真设备 GetBuffer 只要整块，
    //   不足一块直接失败；把这条约束搬进假设备，才能用单测钉住"必须凑满再写"。
    bool require_full_block = false;
    std::size_t block = 0;
    std::vector<std::size_t> writes;   // 每次提交的帧数
    std::uint64_t rejected = 0;
    // 记录音频样值序列（左声道），用于"逐位/减半"判据
    std::vector<double> left;
    std::vector<double> right;

    bool open(unsigned ch, unsigned r, std::string* error) override {
        (void)error;
        channels = ch;
        rate = r;
        ++opens;
        return true;
    }
    void close() override { ++closes; }
    bool write(const hrp::dsp::ChannelBuffer& buf, std::size_t frames, std::string* error) override {
        if (fail_write) {
            if (error != nullptr) { *error = "假设备：写入失败"; }
            return false;
        }
        // 独占语义：曲中只接受整块（曲末的最后一块允许不足）
        if (require_full_block && block != 0 && frames < block) {
            if (error != nullptr) {
                *error = "假设备：独占模式只接受整块（收到 " + std::to_string(frames) +
                         " 帧，块 " + std::to_string(block) + "）";
            }
            ++rejected;
            return false;
        }
        writes.push_back(frames);
        for (std::size_t i = 0; i < frames; ++i) {
            left.push_back(buf.channel(0)[i]);
            right.push_back(buf.channel(1)[i]);
        }
        audio_frames += frames;
        return true;
    }
    bool write_idle(std::size_t frames, std::string* error) override {
        (void)error;
        idle_frames += frames;
        return true;
    }
    // 复用判据要**同时**比"设备打开着"和"格式一致"（真 device 的本机语义）
    [[nodiscard]] bool is_reusable_for(unsigned ch, unsigned r) const override {
        return closes < opens && ch == channels && r == rate;
    }
};

}  // namespace

// ① 曲终：源的所有帧**不多不少**按序送出；收尾后状态回 Idle 且设备被关
HRP_TEST(engine_plays_to_end_and_closes) {
    const std::string wav = make_ramp_wav(1000, "toend");
    hrp::player::Source src;
    std::string err;
    HRP_CHECK_EQ(src.open(wav, &err), true);
    FakeSink sink;
    hrp::player::Engine eng(src, sink);
    HRP_CHECK_EQ(eng.prepare(64, &err), true);
    HRP_CHECK_EQ(eng.play(&err), true);

    int guard = 0;
    while (eng.tick(&err)) {
        if (++guard > 10000) { break; }
    }
    HRP_CHECK_EQ(sink.opens, 1u);
    HRP_CHECK_EQ(eng.stats().written_frames, 1000u);
    HRP_CHECK_EQ(sink.audio_frames, 1000u);
    HRP_CHECK_EQ(sink.left.size(), 1000u);
    // 逐位一致 + 右声道反相
    for (std::size_t i = 0; i < sink.left.size(); ++i) {
        const double want = static_cast<double>(i % 20000u) / 32768.0;
        HRP_CHECK(std::abs(sink.left[i] - want) < 1e-12);
        HRP_CHECK(std::abs(sink.right[i] + want) < 1e-12);
    }
    HRP_CHECK_EQ(eng.transport().idle(), true);
    // ★ 2026-10-26 契约变更：曲末**不关设备** ★
    //   关设备的代价在本机是 ~4 秒（驱动边界），而它原先发生在 worker 线程里 ⇒
    //   "唱完了"这件事迟迟传不到界面（done 不置位、计时冻结），并且随后 GUI 又关一遍。
    //   现在设备保持打开，交给 owner 决定：无缝切曲**复用**它，真正"停止"才 `stop()` 关。
    HRP_CHECK_EQ(sink.closes, 0u);
    HRP_CHECK_EQ(eng.tick(&err), false);   // 已到末尾：再 tick 也是 false（不偷偷推进）
    eng.stop();
    HRP_CHECK_EQ(sink.closes, 1u);         // 真正停止时才关
}

// ①b 曲末**复用**：设备没关的情况下，下一个 Engine 能直接复用同一台设备
//   （这条就是"WASAPI 切下一曲卡死/计时不走"的回归判据 —— 它不依赖任何真实声卡）
HRP_TEST(engine_reuse_after_end_of_stream) {
    const std::string wav = make_ramp_wav(300, "reuse");
    FakeSink sink;
    std::string err;
    {
        hrp::player::Source src;
        HRP_CHECK_EQ(src.open(wav, &err), true);
        hrp::player::Engine eng(src, sink);
        HRP_CHECK_EQ(eng.prepare(64, &err), true);
        HRP_CHECK_EQ(eng.play(&err), true);
        int guard = 0;
        while (eng.tick(&err)) {
            if (++guard > 10000) { break; }
        }
        HRP_CHECK_EQ(sink.closes, 0u);   // 曲末没关设备
    }                                    // 旧 Engine 析构（它只是"不再推进"，不关设备）
    HRP_CHECK_EQ(sink.opens, 1u);        // 依然只开过一次
    hrp::player::Source src2;
    HRP_CHECK_EQ(src2.open(wav, &err), true);
    hrp::player::Engine eng2(src2, sink);
    HRP_CHECK_EQ(eng2.prepare_reuse(&err), true);   // ← 关键：能复用，不用重开
    HRP_CHECK_EQ(eng2.play(&err), true);
    HRP_CHECK_EQ(eng2.tick(&err), true);
    HRP_CHECK_EQ(sink.opens, 1u);        // 没有第二次 open
    eng2.stop();
}

// ② 暂停（语义 A）：不取源、吐空闲帧、位置冻结；恢复后不丢不重
HRP_TEST(engine_pause_emits_idle_without_consuming_source) {
    const std::string wav = make_ramp_wav(600, "pause");
    hrp::player::Source src;
    std::string err;
    HRP_CHECK_EQ(src.open(wav, &err), true);
    FakeSink sink;
    hrp::player::Engine eng(src, sink);
    HRP_CHECK_EQ(eng.prepare(64, &err), true);
    HRP_CHECK_EQ(eng.play(&err), true);

    HRP_CHECK_EQ(eng.tick(&err), true);            // 第 1 块：音频
    HRP_CHECK_EQ(sink.audio_frames, 64u);
    HRP_CHECK_EQ(eng.transport().position_frames(), 64u);

    HRP_CHECK_EQ(eng.pause(&err), true);
    const std::uint64_t pos = eng.transport().position_frames();
    for (int i = 0; i < 5; ++i) { HRP_CHECK_EQ(eng.tick(&err), true); }
    HRP_CHECK_EQ(sink.audio_frames, 64u);           // ★ 暂停期间没有音频 ★
    HRP_CHECK_EQ(sink.idle_frames, 64u * 5u);       // ★ 但有空闲帧（设备不饿死）★
    HRP_CHECK_EQ(eng.transport().position_frames(), pos);  // ★ 位置冻结 ★

    HRP_CHECK_EQ(eng.pause(&err), true);            // 再按暂停 = 恢复
    HRP_CHECK_EQ(eng.play(&err), true);
    HRP_CHECK_EQ(eng.tick(&err), true);
    HRP_CHECK_EQ(sink.audio_frames, 128u);
    // 恢复后**接着** 64 继续（不丢不重）
    const double want = static_cast<double>(64u % 20000u) / 32768.0;
    HRP_CHECK(std::abs(sink.left[64] - want) < 1e-12);
}

// ③ 0 dB = 真旁通（逐位相同）；-6.02 dB ⇒ 稳态减半
HRP_TEST(engine_gain_zero_is_bit_exact_and_minus6_halves) {
    const std::string wav = make_ramp_wav(512, "gain");
    {
        hrp::player::Source src;
        std::string err;
        HRP_CHECK_EQ(src.open(wav, &err), true);
        FakeSink sink;
        hrp::player::Engine eng(src, sink);
        HRP_CHECK_EQ(eng.prepare(128, &err), true);
        HRP_CHECK_EQ(eng.gain_enabled(), false);         // 默认旁通
        HRP_CHECK_EQ(eng.play(&err), true);
        while (eng.tick(&err)) { }
        HRP_CHECK_EQ(sink.audio_frames, 512u);
        for (std::size_t i = 0; i < sink.left.size(); ++i) {
            const double want = static_cast<double>(i % 20000u) / 32768.0;
            HRP_CHECK(std::abs(sink.left[i] - want) < 1e-12);   // ★ 一位都不差 ★
        }
    }
    {
        hrp::player::Source src;
        std::string err;
        HRP_CHECK_EQ(src.open(wav, &err), true);
        FakeSink sink;
        hrp::player::Engine eng(src, sink);
        HRP_CHECK_EQ(eng.prepare(64, &err), true);
        eng.set_gain(-6.020600);
        HRP_CHECK_EQ(eng.gain_enabled(), true);
        HRP_CHECK_EQ(eng.play(&err), true);
        while (eng.tick(&err)) { }
        // 第 2 块起是稳态 ≈ 0.5 倍
        const std::size_t i = 100;
        const double raw = static_cast<double>(i % 20000u) / 32768.0;
        HRP_CHECK(std::abs(sink.left[i] - raw * 0.5) < 1e-6);
    }
}

// ④ 失败要明确：没 prepare 就 play / 写失败
HRP_TEST(engine_fails_loudly) {
    const std::string wav = make_ramp_wav(128, "fail");
    hrp::player::Source src;
    std::string err;
    HRP_CHECK_EQ(src.open(wav, &err), true);
    FakeSink sink;
    hrp::player::Engine eng(src, sink);
    HRP_CHECK_EQ(eng.play(&err), false);
    HRP_CHECK(err == "还没 prepare");

    HRP_CHECK_EQ(eng.prepare(32, &err), true);
    HRP_CHECK_EQ(eng.play(&err), true);
    sink.fail_write = true;
    std::string werr;
    HRP_CHECK_EQ(eng.tick(&werr), false);
    HRP_CHECK(werr == "假设备：写入失败");
}

// ★ 边界处必须"凑满一块"再提交（2026-10-27）★
//
// 这是 WASAPI DoP 无缝卡住那个缺陷的单测版：真设备（独占）的 GetBuffer 只接受**整块**；
// 拼接两首时前一首的**尾块**不满一块，旧实现直接交出去 ⇒ 设备拒绝 ⇒ `tick` 返回 false
// ⇒ 上层当成"曲终"（实测：已送出停在 1,746,360，而源已产出 1,763,328）。
// 判据：**曲中**不许出现"不足整块"的写入；曲末那一次允许（并会补静音重试）。
HRP_TEST(engine_accumulates_partial_block_at_boundary) {
    const std::string wav = make_ramp_wav(100, "blk_a");
    const std::string wav2 = make_ramp_wav(60, "blk_b");
    hrp::player::Source src;
    std::string err;
    HRP_CHECK_EQ(src.open(wav, &err), true);
    FakeSink sink;
    sink.require_full_block = true;
    sink.block = 64;
    hrp::player::Engine eng(src, sink);
    HRP_CHECK_EQ(eng.prepare(64, &err), true);
    HRP_CHECK_EQ(eng.play(&err), true);

    hrp::player::Source nxt;
    HRP_CHECK_EQ(nxt.open(wav2, &err), true);
    HRP_CHECK_EQ(src.attach_next(std::make_unique<hrp::player::Source>(std::move(nxt)), &err), true);

    int guard = 0;
    while (eng.tick(&err)) {
        if (++guard > 100000) { break; }
    }
    // ★ 关键：跨边界的那两块都必须是**整块**（64 + 64），不能被拆成 100 + 60 的短块 ★
    HRP_CHECK(sink.writes.size() >= 2);
    HRP_CHECK_EQ(sink.writes[0], 64u);
    HRP_CHECK_EQ(sink.writes[1], 64u);
    // 曲中零拒绝：只有曲末那一次短块会被拒（然后补静音重试成功）
    HRP_CHECK_EQ(sink.rejected <= 1u, true);
    // 总量：160 帧音频 + 补齐到 192（32 帧静音），一格不少
    HRP_CHECK_EQ(sink.audio_frames, 192u);
    HRP_CHECK_EQ(eng.stats().tail_padded_frames, 32u);
    // 前 160 帧逐样值连续：**两首各自从 0 起坡**，所以按段比（不是单条 ramp）
    bool ramp_ok = (sink.left.size() >= 160);
    for (std::size_t i = 0; ramp_ok && i < 100; ++i) {
        const double want = static_cast<double>(i) / 32768.0;   // 第一首 100 帧
        if (std::abs(sink.left[i] - want) > 1e-12) { ramp_ok = false; }
    }
    for (std::size_t i = 0; ramp_ok && i < 60; ++i) {
        const double want = static_cast<double>(i) / 32768.0;   // 第二首 60 帧，从 0 重新起坡
        if (std::abs(sink.left[100 + i] - want) > 1e-12) { ramp_ok = false; }
    }
    HRP_CHECK_EQ(ramp_ok, true);
    // 补出来的部分是静音（不是脏数据）
    for (std::size_t i = 160; i < sink.left.size(); ++i) {
        if (sink.left[i] != 0.0) { HRP_CHECK_EQ(sink.left[i], 0.0); break; }
    }
}

// ★ 设备**接受**短块时**不许**补静音（保持"逐位不多不少"）★
// 这是上面那条的另一半：补静音只是"设备只收整块"时的退路，不能变成默认行为，
// 否则每个文件末尾都多出静音，位精确就不成立了。
HRP_TEST(engine_does_not_pad_when_short_write_is_accepted) {
    const std::string wav = make_ramp_wav(150, "tail150");
    hrp::player::Source src;
    std::string err;
    HRP_CHECK_EQ(src.open(wav, &err), true);
    FakeSink sink;   // 默认：接受短块
    hrp::player::Engine eng(src, sink);
    HRP_CHECK_EQ(eng.prepare(64, &err), true);
    HRP_CHECK_EQ(eng.play(&err), true);
    int guard = 0;
    while (eng.tick(&err)) {
        if (++guard > 100000) { break; }
    }
    HRP_CHECK_EQ(sink.audio_frames, 150u);      // 一帧不多
    HRP_CHECK_EQ(eng.stats().tail_padded_frames, 0u);
    HRP_CHECK_EQ(sink.rejected, 0u);
}
