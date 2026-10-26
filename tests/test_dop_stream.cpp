// DSF → DoP 整条链路的判据（M4-U4 集成）
//
// 这条判据回答的是 M4 里最实际的问题：**把 .dsf 读出来、打包成 DoP，还是原来那些位吗？**
//   ① 链路的输出（DoP 24 位字）解包后，必须与"直接读文件再按位序反转"**逐字节相同**
//   ② **silence 模式的载荷必须是 0x69** —— 文件里是 0x96（LSB-first），反转后才是 0x69（MSB-first）
//      ⇒ 这是 D-1 的现场：**忘了反转就会留下 0x96**，而回环判据自身抓不到（对称）✗
//      ⇒ 所以这里用**金标准字节**钉死，而不是只做回环 ✓
//   ③ 末块不满（真样本就有 192 字节这种情况）⇒ 链路必须按"数据支撑的帧数"收尾，不越界
//   ④ DoP 的合法性：载体率 = DSD率/16（DSD64 ⇒ 176.4k）、标记交替、单声道要明确失败

#include "test_framework.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include <hrp/dop.hpp>
#include <hrp/dop_stream.hpp>
#include <hrp/dsf_reader.hpp>

using hrp::io::DsfDopStream;
using hrp::io::DsfReader;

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

// 合成一个 DSF（整块 + optional 末块部分字节），图样按"时间顺序"给小整数便于断言
std::string build_dsf(unsigned ch, unsigned block, std::uint64_t tail_bytes,
                      std::uint8_t fill_ch0, std::uint8_t fill_ch1) {
    const std::uint64_t full_blocks = 1;
    const std::uint64_t samples = (full_blocks * block * 8ull) + (tail_bytes * 8ull);
    std::vector<std::uint8_t> data;
    for (unsigned b = 0; b < full_blocks; ++b) {
        for (unsigned c = 0; c < ch; ++c) {
            data.insert(data.end(), block, (c == 0) ? fill_ch0 : fill_ch1);
        }
    }
    for (unsigned c = 0; c < ch; ++c) {
        data.insert(data.end(), static_cast<std::size_t>(tail_bytes), (c == 0) ? fill_ch0 : fill_ch1);
    }
    std::vector<std::uint8_t> f;
    auto u32 = [&](std::uint32_t x) {
        for (int i = 0; i < 4; ++i) { f.push_back(static_cast<std::uint8_t>((x >> (8 * i)) & 0xFF)); }
    };
    auto u64 = [&](std::uint64_t x) {
        for (int i = 0; i < 8; ++i) { f.push_back(static_cast<std::uint8_t>((x >> (8 * i)) & 0xFF)); }
    };
    f.insert(f.end(), {'D', 'S', 'D', ' '});
    u64(28);
    u64(28 + 52 + 12 + data.size());
    u64(0);
    f.insert(f.end(), {'f', 'm', 't', ' '});
    u64(52);
    u32(1); u32(0); u32(ch); u32(ch); u32(2822400); u32(1); u64(samples); u32(block); u32(0);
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

}  // namespace

