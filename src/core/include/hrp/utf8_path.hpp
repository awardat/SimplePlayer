#pragma once

// ============================================================================
// Windows 下的 UTF-8 路径与命令行
// ============================================================================
// 问题（实测）：Windows 上 `int main(int argc, char** argv)` 的窄 `argv` 是按
//   **ANSI 代码页**（简体中文系统是 936）转换的，不是 UTF-8。于是
//     `hrp-play 'res\26. 今日の日はさようなら.flac'`
//   到程序里已经变成乱码，报"无法打开文件"。
//
// 而且即使参数拿到了，`std::fopen(const char*)` 在 Windows 上也按 ANSI 代码页
//   解释路径 —— 两层都会失败，必须一起修。
//
// 做法：
//   · 参数：用 `GetCommandLineW()` + `CommandLineToArgvW()` 取宽命令行，转 UTF-8；
//   · 打开文件：UTF-8 → UTF-16，用 `_wfopen`（Windows 下唯一可靠的窄→宽路径通道）。
//
// 为什么不用 `wmain`：MinGW 需要 `-municode`，会给构建加一个不明显的开关；
//   显式调用 Win32 API 更直接，也不影响其他平台的 `main` 签名。

#include <cstdio>
#include <filesystem>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace hrp::core {

#ifdef _WIN32

[[nodiscard]] inline std::string wide_to_utf8(const wchar_t* w) {
    if (w == nullptr) {
        return {};
    }
    const int need = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(need - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), need, nullptr, nullptr);
    return out;
}

[[nodiscard]] inline std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) {
        return {};
    }
    const int need = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (need <= 1) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(need - 1), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), need);
    return out;
}

// ★ 长路径（> MAX_PATH）★ 用户口径 2026-10-23：古典资源路径/文件名经常超 260 字符，
//   否则报"打不开文件"。
//   做法：Win32 的 `\\?\` 前缀**绕过 MAX_PATH**（且不做任何规范化），但它只接受
//   **绝对路径**、且不做 `.`/`..`/正斜杠归一化 ⇒ 先用 GetFullPathNameW 归一化再拼。
//   短路径**原样返回**：不给普通路径引入边角差异（这是最容易把一切都搞坏的地方）。
[[nodiscard]] inline std::wstring win_long_path(const std::wstring& w) {
    if (w.empty()) { return w; }
    if (w.rfind(L"\\\\?\\", 0) == 0) { return w; }          // 已经有前缀
    if (w.size() < 248) { return w; }                       // 短路径不动
    std::wstring full;
    {
        wchar_t buf[32768] = {};
        const DWORD n = ::GetFullPathNameW(w.c_str(), 32768, buf, nullptr);
        full = (n > 0 && n < 32768) ? std::wstring(buf, n) : w;
    }
    for (wchar_t& ch : full) {
        if (ch == L'/') { ch = L'\\'; }
    }
    if (full.rfind(L"\\\\", 0) == 0) {                      // UNC：\\server\share\...
        return L"\\\\?\\UNC\\" + full.substr(2);
    }
    return L"\\\\?\\" + full;
}

// 反向：把 \\?\ 前缀去掉（显示用，别把前缀带给界面/配置）
[[nodiscard]] inline std::wstring strip_long_prefix(const std::wstring& w) {
    if (w.rfind(L"\\\\?\\UNC\\", 0) == 0) { return L"\\\\" + w.substr(8); }
    if (w.rfind(L"\\\\?\\", 0) == 0) { return w.substr(4); }
    return w;
}
// 以只读二进制方式打开 UTF-8 路径
[[nodiscard]] inline std::FILE* open_utf8_read(const std::string& path) {
    const std::wstring w = utf8_to_wide(path);
    if (w.empty()) {
        return nullptr;
    }
    const std::wstring wl = win_long_path(w);   // 长路径支持（见 win_long_path 的注释）
    return ::_wfopen(wl.c_str(), L"rb");
}

// 以只写方式打开 UTF-8 路径（append=true 时追加）
[[nodiscard]] inline std::FILE* open_utf8_write(const std::string& path, bool append = false) {
    const std::wstring w = utf8_to_wide(path);
    if (w.empty()) {
        return nullptr;
    }
    const std::wstring wl = win_long_path(w);
    return ::_wfopen(wl.c_str(), append ? L"ab" : L"wb");
}

// UTF-8 字符串 -> 路径对象。**必须用它**来做目录遍历 / file_size / exists：
// 直接用 `std::filesystem::path(std::string)` 在 Windows 上会把 UTF-8 当成 ANSI
// 解释（同一个坑的第二层，见文件头）。
[[nodiscard]] inline std::filesystem::path path_from_utf8(const std::string& s) {
    return std::filesystem::path(win_long_path(utf8_to_wide(s)));
}

// 路径对象 -> UTF-8 字符串（`path::string()` 在 Windows 上给的是 ANSI，不能用）
[[nodiscard]] inline std::string path_to_utf8(const std::filesystem::path& p) {
    return wide_to_utf8(p.c_str());
}

#else

[[nodiscard]] inline std::FILE* open_utf8_read(const std::string& path) {
    return std::fopen(path.c_str(), "rb");  // 类 Unix 系统路径本来就是字节串
}

[[nodiscard]] inline std::FILE* open_utf8_write(const std::string& path, bool append = false) {
    return std::fopen(path.c_str(), append ? "ab" : "wb");
}

[[nodiscard]] inline std::filesystem::path path_from_utf8(const std::string& s) {
    return std::filesystem::path(s);
}

[[nodiscard]] inline std::string path_to_utf8(const std::filesystem::path& p) {
    return p.string();
}

#endif

// ---- 跨平台的整文件读写（都用上面的 UTF-8 打开）----

// 读入整个文本文件。失败时填 error 并返回 false。
[[nodiscard]] inline bool read_text_file_utf8(const std::string& path, std::string& out,
                                             std::string* error = nullptr) {
    std::FILE* f = open_utf8_read(path);
    if (f == nullptr) {
        if (error != nullptr) {
            *error = "打不开：" + path;
        }
        return false;
    }
    out.clear();
    char buf[64 * 1024];
    std::size_t got = 0;
    while ((got = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        out.append(buf, got);
    }
    std::fclose(f);
    return true;
}

// 写出整个文本文件（append=false 时截断）。
[[nodiscard]] inline bool write_text_file_utf8(const std::string& path, const std::string& text,
                                              bool append = false, std::string* error = nullptr) {
    std::FILE* f = open_utf8_write(path, append);
    if (f == nullptr) {
        if (error != nullptr) {
            *error = "写不了：" + path;
        }
        return false;
    }
    const bool ok = text.empty() || (std::fwrite(text.data(), 1, text.size(), f) == text.size());
    std::fclose(f);
    if (!ok && error != nullptr) {
        *error = "写入不完整：" + path;
    }
    return ok;
}

}  // namespace hrp::core
