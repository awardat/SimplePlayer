// 无标签时的命名兜底（用户口径 2026-10-23）。
//
// 为什么要用例咬：这套规则全是字符串边界（cd1 / Disc 2 / cd1 bonus / CD / 无上级目录），
// 单靠人眼看界面"差不多对"很容易漏掉一边。下面的样例里有一条是**用户给的实测路径**。
//
// 说明：判据框架的打印流是 char 的（std::ostringstream），喂 std::wstring 编不过；
//   所以这里把结果窄化成 std::string 再比 —— 样例全是 ASCII，窄化不丢信息。
#include <hrp/media_naming.hpp>

#include <string>

#include "test_framework.hpp"

namespace naming = hrp::core::naming;

namespace {

std::string narrow(const std::wstring& w) {
    std::string out;
    out.reserve(w.size());
    for (const wchar_t c : w) { out.push_back(c < 0x80 ? static_cast<char>(c) : '?'); }
    return out;
}

std::string album_of(const wchar_t* path) { return narrow(naming::album_from_path(path)); }

}  // namespace

// ① 分盘目录的判定：正例
HRP_TEST(naming_disc_folder_pattern) {
    HRP_CHECK(naming::is_disc_folder(L"cd1"));
    HRP_CHECK(naming::is_disc_folder(L"CD2"));
    HRP_CHECK(naming::is_disc_folder(L"Disc 1"));
    HRP_CHECK(naming::is_disc_folder(L"disc_3"));
    HRP_CHECK(naming::is_disc_folder(L"cd-04"));
    HRP_CHECK(naming::is_disc_folder(L"cd 12"));
    HRP_CHECK(naming::is_disc_folder(L"CD1"));            // 全大写
}

// ② 反例：这些**不是**分盘目录（否则会把无关目录拼到专辑名里）
HRP_TEST(naming_disc_folder_negatives) {
    HRP_CHECK(!naming::is_disc_folder(L"cd"));            // 没有数字
    HRP_CHECK(!naming::is_disc_folder(L"cd1 bonus"));     // 数字后面还有字
    HRP_CHECK(!naming::is_disc_folder(L"cdx"));
    HRP_CHECK(!naming::is_disc_folder(L"acd1"));
    HRP_CHECK(!naming::is_disc_folder(L" Cd1"));          // 前导空格不算（真实目录名极少这样）
    HRP_CHECK(!naming::is_disc_folder(L""));              // 空串不能崩
}

// ③ 用户给的实测结构：专辑名 = 上一级 + "_" + cd1
HRP_TEST(naming_album_fallback_joins_disc_folder) {
    const std::wstring p =
        L"D:\\Music\\wav.EVA.CD.SOUNDTRACKS EVANGELION 3.0+1.0 HRICE UPON A TIME original sound "
        L"track\\cd1\\01. paris.wav";
    HRP_CHECK_EQ(album_of(p.c_str()),
                 std::string("wav.EVA.CD.SOUNDTRACKS EVANGELION 3.0+1.0 HRICE UPON A TIME original sound "
                             "track_cd1"));
}

// ④ 普通目录：专辑名就是文件夹名；没有目录时返回空串（由调用方决定显示什么）
HRP_TEST(naming_album_fallback_plain_folder) {
    HRP_CHECK_EQ(album_of(L"D:\\Music\\Album\\01.flac"), std::string("Album"));
    HRP_CHECK_EQ(album_of(L"01.flac"), std::string());
    // 只有一层（"cd1\x.wav"）：没有上一级可拼，就只给 cd1 本身
    HRP_CHECK_EQ(album_of(L"cd1\\x.wav"), std::string("cd1"));
    // 反斜杠/正斜杠都要能分
    HRP_CHECK_EQ(album_of(L"D:/Music/Album/cd2/01.flac"), std::string("Album_cd2"));
}
