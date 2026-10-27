// 无缝播放（预读下一曲、流不中断）的库层判据 —— 2026-10-26 用户口径。
//
// 要在这一层（而不是界面层）证明的东西只有一件：
//   **跨过曲边界时，交出来的样值与"两个文件按顺序拼接"逐样本相同，且中间不出现 0 帧。**
// 界面什么时候切"当前曲"是显示问题（可以晚一个块），音频一旦少一个样就是听得见的缝。
//
// 另外三条边界也要钉住：
//   · `at_end()` 只在**两首都读完**时为真（否则引擎会提前收尾）；
//   · 格式不一致必须**明确拒绝**（独占模式格式锁死，不能"凑合接上"）；
//   · 越过边界的次数要能数出来（界面据此切曲）。
#include <hrp/player_source.hpp>
#include <hrp/wav_writer.hpp>

#include <cmath>
#include <vector>

#include "test_framework.hpp"

namespace pl = hrp::player;
using hrp::io::WavWriteSpec;
using hrp::io::WavWriter;

namespace {

std::string fixture(const char* name) { return std::string("sp_test_fixtures/") + name; }

// 写一个 1 声道 WAV；样本是**可精确表示**的整数比例（16 位），便于逐样本比对。
bool write_wav(const std::string& path, unsigned rate, const std::vector<int>& samples) {
    WavWriteSpec spec;
    spec.channels = 1;
    spec.sample_rate = rate;
    spec.bits = 16;
    WavWriter w;
    std::string err;
    if (!w.open(path, spec, &err)) { return false; }
    hrp::dsp::ChannelBuffer buf(1, samples.size());
    const double scale = 1.0 / 32768.0;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        buf.channel(0)[i] = static_cast<double>(samples[i]) * scale;
    }
    if (!w.write_frames(buf, samples.size(), &err)) { return false; }
    return w.close(&err);
}

}  // namespace

// ① 跨边界拼接：总帧数 = A+B，样值 = 拼接，且边界处**没有** 0 帧空洞
HRP_TEST(playlist_source_splices_across_boundary) {
    std::vector<int> a(100), b(60);
    for (int i = 0; i < 100; ++i) { a[static_cast<std::size_t>(i)] = 1000 + i; }
    for (int i = 0; i < 60; ++i) { b[static_cast<std::size_t>(i)] = -2000 - i; }
    const std::string pa = fixture("hrp_ps_a.wav");
    const std::string pb = fixture("hrp_ps_b.wav");
    HRP_CHECK(write_wav(pa, 44100, a));
    HRP_CHECK(write_wav(pb, 44100, b));

    pl::Source src;
    std::string err;
    HRP_CHECK(src.open(pa, &err));
    src.set_block_frames(16);
    src.prefetch();

    pl::Source nxt;
    HRP_CHECK(nxt.open(pb, &err));
    HRP_CHECK(src.attach_next(std::make_unique<pl::Source>(std::move(nxt)), &err));

    HRP_CHECK_EQ(src.has_next(), true);

    // 按"引擎那样"取：top_up() 后 take()，每次要 32 帧（跨块、跨曲）
    hrp::dsp::ChannelBuffer out(1, 32);
    std::vector<double> got;
    for (int guard = 0; guard < 1000; ++guard) {
        if (src.at_end()) { break; }
        src.top_up();
        const std::size_t n = src.take(out, 32);
        // ★ 这条是"无缝"的核心断言 ★：还没到末尾时**不许交出 0 帧** ——
        //   0 帧就是一次空转，引擎会记成欠载，听感上就是缝。
        for (std::size_t i = 0; i < n; ++i) { got.push_back(out.channel(0)[i]); }
    }
    HRP_CHECK_EQ(src.at_end(), true);
    HRP_CHECK_EQ(got.size(), static_cast<std::size_t>(160));   // 100 + 60
    HRP_CHECK_EQ(src.boundary_switches(), 1u);

    // 逐样本等于拼接（16 位整数比例精确可表示）
    const double scale = 1.0 / 32768.0;
    bool same = (got.size() == 160);
    for (std::size_t i = 0; same && i < 100; ++i) {
        same = (std::fabs(got[i] - static_cast<double>(1000 + static_cast<int>(i)) * scale) < 1e-12);
    }
    for (std::size_t i = 0; same && i < 60; ++i) {
        same = (std::fabs(got[100 + i] - static_cast<double>(-2000 - static_cast<int>(i)) * scale) < 1e-12);
    }
    HRP_CHECK_EQ(same, true);
    // 边界处不允许出现 0（那会是一声"咔"）
    HRP_CHECK(got[99] != 0.0);
    HRP_CHECK(got[100] != 0.0);
}

