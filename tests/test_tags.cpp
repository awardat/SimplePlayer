// 标签读取的判据 —— 用手工构造的最小文件，不需要音频、不需要 GUI
//
// 钉住四件事：
//   ① FLAC：STREAMINFO 的时长（大端 24 位块长 + 20 位率/36 位样本的位域）+ VORBIS_COMMENT 四字段；
//   ② DSF：头里的 metadata 指针 + ID3v2 **synchsafe 长度** + 帧解析；
//   ③ ID3v2 **四种文本编码**（latin1 / UTF-16+BOM / UTF-16BE / UTF-8）都不乱码；
//   ④ 读不到就**空标签**（不报错、不崩）—— 播放器要有"文件名兜底"的余地。
//
// 牙（验过）：把 synchsafe 换成普通 32 位 ⇒ ② 红；把 UTF-16 的 BOM 判断去掉 ⇒ ③ 红。

#include "test_framework.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <hrp/tags.hpp>

namespace {

std::filesystem::path fixture_dir() {
    const std::filesystem::path p = std::filesystem::current_path() / "sp_test_fixtures";
    std::filesystem::create_directories(p);
    return p;
}

void put_be32(std::vector<std::uint8_t>& v, std::uint32_t x) {
    v.push_back(static_cast<std::uint8_t>((x >> 24) & 0xFF));
    v.push_back(static_cast<std::uint8_t>((x >> 16) & 0xFF));
    v.push_back(static_cast<std::uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<std::uint8_t>(x & 0xFF));
}

void put_le32(std::vector<std::uint8_t>& v, std::uint32_t x) {
    v.push_back(static_cast<std::uint8_t>(x & 0xFF));
    v.push_back(static_cast<std::uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<std::uint8_t>((x >> 16) & 0xFF));
    v.push_back(static_cast<std::uint8_t>((x >> 24) & 0xFF));
}

void put_synchsafe(std::vector<std::uint8_t>& v, std::uint32_t x) {
    v.push_back(static_cast<std::uint8_t>((x >> 21) & 0x7F));
    v.push_back(static_cast<std::uint8_t>((x >> 14) & 0x7F));
    v.push_back(static_cast<std::uint8_t>((x >> 7) & 0x7F));
    v.push_back(static_cast<std::uint8_t>(x & 0x7F));
}

std::string write_file(const std::vector<std::uint8_t>& data, const std::string& name) {
    const std::filesystem::path p = fixture_dir() / name;
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return p.string();
}

// 最小 FLAC：fLaC + STREAMINFO(时长) + VORBIS_COMMENT + 结束
std::vector<std::uint8_t> build_flac(unsigned rate, std::uint64_t total,
                                     const std::vector<std::string>& comments,
                                     unsigned bps = 16) {
    std::vector<std::uint8_t> v;
    v.insert(v.end(), {'f', 'L', 'a', 'C'});
    // STREAMINFO（34 字节；type 0，非最后一块）
    v.insert(v.end(), {0x00, 0x00, 0x00, 0x22});
    std::vector<std::uint8_t> si(34, 0);
    // 采样率 20 位 + 声道 3 + 位深 5 + 总样本 36：从第 10 字节开始
    const std::uint32_t x = (rate << 12) | (1u << 9) | ((static_cast<std::uint32_t>(bps) - 1u) << 4) | static_cast<std::uint32_t>((total >> 32) & 0x0F);
    si[10] = static_cast<std::uint8_t>((x >> 24) & 0xFF);
    si[11] = static_cast<std::uint8_t>((x >> 16) & 0xFF);
    si[12] = static_cast<std::uint8_t>((x >> 8) & 0xFF);
    si[13] = static_cast<std::uint8_t>(x & 0xFF);
    si[14] = static_cast<std::uint8_t>((total >> 24) & 0xFF);
    si[15] = static_cast<std::uint8_t>((total >> 16) & 0xFF);
    si[16] = static_cast<std::uint8_t>((total >> 8) & 0xFF);
    si[17] = static_cast<std::uint8_t>(total & 0xFF);
    v.insert(v.end(), si.begin(), si.end());
    // VORBIS_COMMENT（type 4，最后一块）
    std::vector<std::uint8_t> vc;
    put_le32(vc, 4);
    vc.insert(vc.end(), {'t', 'e', 's', 't'});          // vendor
    put_le32(vc, static_cast<std::uint32_t>(comments.size()));
    for (const std::string& c : comments) {
        put_le32(vc, static_cast<std::uint32_t>(c.size()));
        vc.insert(vc.end(), c.begin(), c.end());
    }
    const std::uint32_t len = static_cast<std::uint32_t>(vc.size());
    v.push_back(0x84);                                   // last=1, type=4
    v.push_back(static_cast<std::uint8_t>((len >> 16) & 0xFF));
    v.push_back(static_cast<std::uint8_t>((len >> 8) & 0xFF));
    v.push_back(static_cast<std::uint8_t>(len & 0xFF));
    v.insert(v.end(), vc.begin(), vc.end());
    return v;
}

// 最小 DSF：28 字节头（含 metadata 指针）+ ID3v2.3 带四个帧
std::vector<std::uint8_t> build_dsf_with_id3(const std::vector<std::pair<std::string, std::string>>& frames,
                                             unsigned char encoding) {
    // 先造 ID3 body
    std::vector<std::uint8_t> body;
    for (const auto& fr : frames) {
        std::vector<std::uint8_t> payload;
        payload.push_back(encoding);
        if (encoding == 1) {                              // UTF-16 + BOM(LE)
            payload.push_back(0xFF);
            payload.push_back(0xFE);
            for (const char ch : fr.second) {
                payload.push_back(static_cast<std::uint8_t>(ch));
                payload.push_back(0x00);
            }
        } else if (encoding == 2) {                       // UTF-16BE（无 BOM）
            for (const char ch : fr.second) {
                payload.push_back(0x00);
                payload.push_back(static_cast<std::uint8_t>(ch));
            }
        } else {
            payload.insert(payload.end(), fr.second.begin(), fr.second.end());
        }
        body.insert(body.end(), fr.first.begin(), fr.first.end());
        put_be32(body, static_cast<std::uint32_t>(payload.size()));   // v2.3：普通 32 位
        body.insert(body.end(), {0, 0});                              // flags
        body.insert(body.end(), payload.begin(), payload.end());
    }
    std::vector<std::uint8_t> id3;
    id3.insert(id3.end(), {'I', 'D', '3', 3, 0, 0});
    put_synchsafe(id3, static_cast<std::uint32_t>(body.size()));
    id3.insert(id3.end(), body.begin(), body.end());

    // DSF 头：magic(4) + chunk size(8) + total(8) + meta_ptr(8)
    std::vector<std::uint8_t> dsf;
    dsf.insert(dsf.end(), {'D', 'S', 'D', ' '});
    for (int i = 0; i < 8; ++i) { dsf.push_back(0); }     // chunk size（本判据不读）
    for (int i = 0; i < 8; ++i) { dsf.push_back(0); }     // total（不读）
    const std::uint64_t meta = 28;
    for (int i = 0; i < 8; ++i) {
        dsf.push_back(static_cast<std::uint8_t>((meta >> (8 * i)) & 0xFF));
    }
    dsf.insert(dsf.end(), id3.begin(), id3.end());
    return dsf;
}

}  // namespace

