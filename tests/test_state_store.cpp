// UiState（界面状态持久化）的判据 —— 不需要 GUI
//
// 为什么值得单测：状态文件是"跨版本、跨机器、只在**重启后**才暴露问题"的东西。
// 重点钉三件事：① 往返一致（含非 ASCII 与空格路径）；② **不保存暂停**（结构里就没有该字段）；
// ③ 坏文件/坏行/越界索引都不能让状态变垃圾。
//
// 牙（验过）：把 state_parse 的"越界 last_index 置 -1"删掉 ⇒ 用例 ③ 失败；
//             把 track 的空值过滤去掉 ⇒ 用例 ② 失败。

#include "test_framework.hpp"

#include <string>
#include <vector>

#include <hrp/state_store.hpp>

// ① 往返一致：设备、音量、SRC、最后曲目、列表顺序，含中文与空格路径
HRP_TEST(state_roundtrip_keeps_everything) {
    hrp::player::UiState s;
    s.device_label = "扬声器 (MUSILAND Monitor 06 PLUS)";   // 用窄字符串直接存 UTF-8
    s.device_label = "扬声器 (MUSILAND Monitor 06 PLUS)";
    s.device_id = "{0.0.0.00000000}.{abc}";
    s.gain_db = -12.5;
    s.src_tier = 4;
    s.gapless = 1;
    s.last_index = 1;
    s.last_path = "D:\\音乐\\b track.dsf";
    s.tracks = {"D:\\音乐\\a track.flac", "D:\\音乐\\b track.dsf"};

    const std::string text = hrp::player::state_serialize(s);
    const hrp::player::UiState back = hrp::player::state_parse(text);

    HRP_CHECK_EQ(back.device_label, s.device_label);
    HRP_CHECK_EQ(back.device_id, s.device_id);
    HRP_CHECK(back.gain_db < -12.49 && back.gain_db > -12.51);
    HRP_CHECK_EQ(back.src_tier, 4);
    HRP_CHECK_EQ(back.gapless, 1);   // 无缝播放开关要能存下来（自锁按钮 C 的状态）
    HRP_CHECK_EQ(back.last_index, 1);
    HRP_CHECK_EQ(back.last_path, s.last_path);
    HRP_CHECK_EQ(back.tracks.size(), 2u);
    HRP_CHECK_EQ(back.tracks[0], s.tracks[0]);
    HRP_CHECK_EQ(back.tracks[1], s.tracks[1]);
}

// ② 结构里**没有暂停字段**（用户口径：不保存暂停状态）
HRP_TEST(state_has_no_pause_field) {
    hrp::player::UiState s;
    s.tracks = {"x.flac"};
    const std::string text = hrp::player::state_serialize(s);
    HRP_CHECK(text.find("paused") == std::string::npos);
    HRP_CHECK(text.find("pause") == std::string::npos);
    // 空路径不该被当成一首曲目
    hrp::player::UiState t;
    const hrp::player::UiState back = hrp::player::state_parse("track=\ntrack=a.flac\n");
    HRP_CHECK_EQ(back.tracks.size(), 1u);
    HRP_CHECK_EQ(back.tracks[0], std::string("a.flac"));
    (void)t;
}

// ③ 坏行/未知键/越界索引：跳过并修正，不整份失败
HRP_TEST(state_survives_corruption) {
    const std::string text =
        "version=1\n"
        "unknown_key=whatever\n"
        "this line has no equals sign\n"
        "gain_db=not_a_number\n"
        "src_tier=3x\n"
        "track=a.flac\n"
        "last_index=99\n";              // 越界（只有 1 首）
    const hrp::player::UiState s = hrp::player::state_parse(text);
    HRP_CHECK_EQ(s.tracks.size(), 1u);
    HRP_CHECK_EQ(s.tracks[0], std::string("a.flac"));
    HRP_CHECK(s.gain_db == 0.0);         // 坏数字 ⇒ 回落到 0（默认）
    HRP_CHECK_EQ(s.src_tier, 3);         // "3x" 解析出 3（strtol 行为，接受）
    HRP_CHECK_EQ(s.last_index, -1);      // ★ 越界必须修成 -1 ★
}

// ④ 旧版本/缺字段的文件：给默认值，不崩
HRP_TEST(state_missing_fields_get_defaults) {
    const hrp::player::UiState s = hrp::player::state_parse("");
    HRP_CHECK_EQ(s.tracks.size(), 0u);
    HRP_CHECK_EQ(s.last_index, -1);
    HRP_CHECK(s.gain_db == 0.0);
    HRP_CHECK_EQ(s.src_tier, 0);
    HRP_CHECK_EQ(s.empty(), true);

    const hrp::player::UiState only_tracks = hrp::player::state_parse("track=a.flac\ntrack=b.wav\n");
    HRP_CHECK_EQ(only_tracks.tracks.size(), 2u);
    HRP_CHECK_EQ(only_tracks.last_index, -1);
}

// ⑤ ★ 记事本存出来的 CRLF + UTF-8 BOM 必须照吃（2026-10-22 实测事故）★
//    我们写的是 LF；但发布说明写明这份 .cfg "可手改"。用户用记事本保存就变 CRLF，
//    于是 `track=` 的值尾部多一个看不见的 '\r' ⇒ 文件打不开，而 GUI 只报
//    "打不开：D:\…\x.wav"，看上去文件明明存在（实测就是这样误判了半天）。
HRP_TEST(state_accepts_crlf_and_bom) {
    const std::string crlf =
        "version=1\r\n"
        "gain_db=-6.50\r\n"
        "src_tier=1\r\n"
        "last_index=1\r\n"
        "track=C:\\a\\one.flac\r\n"
        "track=C:\\a\\two.wav\r\n";
    const hrp::player::UiState s = hrp::player::state_parse(crlf);
    HRP_CHECK_EQ(s.tracks.size(), 2u);
    HRP_CHECK_EQ(s.tracks[0], std::string("C:\\a\\one.flac"));   // ★ 不许带 '\r' ★
    HRP_CHECK_EQ(s.tracks[1], std::string("C:\\a\\two.wav"));
    HRP_CHECK_EQ(s.last_index, 1);
    HRP_CHECK(s.gain_db == -6.5);
    HRP_CHECK_EQ(s.src_tier, 1);

    // BOM 在最前面（记事本"UTF-8 with BOM"）时，第一个键仍必须被认出来
    const std::string bom = "\xEF\xBB\xBFgain_db=-3.00\n";
    const hrp::player::UiState b = hrp::player::state_parse(bom);
    HRP_CHECK(b.gain_db == -3.0);

    // device 行带 '\t' 分隔 id 时，CRLF 也不能污染 id
    const std::string dev = "device=喇叭\t{0.0.0.1}\r\n";
    const hrp::player::UiState d = hrp::player::state_parse(dev);
    HRP_CHECK_EQ(d.device_label, std::string("喇叭"));
    HRP_CHECK_EQ(d.device_id, std::string("{0.0.0.1}"));
}
