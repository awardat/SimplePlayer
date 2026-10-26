// FLAC 读取判据（M2）
//
// 三条（对应计划 §1 的 M2 行）：
//   a) **STREAMINFO MD5 一致** —— 解码出的样值按原位深打包后的字节流，其 MD5 必须等于
//      文件里记录的那个（MD5 的对象定义见 `tests/fixtures/README.md`，16/24/EXT-24/32 四形态实测钉住）
//   b) **24 位对齐** —— 实测 dr_flac 的 `s32` 输出已是"左对齐到 32 位容器"：
//      24 位文件低 8 位全 0、16 位文件低 16 位全 0。这条不成立，后面所有位精确对照都会错位
//   c) **损坏/不支持必须报错** —— 截断的文件、32 位 FLAC（dr_flac 的已知限制）都必须在
//      `open()` 时明确失败，**不能**静默返回 0 帧（那会变成"播 0 秒"）
//
// 夹具是入库只读素材（`tests/fixtures/`）；判据运行时**只读**它们，临时文件写 `sp_test_fixtures/`。

#include "test_framework.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <hrp/flac_reader.hpp>
#include <hrp/md5.hpp>
#include <hrp/utf8_path.hpp>

namespace {

// 夹具目录用**编译期绝对路径**（由 CMake 的 SP_FIXTURE_DIR 传入）：
// ctest 的工作目录是 build/，手动运行是调用者所在目录 —— 相对路径在两种方式下会指向
// 不同地方（这是"判据在本机能过、ctest 里挂"的经典来源）。
#ifndef SP_FIXTURE_DIR
#define SP_FIXTURE_DIR "tests/fixtures"
#endif
constexpr const char* kFixtureDir = SP_FIXTURE_DIR "/";

// 把交错 s32（左对齐）打包成"原始 PCM 字节流"：
// 16 位取高 16 位、24 位取高 24 位、32 位原样；**小端、交错、有符号**。
[[nodiscard]] std::vector<unsigned char> pack_pcm(const std::vector<std::int32_t>& s,
                                                  unsigned bits) {
    const std::size_t bytes_per = bits / 8u;
    std::vector<unsigned char> out(s.size() * bytes_per);
    for (std::size_t i = 0; i < s.size(); ++i) {
        const std::uint32_t u = static_cast<std::uint32_t>(s[i]);
        unsigned char* p = out.data() + i * bytes_per;
        if (bits == 16) {
            const std::uint32_t v = u >> 16;
            p[0] = static_cast<unsigned char>(v & 0xFFu);
            p[1] = static_cast<unsigned char>((v >> 8) & 0xFFu);
        } else if (bits == 24) {
            const std::uint32_t v = u >> 8;
            p[0] = static_cast<unsigned char>(v & 0xFFu);
            p[1] = static_cast<unsigned char>((v >> 8) & 0xFFu);
            p[2] = static_cast<unsigned char>((v >> 16) & 0xFFu);
        } else {
            p[0] = static_cast<unsigned char>(u & 0xFFu);
            p[1] = static_cast<unsigned char>((u >> 8) & 0xFFu);
            p[2] = static_cast<unsigned char>((u >> 16) & 0xFFu);
            p[3] = static_cast<unsigned char>((u >> 24) & 0xFFu);
        }
    }
    return out;
}

// 打开夹具并读全部帧（返回 false = 打开失败或读不满）
bool load_all(const char* name, hrp::io::FlacReader& reader, std::vector<std::int32_t>& samples,
              std::string& error) {
    if (!reader.open(std::string(kFixtureDir) + name, &error)) {
        return false;
    }
    const hrp::io::FlacFormat& f = reader.format();
    if (f.channels == 0 || f.frame_count == 0) {
        error = "帧数或通道数为 0";
        return false;
    }
    samples.assign(f.frame_count * f.channels, 0);
    const std::size_t got = reader.read_frames_s32(samples.data(), f.frame_count);
    samples.resize(got * f.channels);
    return got == f.frame_count;
}

}  // namespace

// 判据 a：解码结果打包后的 MD5 == STREAMINFO 里记录的 MD5
HRP_TEST(flac_md5_matches_streaminfo) {
    const char* names[] = {"fix_pcm16.flac", "fix_pcm24.flac", "fix_ext24.flac"};
    for (const char* name : names) {
        hrp::io::FlacReader reader;
        std::vector<std::int32_t> samples;
        std::string err;
        HRP_CHECK_EQ(load_all(name, reader, samples, err), true);
        const hrp::io::FlacFormat& f = reader.format();
        HRP_CHECK_EQ(f.md5_present, true);
        HRP_CHECK_EQ(f.frame_count > 0, true);

        const std::vector<unsigned char> pcm = pack_pcm(samples, f.bits_per_sample);
        unsigned char digest[16];
        hrp::core::Md5::hash(pcm.data(), pcm.size(), digest);
        const std::string computed = hrp::core::Md5::hex(digest);
        const std::string recorded = hrp::core::Md5::hex(f.md5.data());
        std::printf("    %s: bps=%u frames=%zu 算=%s 文件=%s\n", name, f.bits_per_sample,
                    f.frame_count, computed.c_str(), recorded.c_str());
        HRP_CHECK_EQ(std::memcmp(digest, f.md5.data(), 16) == 0, true);
    }
}

