// WAV 解码测试
//
// 判据是**精确的期望值**，不是"能读出来"。重点：
//   · 缩放约定 1/2^(n-1) 必须让 −full-scale 精确映到 −1.0（且可逆）；
//   · 24 位的符号扩展、8 位的无符号偏移这类经典陷阱；
//   · 块扫描要能跳过未知块与奇数长度补齐；
//   · 流式分块读取与一次性读取必须一致。

#include "test_framework.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <hrp/channel_buffer.hpp>
#include <hrp/wav_reader.hpp>

namespace {

struct WavBuilder {
    std::vector<std::uint8_t> b;

    void u16(std::uint16_t v) {
        b.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    }
    void u32(std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            b.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
        }
    }
    void tag(const char* t) {
        for (int i = 0; i < 4; ++i) {
            b.push_back(static_cast<std::uint8_t>(t[i]));
        }
    }
    void bytes(const void* p, std::size_t n) {
        const auto* q = static_cast<const std::uint8_t*>(p);
        b.insert(b.end(), q, q + n);
    }
    void zeros(std::size_t n) { b.insert(b.end(), n, 0u); }
};

struct WavSpec {
    unsigned channels = 2;
    unsigned rate = 48000;
    unsigned bits = 16;
    bool is_float = false;
    bool extensible = false;
};

// 由整数样本交错数据构建 WAV 字节流
[[nodiscard]] std::vector<std::uint8_t> build_wav(const WavSpec& s,
                                                  const std::vector<std::int32_t>& interleaved) {
    WavBuilder w;
    const unsigned bps = (s.bits + 7u) / 8u;
    const std::uint32_t data_bytes =
        static_cast<std::uint32_t>(interleaved.size()) * bps;

    std::vector<std::uint8_t> payload;
    payload.reserve(data_bytes);
    for (const std::int32_t v : interleaved) {
        for (unsigned i = 0; i < bps; ++i) {
            payload.push_back(static_cast<std::uint8_t>((static_cast<std::uint32_t>(v) >>
                                                         (8 * i)) &
                                                        0xFFu));
        }
    }
    // 浮点用位模式传进来（调用方已 memcpy 到 int32）
    const std::uint16_t tag = s.extensible ? 0xFFFEu : (s.is_float ? 3u : 1u);
    const std::uint16_t fmt_size = s.extensible ? 40u : 16u;

    w.tag("RIFF");
    w.u32(4u + 8u + fmt_size + 8u + data_bytes);
    w.tag("WAVE");
    w.tag("fmt ");
    w.u32(fmt_size);
    w.u16(tag);
    w.u16(static_cast<std::uint16_t>(s.channels));
    w.u32(s.rate);
    w.u32(s.rate * s.channels * bps);
    w.u16(static_cast<std::uint16_t>(s.channels * bps));
    w.u16(static_cast<std::uint16_t>(s.bits));
    if (s.extensible) {
        w.u16(22);                                    // cbSize
        w.u16(static_cast<std::uint16_t>(s.bits));    // validBits
        w.u32(3);                                     // channelMask
        w.u16(s.is_float ? 3u : 1u);                  // sub-format 前两字节
        w.u16(0);
        w.zeros(12);                                  // GUID 剩余部分
    }
    w.tag("data");
    w.u32(data_bytes);
    w.bytes(payload.data(), payload.size());
    return w.b;
}

[[nodiscard]] std::int32_t f32_bits(float f) {
    std::int32_t v = 0;
    std::memcpy(&v, &f, 4);
    return v;
}

int g_temp_counter = 0;

// 夹具写到**当前工作目录**下的一个子目录，而不是 %TEMP%。
// 为什么（实测）：在受限/沙箱环境里，子进程写 %TEMP% 会被拒绝
// （`std::ofstream` 直接失败，errno=13 Permission denied），于是"文件没写成"
// 会让 WAV 判据报出"无法打开文件"—— 看起来像解码器坏了，其实是环境问题。
// 写到工作目录（通常就是构建树）更可复现，也不受这类策略影响。
// ★ 这与交接文档 §5 的建议一致：判据的夹具落在构建树内。★
[[nodiscard]] std::filesystem::path fixture_dir() {
    const std::filesystem::path d = std::filesystem::current_path() / "sp_test_fixtures";
    std::error_code ec;
    std::filesystem::create_directories(d, ec);
    return d;
}

