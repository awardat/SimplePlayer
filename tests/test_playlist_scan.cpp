// 拖放扫描/排序的判据 —— **不需要 GUI、不需要设备**
//
// 规则（用户口径）：支持的扩展名 .flac/.wav/.dsf；文件按文件名正序；
// 文件夹按文件夹名正序，其内文件再按文件名正序；不递归子目录；不支持的扩展名丢弃。
//
// 牙（验过）：把排序改成反序 ⇒ 用例 ① 失败；把"不递归"改成递归 ⇒ 用例 ③ 失败；
//             把扩展名过滤去掉 ⇒ 用例 ② 失败。

#include "test_framework.hpp"

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <hrp/playlist_scan.hpp>

namespace {

std::filesystem::path make_root(const std::string& tag) {
    const std::filesystem::path p =
        std::filesystem::current_path() / "sp_test_fixtures" / ("scan_" + tag);
    std::filesystem::remove_all(p);
    std::filesystem::create_directories(p);
    return p;
}

void touch(const std::filesystem::path& p) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f << "x";
}

std::vector<std::string> names(const std::vector<std::string>& paths) {
    std::vector<std::string> out;
    for (const auto& p : paths) { out.push_back(std::filesystem::path(p).filename().string()); }
    return out;
}

}  // namespace

// ① 文件按文件名正序；不支持的扩展名被丢掉
HRP_TEST(playlist_scan_sorts_files_by_name_and_filters_extensions) {
    const auto root = make_root("files");
    touch(root / "c.flac");
    touch(root / "a.wav");
    touch(root / "b.dsf");
    touch(root / "z.txt");        // 不支持
    touch(root / "B.FLAC");       // 大小写：应与 b.dsf 相邻但排在 b 前（'b' < 'b'? 用 key 比较：'b.flac' vs 'b.dsf'）

    const auto out = hrp::player::scan_media_paths({root.string()});
    const auto n = names(out);
    HRP_CHECK_EQ(n.size(), 4u);
    HRP_CHECK_EQ(n[0], std::string("a.wav"));
    // 'b.dsf' < 'b.flac'（第 3 个字符 'd' < 'f'）⇒ 大小写不敏感、按 key 比较
    HRP_CHECK_EQ(n[1], std::string("b.dsf"));
    HRP_CHECK_EQ(n[2], std::string("B.FLAC"));
    HRP_CHECK_EQ(n[3], std::string("c.flac"));
}

// ② 多个文件夹：按文件夹名正序，其内再按文件名正序
HRP_TEST(playlist_scan_orders_folders_then_files) {
    const auto root = make_root("folders");
    touch(root / "zebra" / "2.flac");
    touch(root / "zebra" / "1.flac");
    touch(root / "alpha" / "b.wav");
    touch(root / "alpha" / "a.wav");
    touch(root / "alpha" / "note.txt");   // 不支持

    const auto out = hrp::player::scan_media_paths({(root / "zebra").string(), (root / "alpha").string()});
    const auto n = names(out);
    HRP_CHECK_EQ(n.size(), 4u);
    HRP_CHECK_EQ(n[0], std::string("a.wav"));    // alpha 先（文件夹名正序）
    HRP_CHECK_EQ(n[1], std::string("b.wav"));
    HRP_CHECK_EQ(n[2], std::string("1.flac"));   // 再 zebra，内部按名
    HRP_CHECK_EQ(n[3], std::string("2.flac"));
}

// ③ 递归 **最多 depth 层**（默认 2）：CD1/CD2 收得到，再深的不收；同一层先文件后子目录
HRP_TEST(playlist_scan_recurses_one_or_two_levels_only) {
    const auto root = make_root("depth");
    touch(root / "top.flac");                    // 第 0 层
    touch(root / "CD1" / "1.flac");              // 第 1 层
    touch(root / "CD2" / "2.flac");              // 第 1 层
    touch(root / "CD1" / "bonus" / "b.flac");    // 第 2 层
    touch(root / "CD1" / "bonus" / "deep" / "d.flac");  // 第 3 层 ⇒ 默认不收

    const auto out = hrp::player::scan_media_paths({root.string()});
    const auto n = names(out);
    HRP_CHECK_EQ(n.size(), 4u);
    HRP_CHECK_EQ(n[0], std::string("top.flac"));       // 先列本层文件
    HRP_CHECK_EQ(n[1], std::string("1.flac"));         // 再 CD1（文件夹名正序），其内先文件
    HRP_CHECK_EQ(n[2], std::string("b.flac"));         // 再 CD1/bonus（第 2 层，收）
    HRP_CHECK_EQ(n[3], std::string("2.flac"));         // 再 CD2
    // 显式 depth=0 ⇒ 只看本层
    const auto flat = hrp::player::scan_media_paths({root.string()}, 0);
    HRP_CHECK_EQ(flat.size(), 1u);
    // depth=3 ⇒ 第 3 层也收进来
    const auto deep = hrp::player::scan_media_paths({root.string()}, 3);
    HRP_CHECK_EQ(deep.size(), 5u);
}

// ④ 不存在的路径、快捷方式之类：跳过而不是崩
HRP_TEST(playlist_scan_skips_missing_paths) {
    const auto root = make_root("missing");
    touch(root / "ok.wav");
    const auto out = hrp::player::scan_media_paths(
        {(root / "nope.flac").string(), (root / "ok.wav").string(), ""});
    HRP_CHECK_EQ(out.size(), 1u);
    HRP_CHECK_EQ(std::filesystem::path(out[0]).filename().string(), std::string("ok.wav"));
}
