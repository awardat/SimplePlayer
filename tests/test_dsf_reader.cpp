// DSF 解析器的判据（M4 第一步）
//
// 三件事必须被钉住：
//   ① **按块交错**要读对：文件里是 `ch0 的 4096 字节 → ch1 的 4096 字节`，
//      读出来必须变成 `[ch0 连续][ch1 连续]` —— 按逐样本读会得到**完全错误的波形**，而它
//      "不报错、不欠载"，是最典型的一类静默错误（计划 §8.3 D-2 同族）。
//   ② **真样本的现实情况**：`data` 块可能比"样本数×通道÷8"多出尾部字节（实测 192），
//      文件末尾还可能有 ID3 ⇒ 以块为准、尾巴跳过并自报、不能越界读。
//   ③ **坏文件必须明确失败**（magic 错、块长度错、样本数不对齐、截断）。

#include "test_framework.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include <hrp/dsf_reader.hpp>

using hrp::io::DsfFormat;
using hrp::io::DsfReader;

namespace {

std::string fixture_path(const char* name) {
    const std::filesystem::path d = std::filesystem::current_path() / "sp_test_fixtures";
    std::error_code ec;
    std::filesystem::create_directories(d, ec);
    return (d / name).string();
}

void put_u32(std::vector<std::uint8_t>& v, std::uint32_t x) {
    v.push_back(static_cast<std::uint8_t>(x & 0xFF));
    v.push_back(static_cast<std::uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<std::uint8_t>((x >> 16) & 0xFF));
    v.push_back(static_cast<std::uint8_t>((x >> 24) & 0xFF));
}
void put_u64(std::vector<std::uint8_t>& v, std::uint64_t x) {
    put_u32(v, static_cast<std::uint32_t>(x & 0xFFFFFFFFull));
    put_u32(v, static_cast<std::uint32_t>((x >> 32) & 0xFFFFFFFFull));
}

// 合成一个 DSF：ch0 全 0xA5、ch1 全 0x5A、1 个块/通道（= block*8 个 1 位样本/通道）
// extra_tail：在 data 块里额外塞多少字节（模拟真样本的"尾巴"）
// sample_override：非 0 时用它替换头里的每通道样本数（用来造"不对齐"的坏文件）
// bad_magic：把 DSD 标识写坏
std::string build_dsf(unsigned channels, unsigned block, std::uint64_t extra_tail,
                      std::uint64_t sample_override, bool bad_magic, unsigned blocks = 1) {
    const std::uint64_t samples = (sample_override != 0)
                                      ? sample_override
                                      : static_cast<std::uint64_t>(block) * 8u * blocks;
    std::vector<std::uint8_t> data;
    // 每块用不同图样（块 0 = 0xA5/0x5A，块 1 = 0xA6/0x5B …）⇒ 跨块去交错才真被测到 ✓
    for (unsigned b = 0; b < blocks; ++b) {
        for (unsigned c = 0; c < channels; ++c) {
            const std::uint8_t v = static_cast<std::uint8_t>(((c == 0) ? 0xA5 : 0x5A) + b);
            data.insert(data.end(), block, v);
        }
    }
    data.insert(data.end(), static_cast<std::size_t>(extra_tail), 0x00);

    std::vector<std::uint8_t> f;
    f.insert(f.end(), {'D', 'S', 'D', ' '});
    put_u64(f, 28);                                     // DSD 块长度
    const std::uint64_t total = 28 + 52 + 12 + data.size();
    put_u64(f, total);                                  // 文件总长
    put_u64(f, 0);                                      // 无元数据
    f.insert(f.end(), {'f', 'm', 't', ' '});
    put_u64(f, 52);
    put_u32(f, 1);                                      // 版本
    put_u32(f, 0);                                      // 格式 ID
    put_u32(f, channels);                               // 通道类型（2 = stereo）
    put_u32(f, channels);
    put_u32(f, 2822400);                                // DSD64
    put_u32(f, 1);                                      // 每样本 1 位
    put_u64(f, samples);
    put_u32(f, block);
    put_u32(f, 0);                                      // 保留
    f.insert(f.end(), {'d', 'a', 't', 'a'});
    put_u64(f, 12 + data.size());
    f.insert(f.end(), data.begin(), data.end());
    if (bad_magic) { f[0] = 'X'; }
    return std::string(reinterpret_cast<const char*>(f.data()), f.size());
}

std::string write_fixture(const char* name, const std::string& bytes) {
    const std::string p = fixture_path(name);
    std::FILE* fp = std::fopen(p.c_str(), "wb");
    if (fp == nullptr) { return {}; }
    std::fwrite(bytes.data(), 1, bytes.size(), fp);
    std::fclose(fp);
    return p;
}

}  // namespace