[[nodiscard]] std::string write_temp(const std::vector<std::uint8_t>& data, const char* stem) {
    const std::filesystem::path p = fixture_dir() / (std::string("hrp_wav_") + stem + "_" +
                                                     std::to_string(g_temp_counter++) + ".wav");
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
    out.close();
    return p.string();
}

void remove_temp(const std::string& p) {
    std::error_code ec;
    std::filesystem::remove(p, ec);
}

}  // namespace

HRP_TEST(wav_pcm16_exact_values) {
    const std::vector<std::int32_t> samples = {
        0,     0,       // frame 0
        1,     -1,      // frame 1
        32767, -32768,  // frame 2
    };
    const std::string path = write_temp(build_wav(WavSpec{}, samples), "pcm16");
    hrp::io::WavReader r;
    std::string err;
    HRP_CHECK_EQ(r.open(path, &err), true);
    HRP_CHECK_EQ(r.format().channels == 2, true);
    HRP_CHECK_EQ(r.format().sample_rate == 48000u, true);
    HRP_CHECK_EQ(r.format().bits_per_sample == 16u, true);
    HRP_CHECK_EQ(r.format().is_float, false);
    HRP_CHECK_EQ(r.format().frame_count_known, true);
    HRP_CHECK_EQ(r.format().frame_count == 3, true);

    hrp::dsp::ChannelBuffer buf(2, 16);
    HRP_CHECK_EQ(r.read_frames(buf, 16) == 3, true);
    const double s = 1.0 / 32768.0;
    HRP_CHECK_EQ(buf.channel(0)[0] == 0.0, true);
    HRP_CHECK_EQ(buf.channel(0)[1] == s, true);
    HRP_CHECK_EQ(buf.channel(0)[2] == 32767.0 * s, true);
    HRP_CHECK_EQ(buf.channel(1)[1] == -s, true);
    // 关键：−full-scale 必须精确映到 −1.0（用 1/(2^15−1) 会得到 −1.00003…）
    HRP_CHECK_EQ(buf.channel(1)[2] == -1.0, true);
    remove_temp(path);
}

HRP_TEST(wav_pcm24_sign_extension) {
    const std::vector<std::int32_t> samples = {
        0,        1,          // frame 0
        -1,       8388607,    // frame 1
        -8388608, 123456,     // frame 2
    };
    WavSpec s;
    s.bits = 24;
    const std::string path = write_temp(build_wav(s, samples), "pcm24");
    hrp::io::WavReader r;
    std::string err;
    HRP_CHECK_EQ(r.open(path, &err), true);
    HRP_CHECK_EQ(r.format().bits_per_sample == 24u, true);
    HRP_CHECK_EQ(r.format().bytes_per_sample() == 3u, true);

    hrp::dsp::ChannelBuffer buf(2, 16);
    HRP_CHECK_EQ(r.read_frames(buf, 16) == 3, true);
    const double k = 1.0 / 8388608.0;
    HRP_CHECK_EQ(buf.channel(0)[0] == 0.0, true);
    HRP_CHECK_EQ(buf.channel(0)[1] == -k, true);          // 负值符号扩展
    HRP_CHECK_EQ(buf.channel(0)[2] == -8388608.0 * k, true);
    HRP_CHECK_EQ(buf.channel(0)[2] == -1.0, true);        // 精确 -1.0
    HRP_CHECK_EQ(buf.channel(1)[1] == 8388607.0 * k, true);
    HRP_CHECK_EQ(buf.channel(1)[2] == 123456.0 * k, true);
    remove_temp(path);
}