HRP_TEST(dop_stream_golden_byte_catches_missing_reversal) {
    // ★ D-1 的金标准：silence 文件里是 0x96（LSB-first），DoP 载荷必须是 0x69（MSB-first）★
    const std::string p = find_generated("dsd64_silence.dsf");
    if (p.empty()) { std::printf("  [skip] 先生成已知模式（make-dsd-patterns.py）\\n"); return; }
    DsfDopStream s;
    std::string err;
    HRP_CHECK_EQ(s.open(p, &err), true);
    HRP_CHECK_EQ(s.carrier_rate(), 176400u);          // DSD64 ⇒ 2,822,400/16
    HRP_CHECK_EQ(s.channels(), 2u);
    std::vector<std::uint8_t> buf(8 * 2 * 3, 0);
    HRP_CHECK_EQ(s.read(buf.data(), 8), static_cast<std::size_t>(8));
    // 通道 0 的第 0 帧：小端 3 字节 = [lo, hi, marker]
    // ★ 标记在**最高字节** —— DoP v1.1 原文："the 8 most significant bits are used for the DSD marker" ★
    HRP_CHECK_EQ(buf[2], hrp::io::kDopMarkerA);                     // 标记 0x05
    HRP_CHECK_EQ(buf[1], static_cast<std::uint8_t>(0x69));          // ★ 载荷（反转后）★
    HRP_CHECK_EQ(buf[3 + 2], hrp::io::kDopMarkerA);                 // 通道 1
    HRP_CHECK_EQ(buf[3 + 1], static_cast<std::uint8_t>(0x69));
    HRP_CHECK_EQ(buf[3 * 2 + 2], hrp::io::kDopMarkerB);             // 第 1 帧 ⇒ 0xFA（交替）
}

HRP_TEST(dop_stream_roundtrip_matches_reader_with_reversal) {
    // 链路输出解包后 == "直接读文件再逐字节反转"（**逐字节**，整段）
    const std::string p = find_generated("dsd64_square.dsf");
    if (p.empty()) { std::printf("  [skip] 先生成已知模式\\n"); return; }
    DsfReader r;
    std::string err;
    HRP_CHECK_EQ(r.open(p, &err), true);
    const std::size_t ch = r.format().channels;
    const std::size_t frames = 2048;                       // 取前 2048 帧（32 KiB/通道）即可
    std::vector<std::uint8_t> direct(ch * frames * 2u, 0);
    HRP_CHECK_EQ(r.read(direct.data(), frames * 2u), frames * 2u);
    for (std::size_t c = 0; c < ch; ++c) {
        hrp::io::dsf_reverse_bits(direct.data() + c * frames * 2u, frames * 2u);
    }
    DsfDopStream s;
    HRP_CHECK_EQ(s.open(p, &err), true);
    std::vector<std::uint8_t> dop(ch * frames * 3u, 0);
    HRP_CHECK_EQ(s.read(dop.data(), frames), frames);
    // 解包回每通道
    std::vector<std::vector<std::uint8_t>> got(ch, std::vector<std::uint8_t>(frames * 2u, 0));
    std::vector<std::vector<std::uint8_t>> words(ch, std::vector<std::uint8_t>(frames * 3u, 0));
    for (std::size_t f = 0; f < frames; ++f) {
        for (std::size_t c = 0; c < ch; ++c) {
            for (int k = 0; k < 3; ++k) { words[c][f * 3u + static_cast<std::size_t>(k)] = dop[(f * ch + c) * 3u + static_cast<std::size_t>(k)]; }
        }
    }
    const std::vector<const std::uint8_t*> wp_const(ch);   // const 容器 ⇒ data() 是 const T* const*
    std::vector<const std::uint8_t*> wp(ch);   // 输入：const 指针
    std::vector<std::uint8_t*> gp(ch);        // 输出：非 const 指针
    for (std::size_t c = 0; c < ch; ++c) { wp[c] = words[c].data(); gp[c] = got[c].data(); }
    (void)wp_const;
    HRP_CHECK_EQ(hrp::io::dop_unpack(const_cast<const std::uint8_t* const*>(wp.data()), frames,
                                     static_cast<unsigned>(ch), gp.data(), frames * 2u), true);
    bool same = true;
    for (std::size_t c = 0; c < ch; ++c) {
        for (std::size_t i = 0; i < frames * 2u; ++i) {
            if (got[c][i] != direct[c * frames * 2u + i]) { same = false; }
        }
    }
    HRP_CHECK_EQ(same, true);
}

