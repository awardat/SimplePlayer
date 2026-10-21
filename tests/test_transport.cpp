// Transport（播放状态机）的判据 —— 不需要设备、不需要 GUI
//
// 语义要点（用户口径）：
//   · 暂停后再按 play() **或** pause() 都恢复播放（两个键都能恢复）；
//   · stop() 回到 Idle 且位置清零；
//   · 没有装载曲目时 play()/pause() **明确失败**（不假装在放）。
//
// 牙（验过）：把 pause() 里"再按一次 = 恢复"那段删掉（改成永远 paused）⇒ 用例 ② 失败；
//             把 stop() 里的位置清零删掉 ⇒ 用例 ③ 失败。

#include "test_framework.hpp"

#include <string>

#include <hrp/transport.hpp>

// ① 正常路径：装载 → 播放 → 暂停 → 恢复 → 停止
HRP_TEST(transport_basic_transitions) {
    hrp::player::Transport t;
    std::string err;
    HRP_CHECK_EQ(t.play(&err), false);          // 没装载：明确失败
    HRP_CHECK(err == "没有打开的曲目");
    HRP_CHECK_EQ(t.state() == hrp::player::TransportState::Idle, true);

    t.set_loaded(true);
    HRP_CHECK_EQ(t.play(&err), true);
    HRP_CHECK_EQ(t.state() == hrp::player::TransportState::Playing, true);

    HRP_CHECK_EQ(t.pause(&err), true);
    HRP_CHECK_EQ(t.state() == hrp::player::TransportState::Paused, true);
    HRP_CHECK_EQ(t.pauses(), 1u);

    HRP_CHECK_EQ(t.play(&err), true);           // 从暂停恢复
    HRP_CHECK_EQ(t.state() == hrp::player::TransportState::Playing, true);
    HRP_CHECK_EQ(t.resumes(), 1u);

    t.stop();
    HRP_CHECK_EQ(t.state() == hrp::player::TransportState::Idle, true);
    HRP_CHECK_EQ(t.stops(), 1u);
}

// ② **两个键都能恢复**（用户明确要求）：暂停后再按 pause() 也回 Playing
HRP_TEST(transport_pause_key_also_resumes) {
    hrp::player::Transport t;
    std::string err;
    t.set_loaded(true);
    HRP_CHECK_EQ(t.play(&err), true);
    HRP_CHECK_EQ(t.pause(&err), true);
    HRP_CHECK_EQ(t.state() == hrp::player::TransportState::Paused, true);

    HRP_CHECK_EQ(t.pause(&err), true);          // 再按暂停键
    HRP_CHECK_EQ(t.state() == hrp::player::TransportState::Playing, true);
    HRP_CHECK_EQ(t.resumes(), 1u);
    HRP_CHECK_EQ(t.pauses(), 1u);
}

// ③ stop() 位置清零；位置只在 advance() 时前进（暂停由调用方不调用 advance 保证）
HRP_TEST(transport_position_and_stop_reset) {
    hrp::player::Transport t;
    std::string err;
    t.set_loaded(true);
    t.set_total_frames(44100u * 5u);
    t.play(&err);
    t.advance(44100u);
    HRP_CHECK_EQ(t.position_frames(), 44100u);
    HRP_CHECK(std::abs(t.position_seconds(44100) - 1.0) < 1e-12);
    HRP_CHECK(std::abs(t.total_seconds(44100) - 5.0) < 1e-12);

    t.pause(&err);
    // 暂停期间调用方不 advance ⇒ 位置不动（这里直接验证模型：不动就是不动）
    HRP_CHECK_EQ(t.position_frames(), 44100u);

    t.stop();
    HRP_CHECK_EQ(t.position_frames(), 0u);      // ★ stop 必须清零 ★
}

// ④ Idle 时按暂停是**明确失败**，不是静默忽略
HRP_TEST(transport_pause_from_idle_fails_loudly) {
    hrp::player::Transport t;
    std::string err;
    t.set_loaded(true);
    HRP_CHECK_EQ(t.pause(&err), false);
    HRP_CHECK(err == "还没开始播放");
    HRP_CHECK_EQ(t.state() == hrp::player::TransportState::Idle, true);
}