HRP_TEST(wav_pcm8_is_rejected_with_reason) {
    // ★ 口径变更（2026-10-26 用户 + 审核 C3）★ 8 位 WAV **明确拒绝**。
    //   为什么不再"能解码就行"：解码出来只是"能过"，而量化器只认 16/24/32 ——
    //   8 位走到量化器时 bps=1 却写 4 字节 ⇒ 堆越界（审核报告 C3 现象 A）。
    //   所以入口就拒绝，并且**原因要可读**（说清是什么、支持什么）。
    WavSpec s8;
    s8.bits = 8;
    s8.channels = 1;
    const std::string p8 = write_temp(build_wav(s8, {0, 128, 255, 1}), "pcm8");
    hrp::io::WavReader r8;
    std::string err;
    HRP_CHECK_EQ(r8.open(p8, &err), false);
    HRP_CHECK(err.find("8") != std::string::npos);          // 说清是哪个位宽
    HRP_CHECK(err.find("16/24/32") != std::string::npos);   // 说清支持什么
    remove_temp(p8);

    // 32 位整数
    WavSpec s32;
    s32.bits = 32;
    s32.channels = 1;
    const std::string p32 = write_temp(
        build_wav(s32, {0, 1, -1, 2147483647, -2147483647 - 1}), "pcm32");
    hrp::io::WavReader r32;
    HRP_CHECK_EQ(r32.open(p32, &err), true);
    hrp::dsp::ChannelBuffer b32(1, 8);
    HRP_CHECK_EQ(r32.read_frames(b32, 8) == 5, true);
    HRP_CHECK_EQ(b32.channel(0)[0] == 0.0, true);
    HRP_CHECK_EQ(b32.channel(0)[1] == 1.0 / 2147483648.0, true);
    HRP_CHECK_EQ(b32.channel(0)[2] == -1.0 / 2147483648.0, true);
    HRP_CHECK_EQ(b32.channel(0)[3] == 2147483647.0 / 2147483648.0, true);
    HRP_CHECK_EQ(b32.channel(0)[4] == -1.0, true);
    remove_temp(p32);
}

HRP_TEST(wav_float32_is_rejected_with_reason) {
    // ★ 口径变更（2026-10-26 用户 + 审核 C3）★ float WAV **明确拒绝**，不做浮点→整数转换。
    //   为什么：以前 `is_float` 根本没进 `Source`/`OutputConfig`，协商固定要整数容器，
    //   32 位 float 样值被**静默四舍五入成 int32** —— 直接违反不变量 2。
    //   现在在入口拒绝，并说明"只送整数 PCM"。
    WavSpec s;
    s.bits = 32;
    s.is_float = true;
    s.channels = 1;
    const std::vector<std::int32_t> bits = {f32_bits(0.5F), f32_bits(-0.25F)};
    const std::string path = write_temp(build_wav(s, bits), "f32");
    hrp::io::WavReader r;
    std::string err;
    HRP_CHECK_EQ(r.open(path, &err), false);
    HRP_CHECK(err.find("float") != std::string::npos);       // 说清是 float
    HRP_CHECK(err.find("整数") != std::string::npos);        // 说清只送整数
    remove_temp(path);
}

HRP_TEST(wav_float64_is_rejected_with_reason) {
    // 64 位 float：同样是 float ⇒ 拒绝。单列一条是为了让"三种不支持格式"各有一条判据
    // （审核 C3 要求：8 位 / float32 / float64 都要有端到端判据，不能只测一种）。
    WavSpec s;
    s.bits = 64;
    s.is_float = true;
    s.channels = 1;
    const std::string path = write_temp(build_wav(s, {0, 0, 0, 0}), "f64");
    hrp::io::WavReader r;
    std::string err;
    HRP_CHECK_EQ(r.open(path, &err), false);
    HRP_CHECK(err.find("float") != std::string::npos);
    remove_temp(path);
}
HRP_TEST(wav_extensible_matches_plain) {
    // 同一批样本，一次用普通 fmt，一次用 EXTENSIBLE 包裹，解码结果必须一致
    WavSpec plain;
    plain.bits = 24;
    WavSpec ext = plain;
    ext.extensible = true;
    const std::vector<std::int32_t> samples = {-8388608, 8388607, 0, -1, 1, 4194304};

    const std::string pp = write_temp(build_wav(plain, samples), "ext_plain");
    const std::string pe = write_temp(build_wav(ext, samples), "ext_ext");
    hrp::io::WavReader ra;
    hrp::io::WavReader rb;
    std::string err;
    HRP_CHECK_EQ(ra.open(pp, &err), true);
    HRP_CHECK_EQ(rb.open(pe, &err), true);
    HRP_CHECK_EQ(rb.format().format_tag == 1u, true);  // 已解析出真实格式
    hrp::dsp::ChannelBuffer ba(2, 16);
    hrp::dsp::ChannelBuffer bb(2, 16);
    const std::size_t na = ra.read_frames(ba, 16);
    const std::size_t nb = rb.read_frames(bb, 16);
    HRP_CHECK_EQ(na == nb, true);
    bool same = (na == nb);
    for (unsigned ch = 0; ch < 2 && same; ++ch) {
        for (std::size_t i = 0; i < na; ++i) {
            if (ba.channel(ch)[i] != bb.channel(ch)[i]) {
                same = false;
            }
        }
    }
    HRP_CHECK_EQ(same, true);
    remove_temp(pp);
    remove_temp(pe);
}