HRP_TEST(dsf_reader_deinterleaves_blocks_per_channel) {
    // ★ 核心判据：按块交错必须去交错成"每通道连续" ★
    // 若实现按"逐样本"读（或漏掉块偏移），这里读到的 ch1 会变成 ch0 的重复/交错错位 ⇒ 必然不等 ✓
    const std::string p = write_fixture("hrp_dsf_basic.dsf", build_dsf(2, 4096, 0, 0, false));
    HRP_CHECK_EQ(p.empty(), false);
    DsfReader r;
    std::string err;
    HRP_CHECK_EQ(r.open(p, &err), true);
    HRP_CHECK_EQ(r.format().channels, 2u);
    HRP_CHECK_EQ(r.format().dsd_rate, 2822400u);
    HRP_CHECK_EQ(r.format().bits_per_sample, 1u);
    HRP_CHECK_EQ(r.format().block_size, 4096u);
    HRP_CHECK_EQ(r.format().blocks, static_cast<std::uint64_t>(1));
    HRP_CHECK_EQ(r.format().leftover_bytes, static_cast<std::uint64_t>(0));
    HRP_CHECK_EQ(r.format().dsd_multiple_of_44k1(), 64u);   // DSD64

    std::vector<std::uint8_t> dst(4096 * 2, 0);
    const std::size_t got = r.read(dst.data(), 4096);
    HRP_CHECK_EQ(got, static_cast<std::size_t>(4096));
    bool ch0_ok = true;
    bool ch1_ok = true;
    for (std::size_t i = 0; i < 4096; ++i) {
        if (dst[i] != 0xA5) { ch0_ok = false; }
        if (dst[4096 + i] != 0x5A) { ch1_ok = false; }
    }
    HRP_CHECK_EQ(ch0_ok, true);
    HRP_CHECK_EQ(ch1_ok, true);
    HRP_CHECK_EQ(r.read(dst.data(), 4096), static_cast<std::size_t>(0));   // 已读完
    std::error_code ec;
    std::filesystem::remove(p, ec);
}

HRP_TEST(dsf_reader_reports_and_skips_trailing_bytes) {
    // 真样本的实测几何就是这一种：data 块 = 整块 + 最后一块的"部分字节"（实测 96 字节/通道）。
    // 这里造 192 字节尾巴（= 2 通道 × 96）⇒ 必须被识别为"不完整的最后一块"，而不是当整块读 ✓
    const std::string p = write_fixture("hrp_dsf_tail.dsf", build_dsf(2, 4096, 192, 0, false));
    DsfReader r;
    std::string err;
    HRP_CHECK_EQ(r.open(p, &err), true);
    HRP_CHECK_EQ(r.format().blocks, static_cast<std::uint64_t>(2));      // 1 整块 + 1 部分块
    HRP_CHECK_EQ(r.format().partial_bytes, static_cast<std::uint64_t>(96));
    HRP_CHECK_EQ(r.format().data_samples, static_cast<std::uint64_t>(4096ull * 8ull + 96ull * 8ull));
    HRP_CHECK_EQ(r.format().sample_count_matches, false);                // 头里还是 32768 ⇒ 不一致 ✓
    std::vector<std::uint8_t> dst(4096 * 2, 0);
    HRP_CHECK_EQ(r.read(dst.data(), 4096), static_cast<std::size_t>(4096));   // 整块
    HRP_CHECK_EQ(r.read(dst.data(), 4096), static_cast<std::size_t>(96));     // 部分块
    HRP_CHECK_EQ(r.read(dst.data(), 4096), static_cast<std::size_t>(0));
    std::error_code ec;
    std::filesystem::remove(p, ec);
}

