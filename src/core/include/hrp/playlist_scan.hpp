// 拖放/扫描：把"用户拖进来的路径"展开成"要加入播放列表的媒体文件"，并定好顺序。
//
// ★ 为什么单独成库并单测 ★ 拖放是 GUI 里最容易"看起来能用、实际顺序乱"的地方，
// 而且一旦顺序错了，用户只能靠肉眼发现。把它抽成纯函数，就能无 GUI 判据。
//
// 规则（用户口径 2026-10-21，含当天的递归修订）：
//   · 支持的扩展名：`.flac` / `.wav` / `.dsf`（大小写不敏感）；
//   · **文件**：按文件名首个字母正序（大小写不敏感；同名再按完整路径，保证稳定）；
//   · **文件夹**：按文件夹名正序；
//   · **同一层内先列文件（按名），再进子目录（按名、递归）** ——
//     这样带 `CD1/`、`CD2/` 的专辑会得到"散装曲目 → CD1 → CD2"，且两个盘之间不交叉；
//   · **递归最多 `max_depth` 层子目录**（默认 2）：用户实测很多专辑是
//     `专辑/`、`专辑/CD1/*.flac`、`专辑/CD2/*.flac` 这种结构，只看一层会把整张专辑漏掉；
//     再深就属于"整棵树扫库"，不在本播放器的范围。
//   · 不存在的条目跳过（拖放里混进快捷方式是常事）。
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

// 默认递归层数：0 = 只看文件夹本身；2 = 文件夹 + 两层子目录（覆盖 CD1/CD2 的常见布局）
inline constexpr int kDefaultScanDepth = 2;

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

namespace scan_detail {

struct Entry {
    std::string key;   // 排序键（小写文件名）
    std::string tie;   // 次级键（完整路径），保证稳定
    std::filesystem::path path;
    bool is_dir = false;
};

// 读一层的条目（已排序）
inline std::vector<Entry> list_sorted(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    std::vector<Entry> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        std::error_code ec2;
        const bool is_dir = e.is_directory(ec2);
        if (!is_dir && !e.is_regular_file(ec2)) { continue; }
        const fs::path& p = e.path();
        if (!is_dir && !is_supported_media(p)) { continue; }
        Entry it;
        it.key = scan_sort_key(p);
        it.tie = p.string();
        it.path = p;
        it.is_dir = is_dir;
        out.push_back(std::move(it));
    }
    std::sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) {
        if (a.key != b.key) { return a.key < b.key; }
        return a.tie < b.tie;
    });
    return out;
}

// 递归收集：**先文件、后子目录**；目录层数受 depth 限制
inline void collect(const std::filesystem::path& dir, int depth_left, std::vector<std::string>* out) {
    if (depth_left < 0) { return; }
    const std::vector<Entry> entries = list_sorted(dir);
    for (const Entry& e : entries) {
        if (!e.is_dir) { out->push_back(e.path.string()); }
    }
    if (depth_left == 0) { return; }
    for (const Entry& e : entries) {
        if (e.is_dir) { collect(e.path, depth_left - 1, out); }
    }
}

}  // namespace scan_detail

// 展开：输入若干路径（文件或文件夹），输出按规则排好序的媒体文件路径列表。
[[nodiscard]] inline std::vector<std::string> scan_media_paths(
    const std::vector<std::string>& roots, int max_depth = kDefaultScanDepth) {
    namespace fs = std::filesystem;
    if (max_depth < 0) { max_depth = 0; }

    // 顶层条目：同样按名字排序，文件与文件夹混排（用户口径："按各自的名字排序"）
    std::vector<scan_detail::Entry> top;
    std::error_code ec;
    for (const std::string& r : roots) {
        const fs::path p(r);
        if (r.empty() || !fs::exists(p, ec)) { continue; }
        scan_detail::Entry it;
        it.key = scan_sort_key(p);
        it.tie = p.string();
        it.path = p;
        it.is_dir = fs::is_directory(p, ec);
        if (!it.is_dir && !is_supported_media(p)) { continue; }
        top.push_back(std::move(it));
    }
    std::sort(top.begin(), top.end(), [](const scan_detail::Entry& a, const scan_detail::Entry& b) {
        if (a.key != b.key) { return a.key < b.key; }
        return a.tie < b.tie;
    });

    std::vector<std::string> out;
    for (const auto& e : top) {
        if (!e.is_dir) {
            out.push_back(e.path.string());
        } else {
            scan_detail::collect(e.path, max_depth, &out);
        }
    }
    return out;
}

}  // namespace hrp::player
