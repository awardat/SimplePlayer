// WAV 写入器的判据
//
// 核心是一条**可判据的往返**（不是"应该"）：
//   读：v / 2^(bits−1)（`scale_for` 是精确的 2 的幂）
//   写：llround(x · 2^(bits−1))（`quantize_sample`，与设备侧同一条规则）
// ⇒ **同格式往返逐字节相同**。离线重采样器的"真旁通"就靠这条（目标率 == 源率、位深不变时）。
//
// 另一条是 24-in-32 的**左对齐**：写满 32 位不符合 wValidBitsPerSample 的约定，
// 驱动/工具按有效位解释时那些位就是噪声 —— 这条曾经咬过人，所以要有判据。

#include "test_framework.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <hrp/channel_buffer.hpp>
#include <hrp/pcm_format.hpp>
#include <hrp/wav_reader.hpp>
#include <hrp/wav_writer.hpp>

using hrp::dsp::ChannelBuffer;
using hrp::io::WavReader;
using hrp::io::WavWriteSpec;
using hrp::io::WavWriter;

namespace {

std::string fixture_path(const char* name) {
    const std::filesystem::path d = std::filesystem::current_path() / "sp_test_fixtures";
    std::error_code ec;
    std::filesystem::create_directories(d, ec);
    return (d / name).string();
}

// 从 WAV 文件里取出 data 块的原始字节（判据要直接看"写出去的字节"）
std::vector<std::uint8_t> read_data_chunk(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::vector<std::uint8_t> all((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
    std::vector<std::uint8_t> out;
    std::size_t pos = 12;
    while (pos + 8 <= all.size()) {
        const std::string id(reinterpret_cast<const char*>(all.data() + pos), 4);
        const std::uint32_t sz = static_cast<std::uint32_t>(all[pos + 4]) |
                                 (static_cast<std::uint32_t>(all[pos + 5]) << 8) |
                                 (static_cast<std::uint32_t>(all[pos + 6]) << 16) |
                                 (static_cast<std::uint32_t>(all[pos + 7]) << 24);
        if (id == "data") {
            out.assign(all.begin() + static_cast<std::ptrdiff_t>(pos + 8),
                       all.begin() + static_cast<std::ptrdiff_t>(pos + 8 + sz));
            return out;
        }
        pos += 8 + sz + (sz & 1u);
    }
    return out;
}

// 写 N 帧（单通道，值由调用方给）
bool write_known(const std::string& path, unsigned bits, unsigned valid_bits,
                 const std::vector<double>& x) {
    WavWriteSpec spec;
    spec.channels = 1;
    spec.sample_rate = 48000;
    spec.bits = bits;
    spec.valid_bits = valid_bits;
    WavWriter w;
    std::string err;
    if (!w.open(path, spec, &err)) { return false; }
    ChannelBuffer buf(1, x.size());
    for (std::size_t i = 0; i < x.size(); ++i) { buf.channel(0)[i] = x[i]; }
    if (!w.write_frames(buf, x.size(), &err)) { return false; }
    return w.close(&err);
}

// 已知的整数样本 ↔ 精确 double
std::vector<std::int64_t> known_ints(unsigned bits) {
    const std::int64_t half = static_cast<std::int64_t>(1) << (bits - 1);
    return {0, 1, -1, half - 1, -half, half / 3, -(half / 3)};
}

std::vector<double> ints_to_doubles(const std::vector<std::int64_t>& v, unsigned bits) {
    const double scale = 1.0 / static_cast<double>(static_cast<std::uint64_t>(1) << (bits - 1));
    std::vector<double> out;
    out.reserve(v.size());
    for (const std::int64_t x : v) { out.push_back(static_cast<double>(x) * scale); }
    return out;
}

// 往返：写 → 用 WavReader 读回 → 必须逐样本精确等于原来的整数
void roundtrip_check(unsigned bits) {
    const std::string path = fixture_path(("hrp_ww_rt_" + std::to_string(bits) + ".wav").c_str());
    const std::vector<std::int64_t> ints = known_ints(bits);
    const std::vector<double> x = ints_to_doubles(ints, bits);
    HRP_CHECK_EQ(write_known(path, bits, 0, x), true);

    WavReader r;
    std::string err;
    HRP_CHECK_EQ(r.open(path, &err), true);
    HRP_CHECK_EQ(r.format().bits_per_sample, bits);
    HRP_CHECK_EQ(r.format().channels, 1u);
    HRP_CHECK_EQ(r.format().sample_rate, 48000u);
    ChannelBuffer buf(1, ints.size());
    const std::size_t got = r.read_frames(buf, ints.size());
    HRP_CHECK_EQ(got, ints.size());
    bool exact = true;
    for (std::size_t i = 0; i < got; ++i) {
        // ① 读回来的 double 必须**精确**等于 v/2^(bits−1)
        if (buf.channel(0)[i] != x[i]) { exact = false; }
        // ② 再量化回去必须**恰好**是原来的整数（往返可逆）
        if (hrp::io::quantize_sample(buf.channel(0)[i], bits, 0) != ints[i]) { exact = false; }
    }
    HRP_CHECK_EQ(exact, true);
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

}  // namespace

HRP_TEST(wav_writer_roundtrip_is_exact_16) { roundtrip_check(16); }
HRP_TEST(wav_writer_roundtrip_is_exact_24) { roundtrip_check(24); }
HRP_TEST(wav_writer_roundtrip_is_exact_32) { roundtrip_check(32); }

HRP_TEST(wav_writer_24_in_32_left_aligns) {
    // ★ 24-in-32 必须**左对齐**：低 8 位恒 0，容器值 = v24 << 8 ★
    const std::string path = fixture_path("hrp_ww_24in32.wav");
    const std::vector<std::int64_t> v24 = {0, 1, -1, 8388607, -8388608};
    std::vector<double> x;
    for (const std::int64_t v : v24) {
        x.push_back(static_cast<double>(v) / 8388608.0);
    }
    HRP_CHECK_EQ(write_known(path, 32, 24, x), true);

    // 直接看写出去的字节
    const std::vector<std::uint8_t> data = read_data_chunk(path);
    HRP_CHECK_EQ(data.size(), v24.size() * 4);
    bool ok = true;
    for (std::size_t i = 0; i < v24.size(); ++i) {
        const std::uint8_t* p = data.data() + i * 4;
        const std::uint32_t got = static_cast<std::uint32_t>(p[0]) |
                                  (static_cast<std::uint32_t>(p[1]) << 8) |
                                  (static_cast<std::uint32_t>(p[2]) << 16) |
                                  (static_cast<std::uint32_t>(p[3]) << 24);
        const std::uint32_t want =
            static_cast<std::uint32_t>(static_cast<std::int64_t>(v24[i]) << 8);
        if (got != want) { ok = false; }
        if ((p[0] & 0xFFu) != 0u) { ok = false; }   // 低 8 位必须为 0
    }
    HRP_CHECK_EQ(ok, true);

    // 读回来也要对：有效位应报 24（读侧从 extensible 的 wValidBitsPerSample 取）
    WavReader r;
    std::string err;
    HRP_CHECK_EQ(r.open(path, &err), true);
    HRP_CHECK_EQ(r.format().bits_per_sample, 32u);
    HRP_CHECK_EQ(r.format().valid_bits, 24u);
    ChannelBuffer buf(1, v24.size());
    HRP_CHECK_EQ(r.read_frames(buf, v24.size()), v24.size());
    bool exact = true;
    for (std::size_t i = 0; i < v24.size(); ++i) {
        if (buf.channel(0)[i] != x[i]) { exact = false; }
    }
    HRP_CHECK_EQ(exact, true);
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

HRP_TEST(wav_writer_extensible_header_for_multichannel) {
    // 声道 > 2 ⇒ 走 WAVE_FORMAT_EXTENSIBLE（fmt 块 40 字节），且读侧要能读回来
    const std::string path = fixture_path("hrp_ww_6ch.wav");
    WavWriteSpec spec;
    spec.channels = 6;
    spec.sample_rate = 96000;
    spec.bits = 24;
    WavWriter w;
    std::string err;
    HRP_CHECK_EQ(w.open(path, spec, &err), true);
    ChannelBuffer buf(6, 3);
    for (unsigned c = 0; c < 6; ++c) {
        for (std::size_t i = 0; i < 3; ++i) {
            buf.channel(c)[i] = (static_cast<double>(c) + 1.0) / 8.0;
        }
    }
    HRP_CHECK_EQ(w.write_frames(buf, 3, &err), true);
    HRP_CHECK_EQ(w.close(&err), true);
    HRP_CHECK_EQ(w.frames_written(), static_cast<std::uint64_t>(3));

    WavReader r;
    HRP_CHECK_EQ(r.open(path, &err), true);
    HRP_CHECK_EQ(r.format().channels, 6u);
    HRP_CHECK_EQ(r.format().sample_rate, 96000u);
    HRP_CHECK_EQ(r.format().bits_per_sample, 24u);
    HRP_CHECK_EQ(r.format().frame_count, static_cast<std::size_t>(3));
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

HRP_TEST(wav_writer_requires_close_to_patch_sizes) {
    // ★ 契约：长度字段在 close() 时回填 ★
    // 不调用 close（只让析构关文件）⇒ 头部长度仍是 0 ⇒ 读侧看到 0 帧。
    // 这条判据存在的理由：漏掉 close 会产出"看起来是空文件"的产物，而写入过程本身没有任何报错。
    const std::string path = fixture_path("hrp_ww_noclose.wav");
    {
        WavWriteSpec spec;
        spec.channels = 1;
        spec.bits = 16;
        WavWriter w;
        std::string err;
        HRP_CHECK_EQ(w.open(path, spec, &err), true);
        ChannelBuffer buf(1, 4);
        for (std::size_t i = 0; i < 4; ++i) { buf.channel(0)[i] = 0.25; }
        HRP_CHECK_EQ(w.write_frames(buf, 4, &err), true);
        // 故意不 close
    }
    WavReader r0;
    std::string err;
    HRP_CHECK_EQ(r0.open(path, &err), true);
    HRP_CHECK_EQ(r0.format().frame_count, static_cast<std::size_t>(0));   // 长度没回填

    // 正常 close ⇒ 读侧看到 4 帧
    const std::string path2 = fixture_path("hrp_ww_closed.wav");
    HRP_CHECK_EQ(write_known(path2, 16, 0, {0.25, 0.25, 0.25, 0.25}), true);
    WavReader r1;
    HRP_CHECK_EQ(r1.open(path2, &err), true);
    HRP_CHECK_EQ(r1.format().frame_count, static_cast<std::size_t>(4));
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(path2, ec);
}

HRP_TEST(wav_writer_rejects_illegal_spec) {
    WavWriter w;
    std::string err;
    WavWriteSpec s;
    s.bits = 8;                       // 不支持
    HRP_CHECK_EQ(w.open(fixture_path("hrp_ww_bad.wav"), s, &err), false);
    HRP_CHECK_EQ(err.empty(), false);
    s = WavWriteSpec{};
    s.channels = 0;
    HRP_CHECK_EQ(w.open(fixture_path("hrp_ww_bad.wav"), s, &err), false);
    s = WavWriteSpec{};
    s.sample_rate = 0;
    HRP_CHECK_EQ(w.open(fixture_path("hrp_ww_bad.wav"), s, &err), false);
    // 有效位少于容器位宽只支持 32 位容器（24-in-32）
    s = WavWriteSpec{};
    s.bits = 24;
    s.valid_bits = 20;
    HRP_CHECK_EQ(w.open(fixture_path("hrp_ww_bad.wav"), s, &err), false);
    HRP_CHECK_EQ(err.find("32 位容器") != std::string::npos, true);
}