// ★ 尾块不满时**每个通道**都要对（2026-10-26 审核 C1 的守卫）★
// 被修的缺陷：两个播放器都把"请求的 frames"当通道步长，而 `DsfReader::read` 的布局是按
// **实读的 got**。尾部 got < frames 时，通道 1 读到上一块残留 ⇒ 每首 DSD 曲尾右声道错一段。
//
// 这条用例之所以能咬住它：夹具的**尾部每通道图样不同**（ch0 递增 0xA0+i、ch1 递增 0x50+i）。
// 只用一个 0x00 尾巴是抓不到的 —— 任何步长偏移在"全零"上都看起来一样（我第一版就犯了这个错）。
std::string build_dsf_tail2(unsigned block, unsigned tail_per_ch) {
    std::vector<std::uint8_t> data;
    // 1 个整块：ch0 = 0xA5、ch1 = 0x5A
    data.insert(data.end(), block, static_cast<std::uint8_t>(0xA5));
    data.insert(data.end(), block, static_cast<std::uint8_t>(0x5A));
    // 尾部：每通道**不同**图样（这是能分辨步长的关键）
    for (unsigned i = 0; i < tail_per_ch; ++i) {
        data.push_back(static_cast<std::uint8_t>(0xA0u + (i & 0x0Fu)));
    }
    for (unsigned i = 0; i < tail_per_ch; ++i) {
        data.push_back(static_cast<std::uint8_t>(0x50u + (i & 0x0Fu)));
    }
    std::vector<std::uint8_t> f;
    f.insert(f.end(), {'D', 'S', 'D', ' '});
    put_u64(f, 28);
    put_u64(f, 28 + 52 + 12 + data.size());
    put_u64(f, 0);
    f.insert(f.end(), {'f', 'm', 't', ' '});
    put_u64(f, 52);
    put_u32(f, 1);
    put_u32(f, 0);
    put_u32(f, 2);
    put_u32(f, 2);
    put_u32(f, 2822400);
    put_u32(f, 1);
    put_u64(f, (static_cast<std::uint64_t>(block) + tail_per_ch) * 8ull);
    put_u32(f, block);
    put_u32(f, 0);
    f.insert(f.end(), {'d', 'a', 't', 'a'});
    put_u64(f, 12 + data.size());
    f.insert(f.end(), data.begin(), data.end());
    return write_fixture("hrp_dsf_tail2.dsf", std::string(f.begin(), f.end()));
}

