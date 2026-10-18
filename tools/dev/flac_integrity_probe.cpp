// FLAC 完整性探针（**不进构建**）：解码全部帧，按"原始 PCM 字节流"打包算 MD5，
// 与 STREAMINFO 里记录的 MD5 比对 —— 这正是本项目 M2 判据用的同一套口径。
//
// 用途：当第三方解码器报 LOST_SYNC 时，判断"音频数据是否完好"还是"文件真的坏了"。
//
// 用法：flac_integrity_probe.exe <file.flac>

#include <hrp/flac_reader.hpp>
#include <hrp/md5.hpp>

#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("用法: flac_integrity_probe.exe <file.flac>\n");
        return 2;
    }
    hrp::io::FlacReader reader;
    std::string err;
    if (!reader.open(argv[1], &err)) {
        std::printf("  打开失败：%s\n", err.c_str());
        return 1;
    }
    const hrp::io::FlacFormat& f = reader.format();
    std::printf("  声明：%u Hz / %u ch / %u 位 / %zu 帧；STREAMINFO MD5 存在 = %d\n", f.sample_rate,
                f.channels, f.bits_per_sample, f.frame_count, f.md5_present ? 1 : 0);

    const std::size_t bytes_per = f.bits_per_sample / 8u;
    std::vector<std::int32_t> buf(static_cast<std::size_t>(f.channels) * 8192);
    std::vector<unsigned char> packed;
    hrp::core::Md5 md5;
    std::size_t total = 0;
    for (;;) {
        const std::size_t got = reader.read_frames_s32(buf.data(), 8192);
        if (got == 0) {
            break;
        }
        packed.clear();
        packed.reserve(got * f.channels * bytes_per);
        for (std::size_t i = 0; i < got * f.channels; ++i) {
            const std::uint32_t u = static_cast<std::uint32_t>(buf[i]);
            if (bytes_per == 2) {
                const std::uint32_t v = u >> 16;
                packed.push_back(static_cast<unsigned char>(v & 0xFFu));
                packed.push_back(static_cast<unsigned char>((v >> 8) & 0xFFu));
            } else if (bytes_per == 3) {
                const std::uint32_t v = u >> 8;
                packed.push_back(static_cast<unsigned char>(v & 0xFFu));
                packed.push_back(static_cast<unsigned char>((v >> 8) & 0xFFu));
                packed.push_back(static_cast<unsigned char>((v >> 16) & 0xFFu));
            } else {
                packed.push_back(static_cast<unsigned char>(u & 0xFFu));
                packed.push_back(static_cast<unsigned char>((u >> 8) & 0xFFu));
                packed.push_back(static_cast<unsigned char>((u >> 16) & 0xFFu));
                packed.push_back(static_cast<unsigned char>((u >> 24) & 0xFFu));
            }
        }
        md5.update(packed.data(), packed.size());
        total += got;
    }
    std::printf("  实际解出：%zu 帧（声明 %zu 帧）%s\n", total, f.frame_count,
                total == f.frame_count ? "" : "   ← ★ 少了帧");
    unsigned char digest[16];
    md5.finish(digest);
    const std::string computed = hrp::core::Md5::hex(digest);
    const std::string recorded = hrp::core::Md5::hex(f.md5.data());
    std::printf("  算出 MD5：%s\n  文件 MD5：%s\n", computed.c_str(), recorded.c_str());
    const bool same = (std::memcmp(digest, f.md5.data(), 16) == 0);
    std::printf("  判定：%s\n", same ? "PASS —— 音频数据与编码时逐位一致（文件尾部的报错与音频无关）"
                                      : "FAIL —— 音频数据与编码时不一致（文件确有损坏）");
    return same ? 0 : 1;
}
