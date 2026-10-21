// 播放源（hrp::player::Source）的判据 —— **不需要设备**
//
// 这一层是 GUI 与 CLI 共用的"下一块音频从哪来"，所以必须钉住三件事：
//   ① **两段式不变**：take() 只拷贝、不做 I/O；数据只在 top_up()/prefetch() 里推进；
//   ② **不丢不重**：连续 take 出来的样值序列必须与源文件完全一致（这里用可辨认的斜坡）；
//   ③ 位置计数 produced() 与真正交出的帧数一致（GUI 的时间显示靠它）。
//
// 牙（验过）：把 take() 改成"顺手再读一块"（即把 I/O 挪进实时路径）⇒ 用例 ① 失败。

#include "test_framework.hpp"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <hrp/player_source.hpp>

namespace {

std::filesystem::path fixture_dir() {
    std::filesystem::path p = std::filesystem::current_path() / "sp_test_fixtures";
    std::filesystem::create_directories(p);
    return p;
}

// 16 位小端 WAV，双声道；左声道 = i，右声道 = -i（便于检测丢样/重样/声道错位）
std::vector<std::uint8_t> build_wav(unsigned channels, unsigned rate, std::size_t frames) {
    const unsigned bits = 16;
    const unsigned block = channels * bits / 8;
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
    put16(1);                                              // PCM
    put16(static_cast<std::uint16_t>(channels));
    put32(rate);
    put32(rate * block);                                   // byte rate
    put16(static_cast<std::uint16_t>(block));
    put16(static_cast<std::uint16_t>(bits));
    out.insert(out.end(), {'d', 'a', 't', 'a'});
    put32(data_bytes);
    for (std::size_t i = 0; i < frames; ++i) {
        const auto v = static_cast<std::int16_t>(static_cast<int>(i % 30000));
        put16(static_cast<std::uint16_t>(v));
        if (channels > 1) { put16(static_cast<std::uint16_t>(-v)); }
    }
    return out;
}

std::string write_temp(const std::vector<std::uint8_t>& data) {
    static int counter = 0;
    const std::filesystem::path p =
        fixture_dir() / ("hrp_source_" + std::to_string(counter++) + ".wav");
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return p.string();
}

}  // namespace

// ① 两段式：take() 不推进 I/O；只有 top_up() 才会装下一块
HRP_TEST(player_source_take_is_copy_only_and_top_up_drives_io) {
    const std::string path = write_temp(build_wav(2, 48000, 1000));
    hrp::player::Source src;
    std::string err;
    HRP_CHECK_EQ(src.open(path, &err), true);
    HRP_CHECK_EQ(src.channels(), 2u);
    HRP_CHECK_EQ(src.rate(), 48000u);
    HRP_CHECK_EQ(src.frame_count(), 1000u);

    src.set_block_frames(64);
    // 还没 prefetch ⇒ take 拿不到东西（**不会顺手去读文件**）
    hrp::dsp::ChannelBuffer buf(2, 64);
    HRP_CHECK_EQ(src.take(buf, 64), 0u);
    HRP_CHECK_EQ(src.produced(), 0u);

    src.prefetch();
    HRP_CHECK_EQ(src.take(buf, 64), 64u);
    HRP_CHECK_EQ(src.produced(), 64u);
    // 第一块耗尽后再 take 必须还是 0（I/O 没被塞进实时路径）
    HRP_CHECK_EQ(src.take(buf, 64), 0u);
    HRP_CHECK_EQ(src.produced(), 64u);

    src.top_up();           // 安全点：这时才装下一块
    HRP_CHECK_EQ(src.take(buf, 64), 64u);
    HRP_CHECK_EQ(src.produced(), 128u);
}

// ② 不丢不重：连续取出的样值必须与文件一致（斜坡 + 反相右声道）
HRP_TEST(player_source_delivers_samples_in_order_without_gaps) {
    const std::string path = write_temp(build_wav(2, 44100, 500));
    hrp::player::Source src;
    std::string err;
    HRP_CHECK_EQ(src.open(path, &err), true);
    src.set_block_frames(37);        // 故意用非整数倍，逼出边界 bug
    src.prefetch();

    hrp::dsp::ChannelBuffer buf(2, 128);
    std::uint64_t expect = 0;
    std::size_t total = 0;
    for (int guard = 0; guard < 10000; ++guard) {
        std::size_t got = src.take(buf, 128);
        if (got == 0) {
            if (src.at_end()) { break; }
            src.top_up();
            got = src.take(buf, 128);
            if (got == 0) { break; }
        }
        for (std::size_t i = 0; i < got; ++i) {
            const double want = static_cast<double>(expect % 30000u) / 32768.0;
            HRP_CHECK(std::abs(buf.channel(0)[i] - want) < 1e-9);
            HRP_CHECK(std::abs(buf.channel(1)[i] + want) < 1e-9);   // 右声道反相
            ++expect;
        }
        total += got;
    }
    HRP_CHECK_EQ(total, 500u);
    HRP_CHECK_EQ(src.produced(), 500u);
}

// ③ 到末尾：at_end() 只有在"块读完且文件读完"之后才为真
HRP_TEST(player_source_reports_end_only_after_draining) {
    const std::string path = write_temp(build_wav(1, 8000, 10));
    hrp::player::Source src;
    std::string err;
    HRP_CHECK_EQ(src.open(path, &err), true);
    src.set_block_frames(4);
    src.prefetch();
    hrp::dsp::ChannelBuffer buf(1, 4);
    HRP_CHECK_EQ(src.at_end(), false);
    HRP_CHECK_EQ(src.take(buf, 4), 4u);
    HRP_CHECK_EQ(src.at_end(), false);      // 还有块内的 6 帧没读完（在下一次 top_up 里）
    src.top_up();
    HRP_CHECK_EQ(src.take(buf, 4), 4u);
    src.top_up();
    HRP_CHECK_EQ(src.take(buf, 4), 2u);
    src.top_up();                            // 读空 ⇒ 置 eof
    HRP_CHECK_EQ(src.at_end(), true);
}