HRP_TEST(dsf_reader_tail_chunk_is_correct_per_channel) {
    const unsigned kBlock = 4096;
    const unsigned kTail = 96;
    const std::string p = build_dsf_tail2(kBlock, kTail);
    DsfReader r;
    std::string err;
    HRP_CHECK_EQ(r.open(p, &err), true);

    std::vector<std::uint8_t> raw(2 * kBlock, 0xEE);   // 0xEE 哨兵：读错位置就会露出来
    HRP_CHECK_EQ(r.read(raw.data(), kBlock), static_cast<std::size_t>(kBlock));   // 整块
    const std::size_t got = r.read(raw.data(), kBlock);                          // 末块（不满）
    HRP_CHECK_EQ(got, static_cast<std::size_t>(kTail));

    // 摊通道：必须走库函数（规则可执行，不靠注释）
    std::vector<std::uint8_t> ch0(kBlock, 0xEE), ch1(kBlock, 0xEE);
    std::uint8_t* dst[2] = {ch0.data(), ch1.data()};
    hrp::io::dsf_scatter_channels(dst, raw.data(), got, 2);

    // ① 两通道都必须是**自己的**尾部图样（不是 0xEE、不是对方的图样）
    for (std::size_t i = 0; i < got; ++i) {
        HRP_CHECK_EQ(ch0[i], static_cast<std::uint8_t>(0xA0u + (i & 0x0Fu)));
        HRP_CHECK_EQ(ch1[i], static_cast<std::uint8_t>(0x50u + (i & 0x0Fu)));
    }
    // ② 只写 got 字节，不许越写
    for (std::size_t i = got; i < kBlock; ++i) {
        HRP_CHECK_EQ(ch0[i], 0xEE);
        HRP_CHECK_EQ(ch1[i], 0xEE);
    }

    std::error_code ec;
    std::filesystem::remove(p, ec);
}
HRP_TEST(dsf_reader_accepts_multiple_blocks) {
    // 两块/通道，每块图样不同 ⇒ 块交错的偏移公式必须跨块也对：
    //   (byte_index/block)*block*ch + c*block + in_block ✓
    const std::string p = write_fixture("hrp_dsf_two_blocks.dsf", build_dsf(2, 4096, 0, 0, false, 2));
    DsfReader r;
    std::string err;
    HRP_CHECK_EQ(r.open(p, &err), true);
    HRP_CHECK_EQ(r.format().blocks, static_cast<std::uint64_t>(2));
    std::vector<std::uint8_t> dst(4096 * 2, 0);
    HRP_CHECK_EQ(r.read(dst.data(), 4096), static_cast<std::size_t>(4096));
    HRP_CHECK_EQ(dst[0], static_cast<std::uint8_t>(0xA5));      // 块 0 / ch0
    HRP_CHECK_EQ(dst[4096], static_cast<std::uint8_t>(0x5A));   // 块 0 / ch1
    HRP_CHECK_EQ(r.read(dst.data(), 4096), static_cast<std::size_t>(4096));
    HRP_CHECK_EQ(dst[0], static_cast<std::uint8_t>(0xA6));      // 块 1 / ch0 ✓
    HRP_CHECK_EQ(dst[4096], static_cast<std::uint8_t>(0x5B));   // 块 1 / ch1 ✓
    HRP_CHECK_EQ(r.read(dst.data(), 4096), static_cast<std::size_t>(0));
    std::error_code ec;
    std::filesystem::remove(p, ec);
}

HRP_TEST(dsf_reader_rejects_broken_files) {
    DsfReader r;
    std::string err;
    // magic 错
    const std::string p1 = write_fixture("hrp_dsf_badmagic.dsf", build_dsf(2, 4096, 0, 0, true));
    HRP_CHECK_EQ(r.open(p1, &err), false);
    HRP_CHECK_EQ(err.empty(), false);
    // data 块的尾部字节不能被通道数整除（3 通道 + 1 字节尾巴）
    const std::string p2 = write_fixture("hrp_dsf_ragged.dsf", build_dsf(3, 4096, 1, 0, false));
    HRP_CHECK_EQ(r.open(p2, &err), false);
    HRP_CHECK_EQ(err.find("通道数整除") != std::string::npos, true);
    // 截断（只剩 DSD 块）
    const std::string p3 = fixture_path("hrp_dsf_truncated.dsf");
    {
        std::FILE* fp = std::fopen(p3.c_str(), "wb");
        HRP_CHECK_EQ(fp != nullptr, true);
        const std::string head = build_dsf(2, 4096, 0, 0, false).substr(0, 28);
        std::fwrite(head.data(), 1, head.size(), fp);
        std::fclose(fp);
    }
    HRP_CHECK_EQ(r.open(p3, &err), false);
    std::error_code ec;
    std::filesystem::remove(p1, ec);
    std::filesystem::remove(p2, ec);
    std::filesystem::remove(p3, ec);
}