// 判据 b：s32 必须是"左对齐到 32 位容器"
HRP_TEST(flac_s32_is_left_aligned) {
    {
        hrp::io::FlacReader reader;
        std::vector<std::int32_t> samples;
        std::string err;
        HRP_CHECK_EQ(load_all("fix_pcm16.flac", reader, samples, err), true);
        HRP_CHECK_EQ(samples.empty(), false);
        for (const std::int32_t v : samples) {
            HRP_CHECK_EQ((static_cast<std::uint32_t>(v) & 0xFFFFu) == 0u, true);
        }
    }
    {
        hrp::io::FlacReader reader;
        std::vector<std::int32_t> samples;
        std::string err;
        HRP_CHECK_EQ(load_all("fix_pcm24.flac", reader, samples, err), true);
        HRP_CHECK_EQ(samples.empty(), false);
        for (const std::int32_t v : samples) {
            HRP_CHECK_EQ((static_cast<std::uint32_t>(v) & 0xFFu) == 0u, true);
        }
    }
}

// 判据 c-1：32 位 FLAC —— 要么能读（且 MD5 一致），要么**明确失败**
// 这条判据对"dr_flac 将来修好 32 位"是韧性的：两种结果都合法，唯独"静默 0 帧"不合法。
HRP_TEST(flac_32bit_either_decodes_or_fails_loudly) {
    hrp::io::FlacReader reader;
    std::string err;
    if (reader.open(std::string(kFixtureDir) + "fix_pcm32.flac", &err)) {
        std::vector<std::int32_t> samples;
        const hrp::io::FlacFormat& f = reader.format();
        samples.assign(f.frame_count * f.channels, 0);
        const std::size_t got = reader.read_frames_s32(samples.data(), f.frame_count);
        HRP_CHECK_EQ(got, f.frame_count);  // 能打开就必须读得满
        samples.resize(got * f.channels);
        const std::vector<unsigned char> pcm = pack_pcm(samples, f.bits_per_sample);
        unsigned char digest[16];
        hrp::core::Md5::hash(pcm.data(), pcm.size(), digest);
        std::printf("    （本版 dr_flac 已能解 32 位 FLAC）MD5 一致=%d\n",
                    std::memcmp(digest, f.md5.data(), 16) == 0 ? 1 : 0);
        HRP_CHECK_EQ(std::memcmp(digest, f.md5.data(), 16) == 0, true);
    } else {
        std::printf("    32 位 FLAC 明确失败（已知限制）：%s\n", err.c_str());
        HRP_CHECK(err.size() > 10);
        HRP_CHECK_EQ(reader.is_open(), false);  // 失败后必须关干净
    }
}

// 判据 c-2：截断的文件必须被发现（"打不开"或"读不满"，都不许当成完整文件）
HRP_TEST(flac_truncated_is_detected) {
    const std::string src = std::string(kFixtureDir) + "fix_pcm16.flac";
    std::string raw;
    HRP_CHECK_EQ(hrp::core::read_text_file_utf8(src, raw), true);
    HRP_CHECK_EQ(raw.size() > 1000, true);

    std::string truncated = raw.substr(0, raw.size() / 2);
    const std::string tmp = "sp_test_fixtures/flac_truncated.flac";
    HRP_CHECK_EQ(hrp::core::write_text_file_utf8(tmp, truncated), true);

    hrp::io::FlacReader reader;
    std::string err;
    if (!reader.open(tmp, &err)) {
        std::printf("    截断文件在 open 时被拒：%s\n", err.c_str());
        HRP_CHECK(err.size() > 0);
        return;
    }
    std::vector<std::int32_t> buf(64);
    const std::size_t got = reader.read_frames_s32(buf.data(), 16);
    std::printf("    截断文件 open 成功，但只读出 %zu 帧（原文件 3 帧）\n", got);
    HRP_CHECK_EQ(got < 3u, true);  // 读不满 ⇒ 上层能发现"没播完"
}

// 判据 c-3：非 FLAC 数据必须打不开（防止"任意文件都返回 0 帧"被当成可播）
HRP_TEST(flac_non_flac_is_rejected) {
    const std::string tmp = "sp_test_fixtures/not_a_flac.bin";
    HRP_CHECK_EQ(hrp::core::write_text_file_utf8(tmp, std::string(2048, 'x')), true);
    hrp::io::FlacReader reader;
    std::string err;
    HRP_CHECK_EQ(reader.open(tmp, &err), false);
    HRP_CHECK_EQ(err.size() > 0, true);
}