HRP_TEST(wav_skips_unknown_chunks_and_padding) {
    // 在 fmt 前后插入奇数长度的未知块，并人为插入 LIST —— 仍应正确解析
    WavSpec s;
    s.bits = 16;
    s.channels = 1;
    std::vector<std::uint8_t> base = build_wav(s, {1000, -1000});

    WavBuilder w;
    w.tag("RIFF");
    w.u32(static_cast<std::uint32_t>(base.size()));  // 大小不精确也无妨，我们只验证解析
    w.tag("WAVE");
    // 奇数长度未知块（含 1 字节补齐）
    w.tag("JUNK");
    w.u32(3);
    w.bytes("abc", 3);
    w.zeros(1);
    // 复制原来的 fmt + data 部分（跳过前 12 字节 RIFF 头）
    w.bytes(base.data() + 12, base.size() - 12);
    // 末尾再放一个 LIST
    w.tag("LIST");
    w.u32(5);
    w.bytes("hello", 5);
    w.zeros(1);

    const std::string path = write_temp(w.b, "chunks");
    hrp::io::WavReader r;
    std::string err;
    HRP_CHECK_EQ(r.open(path, &err), true);
    HRP_CHECK_EQ(r.format().channels == 1, true);
    HRP_CHECK_EQ(r.format().frame_count == 2, true);
    hrp::dsp::ChannelBuffer buf(1, 8);
    HRP_CHECK_EQ(r.read_frames(buf, 8) == 2, true);
    HRP_CHECK_EQ(buf.channel(0)[0] == 1000.0 / 32768.0, true);
    HRP_CHECK_EQ(buf.channel(0)[1] == -1000.0 / 32768.0, true);
    remove_temp(path);
}

HRP_TEST(wav_rejects_malformed_files) {
    std::string err;
    hrp::io::WavReader r;

    // 不是 RIFF
    const std::string p1 = write_temp({1, 2, 3, 4}, "bad1");
    HRP_CHECK_EQ(r.open(p1, &err), false);
    HRP_CHECK_EQ(err.empty(), false);
    remove_temp(p1);

    // RIFF 但不是 WAVE
    WavBuilder w2;
    w2.tag("RIFF");
    w2.u32(4);
    w2.tag("AVI ");
    const std::string p2 = write_temp(w2.b, "bad2");
    HRP_CHECK_EQ(r.open(p2, &err), false);
    remove_temp(p2);

    // 缺 data 块
    WavBuilder w3;
    w3.tag("RIFF");
    w3.u32(4 + 8 + 16);
    w3.tag("WAVE");
    w3.tag("fmt ");
    w3.u32(16);
    w3.u16(1);
    w3.u16(1);
    w3.u32(48000);
    w3.u32(96000);
    w3.u16(2);
    w3.u16(16);
    const std::string p3 = write_temp(w3.b, "bad3");
    HRP_CHECK_EQ(r.open(p3, &err), false);
    HRP_CHECK_EQ(err.find("data") != std::string::npos, true);
    remove_temp(p3);

    // 不支持的整数位宽（20 位）
    WavSpec s;
    s.bits = 20;
    s.channels = 1;
    const std::string p4 = write_temp(build_wav(s, {1, 2, 3, 4}), "bad4");
    HRP_CHECK_EQ(r.open(p4, &err), false);
    remove_temp(p4);

    // 文件不存在
    HRP_CHECK_EQ(r.open("definitely_not_here_12345.wav", &err), false);
}