HRP_TEST(dsf_reader_reads_real_sample_header) {
    // 真样本（res 下那份）：只读头。**不断言硬编码的块数/样本数** ——
    // 实测发现该文件的 sample_count 与 data 块不一致（计划 §8.3-补）⇒ 只断言稳定事实 + 打印几何。
    const char* cands[] = {
        "res/05 - Symphony No. 4 in F minor, op. 36_ 1. Andante sostenuto - Moderato con anima.dsf",
        "../res/05 - Symphony No. 4 in F minor, op. 36_ 1. Andante sostenuto - Moderato con anima.dsf",
        "../../res/05 - Symphony No. 4 in F minor, op. 36_ 1. Andante sostenuto - Moderato con anima.dsf",
    };
    std::string found;
    for (const char* c : cands) {
        std::error_code ec;
        if (std::filesystem::exists(c, ec)) { found = c; break; }
    }
    if (found.empty()) {
        std::printf("  [skip] 真 DSF 样本不在预期位置（合成夹具已覆盖解析逻辑）\n");
        return;
    }
    DsfReader r;
    std::string err;
    const bool ok = r.open(found, &err);
    if (!ok) { std::printf("  [open 失败] %s\n", err.c_str()); }
    HRP_CHECK_EQ(ok, true);
    const DsfFormat& f = r.format();
    HRP_CHECK_EQ(f.channels, 2u);
    HRP_CHECK_EQ(f.dsd_rate, 2822400u);
    HRP_CHECK_EQ(f.dsd_multiple_of_44k1(), 64u);   // DSD64 / 44.1k 族
    HRP_CHECK_EQ(f.block_size, 4096u);
    HRP_CHECK_EQ(f.bits_per_sample, 1u);
    HRP_CHECK_EQ(f.valid(), true);
    std::printf("  [真样本] 头样本 %llu / 数据支撑 %llu（一致=%d） 块 %llu（末块 %llu 字节） 时长 %.2f 秒 元数据 %llu\n",
                static_cast<unsigned long long>(f.sample_count),
                static_cast<unsigned long long>(f.data_samples),
                f.sample_count_matches ? 1 : 0,
                static_cast<unsigned long long>(f.blocks),
                static_cast<unsigned long long>(f.partial_bytes),
                f.seconds(), static_cast<unsigned long long>(f.metadata_offset));
}