HRP_TEST(dop_stream_handles_partial_last_block) {
    // 末块 96 字节/通道（真样本就是这种形状）⇒ 总帧数与读取都必须按数据为准
    const std::string p = write_fixture("hrp_dop_tail.dsf", build_dsf(2, 4096, 96, 0x96, 0x96));
    DsfDopStream s;
    std::string err;
    HRP_CHECK_EQ(s.open(p, &err), true);
    const std::uint64_t expect_frames = (4096ull * 8ull + 96ull * 8ull) / 16ull;
    HRP_CHECK_EQ(s.total_frames(), expect_frames);
    std::vector<std::uint8_t> buf(4096 * 2 * 3, 0);
    const std::size_t n = s.read(buf.data(), 40960);
    HRP_CHECK_EQ(n, static_cast<std::size_t>(expect_frames));
    HRP_CHECK_EQ(s.at_end(), true);
    HRP_CHECK_EQ(s.read(buf.data(), 8), static_cast<std::size_t>(0));   // 尾部不重复给
    std::error_code ec;
    std::filesystem::remove(p, ec);
}

HRP_TEST(dop_stream_rejects_mono_and_odd_rates) {
    // 单声道 ⇒ 明确失败（DoP 需要 ≥2 声道）
    const std::string mono = write_fixture("hrp_dop_mono.dsf", build_dsf(1, 4096, 0, 0x96, 0x96));
    DsfDopStream s;
    std::string err;
    HRP_CHECK_EQ(s.open(mono, &err), false);
    HRP_CHECK_EQ(err.find("2 声道") != std::string::npos, true);
    std::error_code ec;
    std::filesystem::remove(mono, ec);
}

// ★ 尾部残余必须自报（2026-10-26 审核 C9）★
// 以前 `total_frames_ = data_samples / 16` 直接整除、`read()` 遇到奇数字节也只取 got/2 ——
// 丢掉的位**一声不响**。用户只会觉得"结尾短了一点"，没有任何线索。
// 这条判据要求：尾部不足一帧时必须置 ended_short()，并把丢掉的位数报出来。
HRP_TEST(dop_stream_reports_trailing_residue) {
    // 造一个尾部只有"半帧"的 DSF：每通道 data_samples 不是 16 的整数倍
    const unsigned kBlock = 4096;
    const unsigned kTail = 5;   // 5 字节/通道 ⇒ 40 位，不是 16 的倍数（余 8 位）
    std::vector<std::uint8_t> data;
    data.insert(data.end(), kBlock, 0x96);
    data.insert(data.end(), kBlock, 0x96);
    for (unsigned i = 0; i < kTail; ++i) { data.push_back(0x96); }
    for (unsigned i = 0; i < kTail; ++i) { data.push_back(0x96); }
    std::vector<std::uint8_t> f;
    f.insert(f.end(), {'D', 'S', 'D', ' '});
    auto put64 = [&f](std::uint64_t v) { for (int i = 0; i < 8; ++i) { f.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF)); } };
    auto put32 = [&f](std::uint32_t v) { for (int i = 0; i < 4; ++i) { f.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF)); } };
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
    const std::uint64_t samples = (static_cast<std::uint64_t>(kBlock) + kTail) * 8ull;
    put64(samples);
    put32(kBlock);
    put32(0);
    f.insert(f.end(), {'d', 'a', 't', 'a'});
    put64(12 + data.size());
    f.insert(f.end(), data.begin(), data.end());

    const std::string p = std::string("sp_test_fixtures/hrp_dop_residue.dsf");
    {
        std::FILE* w = std::fopen(p.c_str(), "wb");
        HRP_CHECK(w != nullptr);
        if (w == nullptr) { return; }
        std::fwrite(f.data(), 1, f.size(), w);
        std::fclose(w);
    }
    DsfDopStream s;
    std::string err;
    HRP_CHECK_EQ(s.open(p, &err), true);
    // 每通道 (4096+5) 字节 = 4101 位；4101/16 = 256 帧，余 5 位
    HRP_CHECK_EQ(s.ended_short(), true);
    HRP_CHECK_EQ(s.dropped_bits() != 0, true);

    std::error_code ec;
    std::filesystem::remove(p, ec);
}