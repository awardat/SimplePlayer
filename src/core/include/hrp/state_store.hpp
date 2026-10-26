// 界面状态持久化（M5）—— 纯文本、纯数据、无 GUI 依赖
//
// 保存什么（用户口径 2026-10-21）：
//   · 声卡选择（设备 id/名字）· 播放列表（文件路径，按列表顺序）· 最后播放的曲目（**索引 + 路径**）
//   · 音量（dB）· SRC 档位
// **不保存暂停状态** —— 明确写在类型里：本结构没有 paused 字段，
// 也就不可能"忘了排除"（少一个字段比多一条注释可靠）。
//
// 格式（人可读、可手改、坏行跳过而不是整份失败）：
//   version=1
//   device=<label>[tab]<id>
//   gain_db=-12.0
//   src_tier=2
//   last_index=3
//   last_path=D:\music\a.flac
//   track=<path>        ← 每个曲目一行，按列表顺序
//
// ★ 为什么要单独成库并单测 ★ 状态文件是"跨版本、跨机器"的东西，
// 一旦写歪，用户下次启动就是崩溃或空列表，而这类 bug 只在**重启后**才出现，最难查。

#pragma once

#include <cstdlib>
#include <string>
#include <vector>

namespace hrp::player {

struct UiState {
    std::string device_label;
    std::string device_id;
    double gain_db = 0.0;
    int src_tier = 0;
    int bits_mode = 0;      // ★ 2026-10-23 起 0 = **旁通**（按源位深）；1 = auto(32→24→16)；16/24/32 = 指定
    int gapless = 0;        // 1 = 无缝播放（预读下一曲、流不中断）；默认关
    int last_index = -1;              // -1 = 没有
    std::string last_path;
    std::vector<std::string> tracks;   // 播放列表（顺序即列表顺序）

    [[nodiscard]] bool empty() const noexcept { return tracks.empty() && device_label.empty(); }
};

namespace state_detail {

inline std::string fmt_double(double v) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.2f", v);
    return buf;
}

inline int to_int(const std::string& s, int fallback) {
    if (s.empty()) { return fallback; }
    char* end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str()) { return fallback; }
    return static_cast<int>(v);
}

inline double to_double(const std::string& s, double fallback) {
    if (s.empty()) { return fallback; }
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str()) { return fallback; }
    return v;
}

}  // namespace state_detail

// 序列化（**逐行**；路径里允许出现空格和非 ASCII，原样写）
[[nodiscard]] inline std::string state_serialize(const UiState& s) {
    std::string out;
    out += "version=1\n";
    out += "device=";
    out += s.device_label;
    out += '\t';
    out += s.device_id;
    out += '\n';
    out += "gain_db=" + state_detail::fmt_double(s.gain_db) + "\n";
    out += "src_tier=" + std::to_string(s.src_tier) + "\n";
    out += "bits_mode=" + std::to_string(s.bits_mode) + "\n";
    out += "gapless=" + std::to_string(s.gapless) + "\n";
    out += "last_index=" + std::to_string(s.last_index) + "\n";
    out += "last_path=" + s.last_path + "\n";
    for (const std::string& t : s.tracks) {
        out += "track=";
        out += t;
        out += '\n';
    }
    return out;
}

// 反序列化：**坏行/未知键跳过**，绝不因为一行坏掉就丢掉整份状态
[[nodiscard]] inline UiState state_parse(const std::string& text) {
    UiState s;
    std::size_t pos = 0;
    // ★ 记事本/其它编辑器存出来的 CRLF 与 UTF-8 BOM 都要吃掉（2026-10-22 实测事故）★
    //   我们的写入是 LF；但这份文件在发布说明里写明"可手改"。用户用记事本保存会变成 CRLF，
    //   于是 `track=` 的值尾部多一个 '\r' ⇒ 打开文件失败，而报错里那个字符**看不见**
    //   （实测：GUI 报"打不开：…\\x.wav"，文件明明能播）。
    //   顺带吃掉首行 BOM，免得第一个键变成 "\xEF\xBB\xBFversion"。
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
        pos = 3;
    }
    while (pos <= text.size()) {
        const std::size_t nl = text.find('\n', pos);
        std::string line =
            (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? text.size() + 1 : nl + 1;
        if (!line.empty() && line.back() == '\r') { line.pop_back(); }   // CRLF ⇒ LF
        if (line.empty()) { continue; }
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) { continue; }
        const std::string key = line.substr(0, eq);
        const std::string val = line.substr(eq + 1);
        if (key == "device") {
            const std::size_t tab = val.find('\t');
            if (tab == std::string::npos) {
                s.device_label = val;
            } else {
                s.device_label = val.substr(0, tab);
                s.device_id = val.substr(tab + 1);
            }
        } else if (key == "gain_db") {
            s.gain_db = state_detail::to_double(val, 0.0);
        } else if (key == "src_tier") {
            s.src_tier = state_detail::to_int(val, 0);
        } else if (key == "bits_mode") {
            s.bits_mode = state_detail::to_int(val, 0);
        } else if (key == "gapless") {
            s.gapless = state_detail::to_int(val, 0);
        } else if (key == "last_index") {
            s.last_index = state_detail::to_int(val, -1);
        } else if (key == "last_path") {
            s.last_path = val;
        } else if (key == "track") {
            if (!val.empty()) { s.tracks.push_back(val); }
        }
        // 其它键（含 version）：忽略，保持向前兼容
    }
    // 越界的 last_index 视为没有（防止手改文件或列表变短后取错）
    if (s.last_index < 0 || s.last_index >= static_cast<int>(s.tracks.size())) { s.last_index = -1; }
    return s;
}

}  // namespace hrp::player