// ★ 非 ASCII 目录（用户实测 2026-10-23）★
// 现象：`.dsf` 放在 `...\DSD.古典\...` 里打不开，复制到纯 ASCII 路径就能放。
// 根因：DSF 读取器当初用 `std::fopen(path.c_str())` —— Windows 按 **ANSI 代码页**解释 UTF-8 路径，
//   任何非 ASCII 目录名都会变成乱码；WAV/FLAC 走 open_utf8_read（_wfopen）所以一直没事。
// 这条用例把它钉死：把合成 DSF 复制到**含中文的目录**再打开，必须成功。
HRP_TEST(dsf_reader_opens_non_ascii_path) {
    namespace fs = std::filesystem;
    const fs::path dir = fs::path("sp_test_fixtures") / hrp::core::utf8_to_wide("DSD.古典");
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path dst = dir / hrp::core::utf8_to_wide("中文名字.dsf");
    // 用一个已知正确的最小 DSF 造夹具（与 dsf_reader_rejects_broken_files 同源的写法）
    {
        std::FILE* f = hrp::core::open_utf8_write(dst.string());
        HRP_CHECK(f != nullptr);
        if (f == nullptr) { return; }
        // DSD chunk（28 字节）
        const char dsd_id[4] = {'D', 'S', 'D', ' '};
        std::fwrite(dsd_id, 1, 4, f);
        const std::uint64_t chunk_size = 28;
        std::fwrite(&chunk_size, 8, 1, f);
        const std::uint64_t file_size = 0;   // 不校验
        std::fwrite(&file_size, 8, 1, f);
        const std::uint64_t meta = 0;        // 无 ID3
        std::fwrite(&meta, 8, 1, f);
        // fmt chunk（52 字节）
        const char fmt_id[4] = {'f', 'm', 't', ' '};
        std::fwrite(fmt_id, 1, 4, f);
        const std::uint64_t fmt_size = 52;
        std::fwrite(&fmt_size, 8, 1, f);
        const std::uint32_t version = 1;
        std::fwrite(&version, 4, 1, f);
        const std::uint32_t format_id = 0;   // DSD raw
        std::fwrite(&format_id, 4, 1, f);
        const std::uint32_t channel_type = 2;
        std::fwrite(&channel_type, 4, 1, f);
        const std::uint32_t channel_num = 2;
        std::fwrite(&channel_num, 4, 1, f);
        const std::uint32_t sampling_freq = 2822400;
        std::fwrite(&sampling_freq, 4, 1, f);
        const std::uint32_t bits = 1;
        std::fwrite(&bits, 4, 1, f);
        const std::uint64_t sample_count = 4096 * 8;   // 一个整块
        std::fwrite(&sample_count, 8, 1, f);
        const std::uint32_t block_size = 4096;
        std::fwrite(&block_size, 4, 1, f);
        const std::uint32_t reserved = 0;
        std::fwrite(&reserved, 4, 1, f);
        // data chunk（12 + 一个整块）
        const char data_id[4] = {'d', 'a', 't', 'a'};
        std::fwrite(data_id, 1, 4, f);
        const std::uint64_t data_size = 12 + 4096;
        std::fwrite(&data_size, 8, 1, f);
        std::vector<unsigned char> block(4096, 0x69);
        std::fwrite(block.data(), 1, block.size(), f);
        std::fclose(f);
    }
    DsfReader r;
    std::string err;
    const bool ok = r.open(dst.string(), &err);
    if (!ok) { std::printf("  [open 失败] %s\n", err.c_str()); }
    HRP_CHECK_EQ(ok, true);
    if (ok) {
        HRP_CHECK_EQ(r.format().channels, 2u);
        HRP_CHECK_EQ(r.format().dsd_rate, 2822400u);
        HRP_CHECK_EQ(r.format().block_size, 4096u);
    }
    fs::remove(dst, ec);
    fs::remove(dir, ec);
}
HRP_TEST(dsf_reader_matches_generated_known_patterns) {
    // ★ 跨实现对照：Python（tools/dev/make-dsd-patterns.py）写 → C++ DsfReader 读 ★
    // 同时把 **LSB-first 位序**（D-1 的坑）钉死：读出来的字节必须与"时间顺序"一致。
    // 文件是生成的（git 忽略）⇒ 找不到就跳过。
    auto find_file = [](const char* name) -> std::string {
        const char* pre[] = {"res/waves/dsd/", "../res/waves/dsd/", "../../res/waves/dsd/"};
        for (const char* p : pre) {
            std::string s = std::string(p) + name;
            std::error_code ec;
            if (std::filesystem::exists(s, ec)) { return s; }
        }
        return {};
    };
    // silence：时间序 01101001 循环 ⇒ LSB-first 的字节恒为 0x96
    // square ：32 个 1 然后 32 个 0 ⇒ 前 4 字节 0xFF、接着 4 字节 0x00
    // pulse  ：每 64 个样本 1 个 1（第 0 个）⇒ 每 8 字节的第一字节 = 0x01
    struct Case { const char* file; unsigned byte_index; std::uint8_t want; };
    const Case cases[] = {
        {"dsd64_silence.dsf", 0, 0x96},
        {"dsd64_silence.dsf", 1, 0x96},
        {"dsd64_square.dsf", 0, 0xFF},
        {"dsd64_square.dsf", 3, 0xFF},
        {"dsd64_square.dsf", 4, 0x00},
        {"dsd64_pulse.dsf", 0, 0x01},
        {"dsd64_pulse.dsf", 1, 0x00},
        {"dsd64_pulse.dsf", 8, 0x01},
    };
    int checked = 0;
    for (const Case& c : cases) {
        const std::string p = find_file(c.file);
        if (p.empty()) { continue; }
        DsfReader r;
        std::string err;
        HRP_CHECK_EQ(r.open(p, &err), true);
        HRP_CHECK_EQ(r.format().channels, 2u);
        HRP_CHECK_EQ(r.format().dsd_rate, 2822400u);
        HRP_CHECK_EQ(r.format().block_size, 4096u);
        HRP_CHECK_EQ(r.format().dsd_multiple_of_44k1(), 64u);
        HRP_CHECK_EQ(r.format().data_samples, r.format().sample_count);   // 生成的文件应一致 ✓
        std::vector<std::uint8_t> dst(16 * 2, 0);
        HRP_CHECK_EQ(r.read(dst.data(), 16), static_cast<std::size_t>(16));
        HRP_CHECK_EQ(dst[c.byte_index], c.want);          // ch0（去交错之后）
        HRP_CHECK_EQ(dst[16 + c.byte_index], c.want);     // ch1 同图样
        ++checked;
    }
    if (checked == 0) {
        std::printf("  [skip] 已知模式 DSF 未生成（先跑 tools/dev/make-dsd-patterns.py）\n");
    } else {
        std::printf("  [已知模式] 对照了 %d 个 (文件,字节) 断言 ✓\n", checked);
    }
}
