// DoP 播放源的判据（M4-U4 播放侧）
//
// 核心主张（整套复用的前提）：
//   **DoP 的 24 位字 → double（v/2^23）→ 量化回 24 位 == 原来那些字**（逐字节）
//   因为量化器对 24 位整数是**精确往返**的（WAV 写出去读回来逐字节相同，就是靠这个）。
//   ⇒ 所以 DoP 可以**直接走现有 PCM 输出路径**，不需要新的输出 API。
//
// 牙：
//   · **漏掉符号扩展** ⇒ 负的 24 位字会变成巨大的正数 ⇒ 往返对不上 ⇒ 被抓 ✓
//   · 载体率/位深写成 DSD 率/1 位 ⇒ 断言失败 ✓

#include "test_framework.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include <hrp/dsf_dop_reader.hpp>
#include <hrp/dop_stream.hpp>
#include <hrp/pcm_format.hpp>

using hrp::io::DsfDopReader;
using hrp::io::DsfDopStream;

namespace {

std::string find_generated(const char* name) {
    const char* pre[] = {"res/waves/dsd/", "../res/waves/dsd/", "../../res/waves/dsd/"};
    for (const char* p : pre) {
        const std::string s = std::string(p) + name;
        std::error_code ec;
        if (std::filesystem::exists(s, ec)) { return s; }
    }
    return {};
}

std::string fixture_dir() {
    const std::filesystem::path d = std::filesystem::current_path() / "sp_test_fixtures";
    std::error_code ec;
    std::filesystem::create_directories(d, ec);
    return d.string();
}

// 合成 DSF：每通道 1 整块 + 0 尾巴；ic0/ic1 是填充字节（用来造负数载荷）
std::string build_dsf(std::uint8_t ic0, std::uint8_t ic1) {
    const unsigned block = 4096;
    const std::uint64_t samples = static_cast<std::uint64_t>(block) * 8ull;
    std::vector<std::uint8_t> data;
    data.insert(data.end(), block, ic0);
    data.insert(data.end(), block, ic1);
    std::vector<std::uint8_t> f;
    auto u32 = [&](std::uint32_t x) { for (int i = 0; i < 4; ++i) { f.push_back(static_cast<std::uint8_t>((x >> (8 * i)) & 0xFF)); } };
    auto u64 = [&](std::uint64_t x) { for (int i = 0; i < 8; ++i) { f.push_back(static_cast<std::uint8_t>((x >> (8 * i)) & 0xFF)); } };
    f.insert(f.end(), {'D', 'S', 'D', ' '});
    u64(28); u64(28 + 52 + 12 + data.size()); u64(0);
    f.insert(f.end(), {'f', 'm', 't', ' '});
    u64(52);
    u32(1); u32(0); u32(2); u32(2); u32(2822400); u32(1); u64(samples); u32(block); u32(0);
    f.insert(f.end(), {'d', 'a', 't', 'a'});
    u64(12 + data.size());
    f.insert(f.end(), data.begin(), data.end());
    return std::string(reinterpret_cast<const char*>(f.data()), f.size());
}

std::string write_fixture(const char* name, const std::string& bytes) {
    const std::string p = (std::filesystem::path(fixture_dir()) / name).string();
    std::FILE* fp = std::fopen(p.c_str(), "wb");
    if (fp == nullptr) { return {}; }
    std::fwrite(bytes.data(), 1, bytes.size(), fp);
    std::fclose(fp);
    return p;
}

// 读 N 帧 DoP 字（原样），再走 DoP 源解成 double、量化回 24 位，逐字节比对
bool roundtrip_matches(const std::string& path, std::size_t frames, std::string* why) {
    DsfDopStream stream;
    std::string err;
    if (!stream.open(path, &err)) { *why = "DsfDopStream.open: " + err; return false; }
    const unsigned ch = stream.channels();
    std::vector<std::uint8_t> words(frames * ch * 3u, 0);
    const std::size_t got = stream.read(words.data(), frames);
    if (got == 0) { *why = "no words"; return false; }

    DsfDopReader reader;
    if (!reader.open(path, &err)) { *why = "DsfDopReader.open: " + err; return false; }
    hrp::dsp::ChannelBuffer buf(ch, got);
    const std::size_t got2 = reader.read_frames(buf, got);
    if (got2 != got) { *why = "frame count mismatch"; return false; }

    for (std::size_t f = 0; f < got; ++f) {
        for (unsigned c = 0; c < ch; ++c) {
            const double v = buf.channel(c)[f];
            const std::int32_t back = static_cast<std::int32_t>(hrp::io::quantize_sample(v, 24, 0));
            const std::uint8_t* w = words.data() + (f * ch + c) * 3u;
            const std::int32_t want = static_cast<std::int32_t>(
                static_cast<std::uint32_t>(w[0]) | (static_cast<std::uint32_t>(w[1]) << 8) |
                (static_cast<std::uint32_t>(w[2]) << 16));
            const std::int32_t want_s = (want & 0x800000) ? (want | static_cast<std::int32_t>(0xFF000000u)) : want;
            if (back != want_s) {
                *why = "roundtrip mismatch at frame " + std::to_string(f);
                return false;
            }
        }
    }
    return true;
}

}  // namespace

HRP_TEST(dsf_dop_reader_carrier_rate_and_bits) {
    const std::string p = find_generated("dsd64_square.dsf");
    if (p.empty()) { std::printf("  [skip] 先生成已知模式\n"); return; }
    DsfDopReader r;
    std::string err;
    HRP_CHECK_EQ(r.open(p, &err), true);
    HRP_CHECK_EQ(r.rate(), 176400u);        // ★ 载体率，不是 2,822,400 ★
    HRP_CHECK_EQ(r.bits(), 24u);            // ★ DoP 字宽，不是 1 位 ★
    HRP_CHECK_EQ(r.channels(), 2u);
    HRP_CHECK_EQ(r.frame_count_known(), true);
    HRP_CHECK_EQ(r.total_frames() > 0, true);
    HRP_CHECK_EQ(r.note().find("不得重采样") != std::string::npos, true);
}

HRP_TEST(dsf_dop_reader_roundtrip_through_quantizer) {
    // ★ 核心主张：DoP 字 → double → 量化 ⇒ 逐字节相同（这是"复用现有输出路径"的全部依据）★
    const std::string p = find_generated("dsd64_square.dsf");
    if (p.empty()) { std::printf("  [skip] 先生成已知模式\n"); return; }
    std::string why;
    HRP_CHECK_EQ(roundtrip_matches(p, 4096, &why), true);
    if (!why.empty()) { std::printf("  [why] %s\n", why.c_str()); }
}

HRP_TEST(dsf_dop_reader_handles_negative_words) {
    // ★ 牙：载荷 0x80/0x00 ⇒ 24 位字为负数 ⇒ 漏符号扩展就会往返失败 ★
    const std::string p = write_fixture("hrp_dop_neg.dsf", build_dsf(0x80, 0x00));
    std::string why;
    HRP_CHECK_EQ(roundtrip_matches(p, 512, &why), true);
    if (!why.empty()) { std::printf("  [why] %s\n", why.c_str()); }
    std::error_code ec;
    std::filesystem::remove(p, ec);
}

HRP_TEST(dsf_dop_reader_rejects_non_dsf) {
    DsfDopReader r;
    std::string err;
    HRP_CHECK_EQ(r.open("build/__definitely_missing__.dsf", &err), false);
    HRP_CHECK_EQ(err.empty(), false);
}
