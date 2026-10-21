// 拖放/扫描：把"用户拖进来的路径"展开成"要加入播放列表的媒体文件"，并定好顺序。
//
// ★ 为什么单独成库并单测 ★ 拖放是 GUI 里最容易"看起来能用、实际顺序乱"的地方，
// 而且一旦顺序错了，用户只能靠肉眼发现。把它抽成纯函数，就能无 GUI 判据。
//
// 规则（用户口径 2026-10-21）：
//   · 支持的扩展名：`.flac` / `.wav` / `.dsf`（大小写不敏感）；
//   · **文件**：按文件名首个字母正序（大小写不敏感；同名再按完整路径，保证稳定）；
//   · **文件夹**：按文件夹名正序；进入后其内文件再按文件名正序；
//   · 一次拖入多个条目时，**文件夹与文件混在一起按各自的名字排序**
//     —— 这样"多个文件夹"自然是"文件夹名正序 + 每个文件夹内文件名正序"；
//   · 不递归子目录（用户没要求；递归会让"一个文件夹拖进来"变成不可预期的成百上千首）。
//
// 千万注意：这里**只决定顺序**，不读标签、不解码（那是引擎/标签层的事）。

#pragma once

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace hrp::player {

// 小写化（只用于 ASCII 比较；非 ASCII 名字按字节序，够用且稳定）
inline std::string scan_lower(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

// 支持的媒体扩展名
inline bool is_supported_media(const std::filesystem::path& p) {
    const std::string ext = scan_lower(p.extension().string());
    return ext == ".flac" || ext == ".wav" || ext == ".dsf";
}

// 文件名（含扩展名）的小写形式，用作主排序键
inline std::string scan_sort_key(const std::filesystem::path& p) {
    return scan_lower(p.filename().string());
}

// 展开：输入若干路径（文件或文件夹），输出按规则排好序的媒体文件路径列表。
// 打不开/不存在的条目直接跳过（不报错 —— 拖放里混进快捷方式是常事）。
[[nodiscard]] inline std::vector<std::string> scan_media_paths(const std::vector<std::string>& roots) {
    namespace fs = std::filesystem;
    struct Item {
        std::string key;      // 排序键
        std::string tie;      // 次级键（完整路径），保证稳定
        bool is_dir = false;
        std::string path;
    };
    std::vector<Item> items;
    std::error_code ec;
    for (const std::string& r : roots) {
        const fs::path p(r);
        if (!fs::exists(p, ec)) { continue; }
        Item it;
        it.key = scan_sort_key(p);
        it.tie = p.string();
        it.path = p.string();
        it.is_dir = fs::is_directory(p, ec);
        if (!it.is_dir && !is_supported_media(p)) { continue; }
        items.push_back(std::move(it));
    }
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        if (a.key != b.key) { return a.key < b.key; }
        return a.tie < b.tie;
    });

    std::vector<std::string> out;
    for (const Item& it : items) {
        if (!it.is_dir) {
            out.push_back(it.path);
            continue;
        }
        // 文件夹：其内（**不递归**）的媒体文件，按文件名正序
        std::vector<Item> inner;
        for (const auto& entry : fs::directory_iterator(it.path, ec)) {
            if (!entry.is_regular_file(ec)) { continue; }
            const fs::path& f = entry.path();
            if (!is_supported_media(f)) { continue; }
            Item fi;
            fi.key = scan_sort_key(f);
            fi.tie = f.string();
            fi.path = f.string();
            inner.push_back(std::move(fi));
        }
        std::sort(inner.begin(), inner.end(), [](const Item& a, const Item& b) {
            if (a.key != b.key) { return a.key < b.key; }
            return a.tie < b.tie;
        });
        for (const Item& fi : inner) { out.push_back(fi.path); }
    }
    return out;
}

}  // namespace hrp::player
