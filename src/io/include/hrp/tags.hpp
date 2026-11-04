// 标签读取（M5 第 3 步）—— 只读**元数据**，不解码音频
//
// 支持：
//   · FLAC：`fLaC` + METADATA_BLOCK 里的 STREAMINFO（时长）与 VORBIS_COMMENT（TITLE/ARTIST/ALBUM/TRACKNUMBER）
//   · DSF ：ID3v2（在头里的 metadata 指针处）—— TIT2/TPE1/TALB/TRCK
//
// ★ 为什么单独成库并单测 ★ 标签解析是"看起来简单、坑很多"的典型：
//   ID3v2 的 **synchsafe 长度**、四种文本编码（latin1 / UTF-16 带 BOM / UTF-16BE / UTF-8）、
//   FLAC 块是**大端 24 位长度**……错一个字节，界面上就是乱码或者空行。
//   这些都能在没有音频、没有 GUI 的情况下用**手工构造的最小文件**钉死。
//
// 失败语义：**空标签而不是报错** —— 标签读不到不该让播放失败（文件名兜底）。

#pragma once

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>

#include <hrp/utf8_path.hpp>

namespace hrp::player {

struct Tags {
    std::string title;
    std::string artist;
    std::string album;
    std::string track_no;
    double seconds = 0.0;      // 0 = 未知
  // ★ 源格式（2026-11-04）★ 界面在"未播放"时也要能显示源文件的采样率/位深，
  //   否则只能显示一个硬编码的默认值（用户实测：选中 24/96 的曲子却显示 16/44.1k）。
  //   这里从文件头顺手读出来（FLAC 的 STREAMINFO / DSF 的头），读不到就留 0。
  unsigned sample_rate = 0;  // 0 = 未知
  unsigned bits = 0;         // 0 = 未知（DSF 为 1）
};

namespace tags_detail {

inline std::uint32_t be32(const unsigned char* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

inline std::uint32_t le32(const unsigned char* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

// ID3v2 的 synchsafe：每字节只用低 7 位
inline std::uint32_t synchsafe32(const unsigned char* p) {
    return (static_cast<std::uint32_t>(p[0] & 0x7F) << 21) |
           (static_cast<std::uint32_t>(p[1] & 0x7F) << 14) |
           (static_cast<std::uint32_t>(p[2] & 0x7F) << 7) |
           static_cast<std::uint32_t>(p[3] & 0x7F);
}

inline std::string upper(std::string s) {
    for (char& c : s) {
        if (c >= 'a' && c <= 'z') { c = static_cast<char>(c - 'a' + 'A'); }
    }
    return s;
}

// UTF-16 → UTF-8（BOM 已由调用方处理：这里假定是**小端**）
inline std::string utf16le_to_utf8(const unsigned char* p, std::size_t bytes) {
    std::string out;
    for (std::size_t i = 0; i + 1 < bytes; i += 2) {
        const std::uint32_t u = static_cast<std::uint32_t>(p[i]) | (static_cast<std::uint32_t>(p[i + 1]) << 8);
        if (u == 0) { break; }
        if (u < 0x80) {
            out.push_back(static_cast<char>(u));
        } else if (u < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (u >> 6)));
            out.push_back(static_cast<char>(0x80 | (u & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (u >> 12)));
            out.push_back(static_cast<char>(0x80 | ((u >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (u & 0x3F)));
        }
    }
    return out;
}

inline std::string utf16be_to_utf8(const unsigned char* p, std::size_t bytes) {
    std::string out;
    for (std::size_t i = 0; i + 1 < bytes; i += 2) {
        const std::uint32_t u = (static_cast<std::uint32_t>(p[i]) << 8) | static_cast<std::uint32_t>(p[i + 1]);
        if (u == 0) { break; }
        if (u < 0x80) {
            out.push_back(static_cast<char>(u));
        } else if (u < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (u >> 6)));
            out.push_back(static_cast<char>(0x80 | (u & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (u >> 12)));
            out.push_back(static_cast<char>(0x80 | ((u >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (u & 0x3F)));
        }
    }
    return out;
}

// ID3v2 文本帧：首字节是编码，其后是文本（可能带 BOM、可能以 NUL 结尾）
inline std::string id3_text(const unsigned char* p, std::size_t n) {
    if (n == 0) { return std::string(); }
    const unsigned char enc = p[0];
    const unsigned char* body = p + 1;
    std::size_t len = n - 1;
    if (enc == 0) {                                   // latin1
        std::string s(reinterpret_cast<const char*>(body), len);
        const std::size_t z = s.find('\0');
        if (z != std::string::npos) { s.resize(z); }
        return s;
    }
    if (enc == 3) {                                   // UTF-8
        std::string s(reinterpret_cast<const char*>(body), len);
        const std::size_t z = s.find('\0');
        if (z != std::string::npos) { s.resize(z); }
        return s;
    }
    if (enc == 1) {                                   // UTF-16 + BOM
        if (len >= 2 && body[0] == 0xFF && body[1] == 0xFE) {
            return utf16le_to_utf8(body + 2, len - 2);
        }
        if (len >= 2 && body[0] == 0xFE && body[1] == 0xFF) {
            return utf16be_to_utf8(body + 2, len - 2);
        }
        return utf16le_to_utf8(body, len);            // 无 BOM 时按小端（常见）
    }
    if (enc == 2) { return utf16be_to_utf8(body, len); }   // UTF-16BE
    return std::string();
}

}  // namespace tags_detail

// DSF：读头里的 metadata 指针，解析 ID3v2 的四个帧
inline bool read_dsf_tags(const std::string& path, Tags* out) {
    std::FILE* f = hrp::core::open_utf8_read(path);
    if (f == nullptr) { return false; }
    unsigned char hdr[28] = {};
    if (std::fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) || std::memcmp(hdr, "DSD ", 4) != 0) {
        std::fclose(f);
        return false;
    }
    // DSF 头（28 字节）：16..19 = 采样率（LE uint32），20 = 每样本位数（1 表示 1-bit DSD）
    out->sample_rate = static_cast<unsigned>(hdr[16]) | (static_cast<unsigned>(hdr[17]) << 8) |
                       (static_cast<unsigned>(hdr[18]) << 16) | (static_cast<unsigned>(hdr[19]) << 24);
    out->bits = hdr[20];
    const std::uint64_t meta_ptr = (static_cast<std::uint64_t>(hdr[20]) << 0) |
                                   (static_cast<std::uint64_t>(hdr[21]) << 8) |
                                   (static_cast<std::uint64_t>(hdr[22]) << 16) |
                                   (static_cast<std::uint64_t>(hdr[23]) << 24) |
                                   (static_cast<std::uint64_t>(hdr[24]) << 32) |
                                   (static_cast<std::uint64_t>(hdr[25]) << 40) |
                                   (static_cast<std::uint64_t>(hdr[26]) << 48) |
                                   (static_cast<std::uint64_t>(hdr[27]) << 56);
    if (meta_ptr == 0 || std::fseek(f, static_cast<long>(meta_ptr), SEEK_SET) != 0) {
        std::fclose(f);
        return false;
    }
    unsigned char ih[10] = {};
    if (std::fread(ih, 1, sizeof(ih), f) != sizeof(ih) || std::memcmp(ih, "ID3", 3) != 0) {
        std::fclose(f);
        return false;
    }
    const unsigned char ver = ih[3];
    const std::uint32_t size = tags_detail::synchsafe32(ih + 6);
    std::string body(size, '\0');
    if (size > 0 && std::fread(body.data(), 1, size, f) != size) {
        std::fclose(f);
        return false;
    }
    std::fclose(f);

    const auto* p = reinterpret_cast<const unsigned char*>(body.data());
    std::size_t pos = 0;
    while (pos + 10 <= size) {
        const std::string id(reinterpret_cast<const char*>(p + pos), 4);
        if (id[0] == '\0') { break; }
        std::uint32_t fsz = 0;
        if (ver >= 4) {
            fsz = tags_detail::synchsafe32(p + pos + 4);
        } else {
            fsz = tags_detail::be32(p + pos + 4);
        }
        const std::size_t data_off = pos + 10;
        if (fsz == 0 || data_off + fsz > size) { break; }
        const std::string text = tags_detail::id3_text(p + data_off, fsz);
        if (id == "TIT2") { out->title = text; }
        else if (id == "TPE1") { out->artist = text; }
        else if (id == "TALB") { out->album = text; }
        else if (id == "TRCK") { out->track_no = text; }
        pos = data_off + fsz;
    }
    return true;
}

// FLAC：STREAMINFO 给时长，VORBIS_COMMENT 给四个字段
inline bool read_flac_tags(const std::string& path, Tags* out) {
    std::FILE* f = hrp::core::open_utf8_read(path);
    if (f == nullptr) { return false; }
    char magic[4] = {};
    if (std::fread(magic, 1, 4, f) != 4 || std::memcmp(magic, "fLaC", 4) != 0) {
        std::fclose(f);
        return false;
    }
    bool last = false;
    while (!last) {
        unsigned char bh[4] = {};
        if (std::fread(bh, 1, 4, f) != 4) { break; }
        last = (bh[0] & 0x80) != 0;
        const unsigned type = bh[0] & 0x7F;
        const std::uint32_t len = (static_cast<std::uint32_t>(bh[1]) << 16) |
                                  (static_cast<std::uint32_t>(bh[2]) << 8) | static_cast<std::uint32_t>(bh[3]);
        std::string body(len, '\0');
        if (len > 0 && std::fread(body.data(), 1, len, f) != len) { break; }
        if (type == 0 && len >= 18) {                       // STREAMINFO
            const auto* p = reinterpret_cast<const unsigned char*>(body.data());
            const std::uint32_t x = tags_detail::be32(p + 10);
            const unsigned rate = x >> 12;
            // STREAMINFO 的这 24 位是 rate(20) | channels-1(3) | bps-1(5)
            const unsigned bps = ((x >> 4) & 0x1Fu) + 1u;
            const std::uint64_t total = ((static_cast<std::uint64_t>(x & 0x0F)) << 32) |
                                        tags_detail::be32(p + 14);
            out->sample_rate = rate;
            out->bits = bps;
            if (rate != 0 && total != 0) {
                out->seconds = static_cast<double>(total) / static_cast<double>(rate);
            }
        } else if (type == 4 && len >= 8) {                 // VORBIS_COMMENT
            const auto* p = reinterpret_cast<const unsigned char*>(body.data());
            const std::uint32_t vlen = tags_detail::le32(p);
            std::size_t pos = 4 + vlen;
            if (pos + 4 <= len) {
                const std::uint32_t count = tags_detail::le32(p + pos);
                pos += 4;
                for (std::uint32_t i = 0; i < count && pos + 4 <= len; ++i) {
                    const std::uint32_t clen = tags_detail::le32(p + pos);
                    pos += 4;
                    if (pos + clen > len) { break; }
                    const std::string kv(reinterpret_cast<const char*>(p + pos), clen);
                    pos += clen;
                    const std::size_t eq = kv.find('=');
                    if (eq == std::string::npos) { continue; }
                    const std::string key = tags_detail::upper(kv.substr(0, eq));
                    const std::string val = kv.substr(eq + 1);
                    if (key == "TITLE") { out->title = val; }
                    else if (key == "ARTIST") { out->artist = val; }
                    else if (key == "ALBUM") { out->album = val; }
                    else if (key == "TRACKNUMBER") { out->track_no = val; }
                }
            }
        }
    }
    std::fclose(f);
    return true;
}

// 统一入口：按魔数选择（不看扩展名）。失败返回 false 且 `out` 保持默认（空标签）。
inline bool read_tags(const std::string& path, Tags* out) {
    if (out == nullptr) { return false; }
    std::FILE* f = hrp::core::open_utf8_read(path);
    if (f == nullptr) { return false; }
    char magic[4] = {};
    const std::size_t got = std::fread(magic, 1, 4, f);
    std::fclose(f);
    if (got != 4) { return false; }
    if (std::memcmp(magic, "fLaC", 4) == 0) { return read_flac_tags(path, out); }
    if (std::memcmp(magic, "DSD ", 4) == 0) { return read_dsf_tags(path, out); }
    return false;
}

}  // namespace hrp::player