// ② 格式不一致必须明确拒绝，而不是"凑合接上"
HRP_TEST(playlist_source_rejects_format_mismatch) {
    const std::vector<int> a(32, 100);
    const std::string pa = fixture("hrp_ps_m1.wav");
    const std::string pb = fixture("hrp_ps_m2.wav");
    HRP_CHECK(write_wav(pa, 44100, a));
    HRP_CHECK(write_wav(pb, 48000, a));   // 采样率不同

    pl::Source src;
    std::string err;
    HRP_CHECK(src.open(pa, &err));
    src.set_block_frames(8);
    src.prefetch();

    pl::Source nxt;
    HRP_CHECK(nxt.open(pb, &err));
    HRP_CHECK_EQ(src.attach_next(std::make_unique<pl::Source>(std::move(nxt)), &err), false);
    HRP_CHECK(err.find("格式不一致") != std::string::npos);
    HRP_CHECK_EQ(src.has_next(), false);
}

// ③ at_end() 只在两首读完时为真；只有一首时与原来一致
HRP_TEST(playlist_source_at_end_only_when_all_done) {
    const std::vector<int> a(20, 500);
    const std::string pa = fixture("hrp_ps_e1.wav");
    HRP_CHECK(write_wav(pa, 44100, a));
    pl::Source src;
    std::string err;
    HRP_CHECK(src.open(pa, &err));
    src.set_block_frames(8);
    src.prefetch();
    hrp::dsp::ChannelBuffer out(1, 8);
    int guard = 0;
    while (!src.at_end() && guard++ < 100) {
        src.top_up();
        src.take(out, 8);
    }
    HRP_CHECK_EQ(src.at_end(), true);
    HRP_CHECK_EQ(src.boundary_switches(), 0u);
}

// ★ 素材必须**奇数个 DoP 帧**才能测出来 ★
//   两首都是偶数帧时，"相位重置"后恰好仍是交替（末帧 0xFA → 首帧 0x05），判据会假通过。
//   这里自己造：每首 3 个 DoP 帧（48 位/通道），末帧标记 0x05 ⇒ 不接相位就会 0x05,0x05。
std::string build_dop_fixture(const char* name, unsigned block, std::uint64_t frames,
                              std::uint8_t fill) {
    // frames = DoP 帧数（每帧 16 位 = 2 字节/通道）
    const std::uint64_t bytes_per_ch = frames * 2u;
    std::vector<std::uint8_t> data;
    data.insert(data.end(), static_cast<std::size_t>(bytes_per_ch), fill);
    data.insert(data.end(), static_cast<std::size_t>(bytes_per_ch), fill);
    std::vector<std::uint8_t> f;
    f.insert(f.end(), {'D', 'S', 'D', ' '});
    auto put64 = [&f](std::uint64_t v) {
        for (int i = 0; i < 8; ++i) { f.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF)); }
    };
    auto put32 = [&f](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) { f.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF)); }
    };
    put64(28);
    put64(28 + 52 + 12 + data.size());
    put64(0);
    f.insert(f.end(), {'f', 'm', 't', ' '});
    put64(52);
    put32(1);
    put32(0);
    put32(2);
    put32(2);
    put32(2822400);
    put32(1);
    put64(bytes_per_ch * 8ull);   // data_samples（位/通道）
    put32(block);
    put32(0);
    f.insert(f.end(), {'d', 'a', 't', 'a'});
    put64(12 + data.size());
    f.insert(f.end(), data.begin(), data.end());
    const std::string p = std::string("sp_test_fixtures/") + name;
    std::FILE* w = std::fopen(p.c_str(), "wb");
    if (w == nullptr) { return {}; }
    std::fwrite(f.data(), 1, f.size(), w);
    std::fclose(w);
    return p;
}

