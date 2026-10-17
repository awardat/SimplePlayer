// 64 位文件定位与大小查询
//
// 为什么必须有这一层（**实测**，不是理论）：
//   Windows 上 `long` 是 **32 位**，所以 `std::fseek`/`std::ftell` 在 >2 GB 的文件上会回绕或
//   返回 -1，而且**不报错**。本机实测过两处真实故障：
//     · `sp-null` 对 2.5 GB 的转储：`ftell` 返回 -1 ⇒ 被报成"空文件"（已在 B1 修）；
//     · `WavReader::seek_frame()` 对 2.5 GB 的 WAV：`static_cast<long>(2_299_999_960)` 溢出成
//       负数 ⇒ `fseek` 失败 ⇒ **定位失败**（注意 `open()` 与帧数都正常，所以问题只在"往深处跳"
//       时才暴露 —— 这类缺陷靠"打开能成功"是发现不了的）。
//
// 约定：本仓库所有文件定位一律走这里，不要再直接调 `std::fseek` / `std::ftell`。
#pragma once

#include <cstdint>
#include <cstdio>

namespace hrp::core {

enum class SeekOrigin { begin, current, end };

// 定位到 offset（相对 origin）。成功返回 true。
[[nodiscard]] inline bool seek_file(std::FILE* f, std::int64_t offset, SeekOrigin origin) noexcept {
    const int whence = (origin == SeekOrigin::begin)     ? SEEK_SET
                       : (origin == SeekOrigin::current) ? SEEK_CUR
                                                         : SEEK_END;
#if defined(_WIN32)
    return ::_fseeki64(f, offset, whence) == 0;
#else
    // LP64 平台上 long 已是 64 位，std::fseek 够用；本项目的出包目标是 Windows。
    return std::fseek(f, static_cast<long>(offset), whence) == 0;
#endif
}

// 当前位置；失败返回 -1。
[[nodiscard]] inline std::int64_t tell_file(std::FILE* f) noexcept {
#if defined(_WIN32)
    return ::_ftelli64(f);
#else
    return static_cast<std::int64_t>(std::ftell(f));
#endif
}

// 文件总长度；成功返回 true，并**恢复调用前的位置**。
[[nodiscard]] inline bool file_size(std::FILE* f, std::int64_t* out) noexcept {
    if (f == nullptr || out == nullptr) {
        return false;
    }
    const std::int64_t here = tell_file(f);
    if (here < 0) {
        return false;
    }
    if (!seek_file(f, 0, SeekOrigin::end)) {
        return false;
    }
    const std::int64_t end = tell_file(f);
    if (end < 0) {
        return false;
    }
    if (!seek_file(f, here, SeekOrigin::begin)) {
        return false;
    }
    *out = end;
    return true;
}

}  // namespace hrp::core