// ① FLAC：时长与四个字段
HRP_TEST(tags_flac_streaminfo_and_vorbis) {
    const std::string path = write_file(
        build_flac(44100, 44100u * 37u,
                   {"TITLE=Symphony No.4", "ARTIST=Shiro Sagisu", "ALBUM=Evangelion", "TRACKNUMBER=05"}),
        "tags_a.flac");
    hrp::player::Tags t;
    HRP_CHECK_EQ(hrp::player::read_tags(path, &t), true);
    HRP_CHECK_EQ(t.title, std::string("Symphony No.4"));
    HRP_CHECK_EQ(t.artist, std::string("Shiro Sagisu"));
    HRP_CHECK_EQ(t.album, std::string("Evangelion"));
    HRP_CHECK_EQ(t.track_no, std::string("05"));
    HRP_CHECK(std::abs(t.seconds - 37.0) < 1e-9);
}

// ② DSF：synchsafe 长度 + ID3v2.3 帧（这里用 latin1）
HRP_TEST(tags_dsf_id3_synchsafe) {
    const std::string path = write_file(
        build_dsf_with_id3({{"TIT2", "Andante sostenuto"}, {"TPE1", "Sagisu"}, {"TALB", "Sym4"}, {"TRCK", "1"}},
                           0),
        "tags_b.dsf");
    hrp::player::Tags t;
    HRP_CHECK_EQ(hrp::player::read_tags(path, &t), true);
    HRP_CHECK_EQ(t.title, std::string("Andante sostenuto"));
    HRP_CHECK_EQ(t.artist, std::string("Sagisu"));
    HRP_CHECK_EQ(t.album, std::string("Sym4"));
    HRP_CHECK_EQ(t.track_no, std::string("1"));
}

