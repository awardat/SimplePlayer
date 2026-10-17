// 64 位文件定位封装的判据（B3）
//
// 为什么需要它：`hrp::core::seek_file / tell_file / file_size` 是 B3 引入的**唯一**文件定位入口，
// 而"没有判据的代码会悄悄腐烂"是本项目已经付过代价的教训（`DspChain` 零调用零判据，
// 一接链就踩到堆破坏）。
//
// 本判据覆盖：定位/取值往返、`file_size` 必须**恢复原位置**、相对/末端定位、EOF 行为。
//
// ★ >2 GB 的真实路径**不能**放进 ctest（要造 GB 级文件，慢且占空间）。那部分用手工探针验证，
//   命令与实测结果记在 docs/计划.md §3 的 B3 行（实测：修复前 2.5 GB 文件 `seek_frame` 失败，
//   修复后成功）。

#include "test_framework.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>

#include <hrp/file_offset.hpp>

namespace {

using hrp::core::SeekOrigin;

// 夹具写到构建树内（当前工作目录）—— 项目规矩：不写 %TEMP%（受限环境会被拒，
// 看起来像解码器坏了）。
[[nodiscard]] std::string make_file(const char* name, std::size_t size) {
    std::error_code ec;
    std::filesystem::create_directories("sp_test_fixtures", ec);
    const std::string path = std::string("sp_test_fixtures/") + name;
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) {
        return {};
    }
    for (std::size_t i = 0; i < size; ++i) {
        const unsigned char v = static_cast<unsigned char>(i & 0xFFu);
        if (std::fwrite(&v, 1, 1, f) != 1) {
            std::fclose(f);
            return {};
        }
    }
    std::fclose(f);
    return path;
}

}  // namespace

HRP_TEST(file_offset_seek_tell_and_size) {
    const std::string path = make_file("offset_probe.bin", 5000);
    HRP_CHECK(!path.empty());
    std::FILE* f = std::fopen(path.c_str(), "rb");
    HRP_CHECK(f != nullptr);
    if (f == nullptr) {
        return;
    }

    // 起始位置 0；file_size 必须得到 5000 **且恢复原位置**（否则调用方会被悄悄移位）
    HRP_CHECK_EQ(hrp::core::tell_file(f), static_cast<std::int64_t>(0));
    std::int64_t size = -1;
    HRP_CHECK_EQ(hrp::core::file_size(f, &size), true);
    HRP_CHECK_EQ(size, static_cast<std::int64_t>(5000));
    HRP_CHECK_EQ(hrp::core::tell_file(f), static_cast<std::int64_t>(0));

    // 从非零位置取长度：位置同样必须被恢复
    HRP_CHECK_EQ(hrp::core::seek_file(f, 4000, SeekOrigin::begin), true);
    HRP_CHECK_EQ(hrp::core::tell_file(f), static_cast<std::int64_t>(4000));
    HRP_CHECK_EQ(hrp::core::file_size(f, &size), true);
    HRP_CHECK_EQ(size, static_cast<std::int64_t>(5000));
    HRP_CHECK_EQ(hrp::core::tell_file(f), static_cast<std::int64_t>(4000));

    // 定位真的生效：读到的字节必须是 i & 0xFF
    unsigned char v = 0;
    HRP_CHECK_EQ(std::fread(&v, 1, 1, f), static_cast<std::size_t>(1));
    HRP_CHECK_EQ(static_cast<unsigned>(v), 4000u & 0xFFu);

    // 最后一字节可定位；再读即 EOF
    HRP_CHECK_EQ(hrp::core::seek_file(f, 4999, SeekOrigin::begin), true);
    HRP_CHECK_EQ(std::fread(&v, 1, 1, f), static_cast<std::size_t>(1));
    HRP_CHECK_EQ(static_cast<unsigned>(v), 4999u & 0xFFu);
    HRP_CHECK_EQ(std::fread(&v, 1, 1, f), static_cast<std::size_t>(0));

    // 末端与相对定位
    HRP_CHECK_EQ(hrp::core::seek_file(f, 0, SeekOrigin::end), true);
    HRP_CHECK_EQ(hrp::core::tell_file(f), static_cast<std::int64_t>(5000));
    HRP_CHECK_EQ(hrp::core::seek_file(f, -1, SeekOrigin::current), true);
    HRP_CHECK_EQ(hrp::core::tell_file(f), static_cast<std::int64_t>(4999));
    HRP_CHECK_EQ(hrp::core::seek_file(f, -10, SeekOrigin::end), true);
    HRP_CHECK_EQ(hrp::core::tell_file(f), static_cast<std::int64_t>(4990));

    // 越界（超出文件尾）定位在 C 标准里是允许的；随后的读取必须表现为 EOF
    HRP_CHECK_EQ(hrp::core::seek_file(f, 9999, SeekOrigin::begin), true);
    HRP_CHECK_EQ(hrp::core::tell_file(f), static_cast<std::int64_t>(9999));
    HRP_CHECK_EQ(std::fread(&v, 1, 1, f), static_cast<std::size_t>(0));

    // 空指针必须被拒绝，而不是崩
    std::int64_t dummy = 0;
    HRP_CHECK_EQ(hrp::core::file_size(nullptr, &dummy), false);
    HRP_CHECK_EQ(hrp::core::file_size(f, nullptr), false);

    std::fclose(f);
}