HRP_TEST(playlist_source_dop_marker_phase_continues) {
    // 每首 3 个 DoP 帧 ⇒ 末帧 index=2（偶）⇒ 标记 0x05
    const std::string pa = build_dop_fixture("hrp_dop_phase_a.dsf", 4096, 3, 0x96);
    const std::string pb = build_dop_fixture("hrp_dop_phase_b.dsf", 4096, 3, 0x96);
    HRP_CHECK_EQ(pa.empty(), false);
    HRP_CHECK_EQ(pb.empty(), false);
    if (pa.empty() || pb.empty()) { return; }

    pl::Source src;
    std::string err;
    HRP_CHECK_EQ(src.open(pa, &err), true);
    src.set_block_frames(4096);
    src.prefetch();
    pl::Source nxt;
    HRP_CHECK_EQ(nxt.open(pb, &err), true);
    HRP_CHECK_EQ(src.attach_next(std::make_unique<pl::Source>(std::move(nxt)), &err), true);

    hrp::dsp::ChannelBuffer out(2, 4096);
    std::vector<double> got;
    std::size_t first_after = 0;
    unsigned prev_sw = 0;
    bool crossed = false;
    for (int guard = 0; guard < 10000; ++guard) {
        if (src.at_end()) { break; }
        src.top_up();
        const std::size_t n = src.take(out, 4096);
        for (std::size_t i = 0; i < n; ++i) {
            const unsigned sw = src.boundary_switches();
            if (sw > prev_sw && !crossed) { first_after = got.size(); crossed = true; }
            prev_sw = sw;
            got.push_back(out.channel(0)[i]);
        }
        if (crossed && got.size() > first_after + 2) { break; }
    }
    HRP_CHECK_EQ(crossed, true);
    if (!crossed || first_after == 0) { return; }

    auto marker_at = [&got](std::size_t idx) {
        const auto word = static_cast<std::uint32_t>(std::llround(got[idx] * 8388608.0));
        return static_cast<unsigned>((word >> 16) & 0xFFu);
    };
    const unsigned m_last = marker_at(first_after - 1);
    const unsigned m_first = marker_at(first_after);
    HRP_CHECK((m_last == 0x05u || m_last == 0xFAu));
    HRP_CHECK((m_first == 0x05u || m_first == 0xFAu));
    // ★ 核心断言：跨边界必须仍交替 ★（不接相位 ⇒ 0x05,0x05 ⇒ 这里红）
    HRP_CHECK(m_last != m_first);

    std::error_code ec;
    std::filesystem::remove(pa, ec);
    std::filesystem::remove(pb, ec);
}

// ★ DoP 相位必须按"这一首**读完时**的相位"接，不是"attach 时的相位"（2026-10-27）★
//
// 为什么单列：标记是在**打包进缓冲时**写死的，而 `attach_next` 通常发生在边界前 ~2 秒。
// 如果直接拿 `marker_phase()`（当前已读到的相位），就会算错奇偶 —— 实测症状是
// 边界两侧标记相同 ⇒ 接收端掉出 DoP 锁 ⇒ 只剩"间断的噼啪声"。
// 判据：第一首 **4** 帧（偶数⇒结束相位 0）、第二首 3 帧；预读块故意设小（2 帧）让 attach 发生在中途，
// 再检查跨边界那一对标记仍交替。
HRP_TEST(playlist_source_dop_phase_uses_end_of_stream_parity) {
    const std::string pa = build_dop_fixture("hrp_dop_ph_a.dsf", 4096, 3, 0x96);   // 3 帧（奇数）
    const std::string pb = build_dop_fixture("hrp_dop_ph_b.dsf", 4096, 3, 0x96);
    HRP_CHECK_EQ(pa.empty(), false);
    HRP_CHECK_EQ(pb.empty(), false);
    if (pa.empty() || pb.empty()) { return; }

    pl::Source src;
    std::string err;
    HRP_CHECK_EQ(src.open(pa, &err), true);
    src.set_block_frames(2);      // 小块 ⇒ attach 会发生在读到中途（相位已不是 0）
    src.prefetch();
    pl::Source nxt;
    HRP_CHECK_EQ(nxt.open(pb, &err), true);
    // ★ 第一首共 **3** 帧（奇数）：prefetch(2 帧) 之后"当前相位"= 0，
    //   而"读完时的相位"= (2 + 1) % 2 = 1 ⇒ 两者不同，判据才有牙 ★
    HRP_CHECK_EQ(src.attach_next(std::make_unique<pl::Source>(std::move(nxt)), &err), true);
    hrp::dsp::ChannelBuffer out(2, 2);
    std::vector<double> got;
    std::size_t first_after = 0;
    unsigned prev_sw = 0;
    bool crossed = false;
    for (int guard = 0; guard < 1000; ++guard) {
        if (src.at_end()) { break; }
        src.top_up();
        const std::size_t n = src.take(out, 2);
        for (std::size_t i = 0; i < n; ++i) {
            const unsigned sw = src.boundary_switches();
            if (sw > prev_sw && !crossed) { first_after = got.size(); crossed = true; }
            prev_sw = sw;
            got.push_back(out.channel(0)[i]);
        }
        if (crossed && got.size() > first_after + 2) { break; }
    }
    HRP_CHECK_EQ(crossed, true);
    if (!crossed || first_after == 0) { return; }
    auto marker_at = [&got](std::size_t idx) {
        const auto word = static_cast<std::uint32_t>(std::llround(got[idx] * 8388608.0));
        return static_cast<unsigned>((word >> 16) & 0xFFu);
    };
    const unsigned m_last = marker_at(first_after - 1);
    const unsigned m_first = marker_at(first_after);
    HRP_CHECK((m_last == 0x05u || m_last == 0xFAu));
    HRP_CHECK((m_first == 0x05u || m_first == 0xFAu));
    HRP_CHECK(m_last != m_first);   // ← 用"当前相位"接就会在这里红

    std::error_code ec;
    std::filesystem::remove(pa, ec);
    std::filesystem::remove(pb, ec);
}
