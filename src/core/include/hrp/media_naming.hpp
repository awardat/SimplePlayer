// 媒体命名：**没有标签时**，界面上那些格子该填什么。
//
// 为什么单独成一个头（而不是写在 tools/gui/main.cpp 里）：
//   这是纯字符串规则，能、也**应该**被用例咬住。放在 GUI 里就只能靠人眼看，
//   而这类"看起来差不多"的规则最容易在边界上出错（cd1 / Disc 2 / cd1 bonus / CD）。
//
// 用户口径（2026-10-23）：
//   · 没有标签 ⇒ 曲名显示文件名（去扩展名），专辑显示所在文件夹；
//   · 文件夹名符合 cd% / disc% 的模式 ⇒ 专辑显示"上一级 + '_' + 本级"，
//     因为古典/OST 常把一张专辑拆成 cd1/cd2/cd3，只显示 "cd1" 毫无信息。
//   实测样例：D:\Music\wav.EVA.CD.SOUNDTRACKS EVANGELION 3.0+1.0 HRICE UPON A TIME
//             original sound track\cd1\01.wav
//             ⇒ 专辑 = "wav.EVA.CD.SOUNDTRACKS … original sound track_cd1"
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace hrp::core::naming {

namespace detail {

[[nodiscard]] inline wchar_t lower_w(wchar_t c) noexcept {
    if (c >= L'A' && c <= L'Z') { return static_cast<wchar_t>(c - L'A' + L'a'); }
    return c;
}

[[nodiscard]] inline bool starts_with_ci(std::wstring_view s, std::wstring_view p) noexcept {
    if (s.size() < p.size()) { return false; }
    for (std::size_t i = 0; i < p.size(); ++i) {
        if (lower_w(s[i]) != p[i]) { return false; }
    }
    return true;
}

// 路径最后一段（文件名或目录名）。`path` 可以带尾部分隔符。
[[nodiscard]] inline std::wstring last_segment(std::wstring_view path) {
    if (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) { path.remove_suffix(1); }
    const std::size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring_view::npos) { return std::wstring(path); }
    return std::wstring(path.substr(slash + 1));
}

}  // namespace detail

// 文件夹名是不是"分盘目录"：cd / disc 前缀 +（可选的空格、下划线、横线、点）+ 数字，且**到此为止**。
//   cd1 ✓   CD2 ✓   Disc 1 ✓   disc_3 ✓   cd-04 ✓   cd 12 ✓
//   cd ✗（没有数字）   cd1 bonus ✗（数字后面还有字）   cdx ✗   acd1 ✗
[[nodiscard]] inline bool is_disc_folder(std::wstring_view name) noexcept {
    std::size_t i = 0;
    if (detail::starts_with_ci(name, L"disc")) {
        i = 4;
    } else if (detail::starts_with_ci(name, L"cd")) {
        i = 2;
    } else {
        return false;
    }
    while (i < name.size() && (name[i] == L' ' || name[i] == L'_' || name[i] == L'-' || name[i] == L'.')) {
        ++i;
    }
    const std::size_t digits_begin = i;
    while (i < name.size() && name[i] >= L'0' && name[i] <= L'9') { ++i; }
    if (i == digits_begin) { return false; }   // 至少要有一位数字
    return i == name.size();                   // 数字之后必须结束
}

// 专辑名兜底：文件所在文件夹；若该文件夹是分盘目录，则拼上**上一级**文件夹名。
//   "…\专辑名\cd1\01.wav"  ⇒ "专辑名_cd1"
//   "…\专辑名\01.wav"      ⇒ "专辑名"
//   "01.wav"（没有目录）    ⇒ "01.wav" 所在目录为空 ⇒ 返回空串（调用方自己决定显示什么）
[[nodiscard]] inline std::wstring album_from_path(std::wstring_view file_path) {
    const std::size_t slash = file_path.find_last_of(L"\\/");
    if (slash == std::wstring_view::npos) { return std::wstring(); }
    const std::wstring_view dir = file_path.substr(0, slash);      // …\专辑名\cd1
    const std::wstring folder = detail::last_segment(dir);
    if (folder.empty()) { return folder; }
    if (!is_disc_folder(folder)) { return folder; }
    const std::size_t slash2 = dir.find_last_of(L"\\/");
    if (slash2 == std::wstring_view::npos) { return folder; }      // 没有上一级（例如 "cd1\x.wav"）
    const std::wstring up = detail::last_segment(dir.substr(0, slash2));
    if (up.empty()) { return folder; }
    return up + L"_" + folder;
}

}  // namespace hrp::core::naming