// ★ "声明帧数没读满"= 损坏/截断（2026-10-26 审核 C4）★
//
// 这是 dr_flac"静默跳过 CRC 坏帧"在**我们这一层**的唯一可判定信号：
// 帧 CRC 坏掉时 dr_flac 会 `continue`（third_party/dr_flac.h 三处），不向上报错，
// 于是 open 成功、读取正常结束、只是**少了几帧** —— 必须靠"声明 vs 实得"发现。
//
// 断言用审核报告实测的那组数字：12,828,396 帧的文件坏一个字节后只读到 12,824,300（少 4,096）。
HRP_TEST(flac_short_stream_predicate) {
    using hrp::io::flac_stream_ended_short;
    HRP_CHECK_EQ(flac_stream_ended_short(12824300, 12828396, true), true);   // 审核实测的那一组
    HRP_CHECK_EQ(flac_stream_ended_short(12828396, 12828396, true), false);  // 读满 ⇒ 正常
    HRP_CHECK_EQ(flac_stream_ended_short(0, 0, false), false);               // 声明未知 ⇒ 不臆断
    HRP_CHECK_EQ(flac_stream_ended_short(100, 0, false), false);             // 同上
    HRP_CHECK_EQ(flac_stream_ended_short(0, 1000, true), true);              // 一帧没读到但声明有 ⇒ 损坏
}

// ★ 端到端：真文件翻一个字节 ⇒ 必须被判成"提前结束"★
// 用 res/ 下的真素材（不在库里则跳过，与既有用例同一约定）。
HRP_TEST(flac_corrupted_middle_byte_is_reported_short) {
    const char* cands[] = {
        "res/33. 翼をください.flac",
        "../res/33. 翼をください.flac",
    };
    std::string found;
    for (const char* c : cands) {
        std::error_code ec;
        if (std::filesystem::exists(c, ec)) { found = c; break; }
    }
    if (found.empty()) {
        std::printf("  [skip] 真 FLAC 样本不在预期位置（纯函数判据已覆盖规则）\n");
        return;
    }
    // 读原文件，按声明帧数读满 → 记基线
    hrp::io::FlacReader base;
    std::string err;
    HRP_CHECK_EQ(base.open(found, &err), true);
    const std::size_t declared = base.format().frame_count;
    HRP_CHECK(declared > 0);
    hrp::dsp::ChannelBuffer buf(2, 4096);
    std::size_t total = 0;
    for (;;) {
        const std::size_t got = base.read_frames(buf, 4096);
        if (got == 0) { break; }
        total += got;
    }
    HRP_CHECK_EQ(base.ended_short(), false);   // 好文件不许报损坏
    HRP_CHECK_EQ(total, declared);

    // 复制一份，在音频区 10% 处翻一个字节
    std::vector<unsigned char> bytes;
    {
        std::FILE* f = hrp::core::open_utf8_read(found);
        HRP_CHECK(f != nullptr);
        if (f == nullptr) { return; }
        unsigned char tmp[65536];
        std::size_t n = 0;
        while ((n = std::fread(tmp, 1, sizeof(tmp), f)) > 0) { bytes.insert(bytes.end(), tmp, tmp + n); }
        std::fclose(f);
    }
    const std::size_t at = bytes.size() / 10u;
    bytes[at] = static_cast<unsigned char>(bytes[at] ^ 0xFFu);
    const std::string bad = std::string("sp_test_fixtures/hrp_flac_bad.flac");
    {
        std::FILE* w = hrp::core::open_utf8_write(bad);
        HRP_CHECK(w != nullptr);
        if (w == nullptr) { return; }
        std::fwrite(bytes.data(), 1, bytes.size(), w);
        std::fclose(w);
    }

    hrp::io::FlacReader r;
    std::string e2;
    if (!r.open(bad, &e2)) {
        std::printf("  [info] 坏文件在打开阶段就被拒了（也是明确失败 ✓）：%s\n", e2.c_str());
        std::error_code ec;
        std::filesystem::remove(bad, ec);
        return;
    }
    std::size_t got_total = 0;
    for (;;) {
        const std::size_t got = r.read_frames(buf, 4096);
        if (got == 0) { break; }
        got_total += got;
    }
    // ★ 两个都要成立 ★ 只断言"帧数少了"会漏掉"我们**没把这件事报出来**"这个缺陷：
    //   注入"不记 short_eof_"时，got_total 仍然 < declared，但用户得不到任何提示。
    HRP_CHECK_EQ(got_total < declared, true);
    HRP_CHECK_EQ(r.ended_short(), true);

    std::error_code ec;
    std::filesystem::remove(bad, ec);
}