HRP_TEST(wav_streaming_matches_single_read) {
    // 5000 帧 PCM16 单声道；分块 777 与一次性读取必须完全一致
    WavSpec s;
    s.channels = 1;
    std::vector<std::int32_t> samples(5000);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        samples[i] = static_cast<std::int32_t>((i * 37) % 65536) - 32768;
    }
    const std::string path = write_temp(build_wav(s, samples), "stream");

    hrp::io::WavReader ra;
    std::string err;
    HRP_CHECK_EQ(ra.open(path, &err), true);
    hrp::dsp::ChannelBuffer whole(1, 5000);
    HRP_CHECK_EQ(ra.read_frames(whole, 5000) == 5000, true);
    HRP_CHECK_EQ(ra.read_frames(whole, 5000) == 0, true);  // 结尾

    hrp::io::WavReader rb;
    HRP_CHECK_EQ(rb.open(path, &err), true);
    hrp::dsp::ChannelBuffer blk(1, 777);
    std::vector<double> acc;
    for (;;) {
        const std::size_t got = rb.read_frames(blk, 777);
        if (got == 0) {
            break;
        }
        for (std::size_t i = 0; i < got; ++i) {
            acc.push_back(blk.channel(0)[i]);
        }
    }
    HRP_CHECK_EQ(acc.size() == 5000, true);
    bool same = (acc.size() == whole.frames());
    for (std::size_t i = 0; same && i < acc.size(); ++i) {
        if (acc[i] != whole.channel(0)[i]) {
            same = false;
        }
    }
    HRP_CHECK_EQ(same, true);
    remove_temp(path);
}

HRP_TEST(wav_seek_frame) {
    WavSpec s;
    s.channels = 1;
    std::vector<std::int32_t> samples(1000);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        samples[i] = static_cast<std::int32_t>(i) - 500;
    }
    const std::string path = write_temp(build_wav(s, samples), "seek");
    hrp::io::WavReader r;
    std::string err;
    HRP_CHECK_EQ(r.open(path, &err), true);
    HRP_CHECK_EQ(r.format().frame_count == 1000, true);
    HRP_CHECK_EQ(r.seek_frame(750), true);
    hrp::dsp::ChannelBuffer buf(1, 64);
    HRP_CHECK_EQ(r.read_frames(buf, 64) == 64, true);
    HRP_CHECK_EQ(buf.channel(0)[0] == 250.0 / 32768.0, true);   // 第 750 帧的值 = 750-500
    HRP_CHECK_EQ(buf.channel(0)[63] == 313.0 / 32768.0, true);  // 第 813 帧
    HRP_CHECK_EQ(r.frames_read() == 750 + 64, true);
    remove_temp(path);
}

HRP_TEST(wav_scaling_is_reversible) {
    // 头文件声称"round(x * 2^(n-1)) 可精确还原"——这里直接验证
    for (unsigned bits : {16u, 24u, 32u}) {
        WavSpec s;
        s.bits = bits;
        s.channels = 1;
        const std::int64_t full = static_cast<std::int64_t>(1) << (bits - 1);
        const std::vector<std::int32_t> samples = {
            0, 1, -1, static_cast<std::int32_t>(full - 1), static_cast<std::int32_t>(-full)};
        const std::string path = write_temp(build_wav(s, samples), "reversible");
        hrp::io::WavReader r;
        std::string err;
        HRP_CHECK_EQ(r.open(path, &err), true);
        hrp::dsp::ChannelBuffer buf(1, 16);
        HRP_CHECK_EQ(r.read_frames(buf, 16) == samples.size(), true);
        bool ok = true;
        for (std::size_t i = 0; i < samples.size(); ++i) {
            const double x = buf.channel(0)[i];
            const double scaled = x * static_cast<double>(full);
            const auto back = static_cast<std::int64_t>(std::llround(scaled));
            if (back != static_cast<std::int64_t>(samples[i])) {
                ok = false;
            }
        }
        HRP_CHECK_EQ(ok, true);
        remove_temp(path);
    }
}