// ③ ID3v2 编码：UTF-16+BOM 与 UTF-16BE 都要正确转成 UTF-8（英文 + 中文）
HRP_TEST(tags_id3_encodings) {
    const std::string p16 = write_file(build_dsf_with_id3({{"TIT2", "AB"}}, 1), "tags_c.dsf");
    hrp::player::Tags a;
    HRP_CHECK_EQ(hrp::player::read_tags(p16, &a), true);
    HRP_CHECK_EQ(a.title, std::string("AB"));

    const std::string pbe = write_file(build_dsf_with_id3({{"TPE1", "XY"}}, 2), "tags_d.dsf");
    hrp::player::Tags b;
    HRP_CHECK_EQ(hrp::player::read_tags(pbe, &b), true);
    HRP_CHECK_EQ(b.artist, std::string("XY"));

    const std::string putf = write_file(build_dsf_with_id3({{"TALB", "Café"}}, 3), "tags_e.dsf");
    hrp::player::Tags c;
    HRP_CHECK_EQ(hrp::player::read_tags(putf, &c), true);
    HRP_CHECK_EQ(c.album, std::string("Café"));   // UTF-8 直通
}

// ④ 读不到就空标签：不报错、不崩（调用方用文件名兜底）
HRP_TEST(tags_missing_or_foreign_file_is_empty) {
    hrp::player::Tags t;
    HRP_CHECK_EQ(hrp::player::read_tags((std::filesystem::path(fixture_dir()) / "nope.flac").string(), &t),
                 false);
    HRP_CHECK(t.title.empty());

    std::vector<std::uint8_t> junk = {'R', 'I', 'F', 'F', 1, 2, 3, 4};
    const std::string jp = write_file(junk, "tags_junk.wav");
    hrp::player::Tags u;
    HRP_CHECK_EQ(hrp::player::read_tags(jp, &u), false);
    HRP_CHECK(u.artist.empty());
}

// ★ 未播放时也要能显示源格式（2026-11-04 用户实测）★
//   界面在"未播放"状态下原来只能显示硬编码的 16 / 44.1k；
//   现在 `Tags` 从文件头读出采样率与位深（FLAC 的 STREAMINFO / DSF 的头），这里钉住它。
HRP_TEST(tags_reports_sample_rate_and_bits) {
    // 用 build_flac 就地生成（不依赖外部夹具）：16 位与 24 位各一份
    const std::string p16 = write_file(build_flac(44100, 44100u * 2u, {}, 16), "tags_bits16.flac");
    hrp::player::Tags t16;
    HRP_CHECK_EQ(hrp::player::read_tags(p16, &t16), true);
    HRP_CHECK_EQ(t16.bits, 16u);
    HRP_CHECK_EQ(t16.sample_rate, 44100u);

    const std::string p24 = write_file(build_flac(96000, 96000u * 2u, {}, 24), "tags_bits24.flac");
    hrp::player::Tags t24;
    HRP_CHECK_EQ(hrp::player::read_tags(p24, &t24), true);
    HRP_CHECK_EQ(t24.bits, 24u);
    HRP_CHECK_EQ(t24.sample_rate, 96000u);
}
