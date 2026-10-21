// 暂停闸门（语义 A）的判据 —— **不需要设备**
//
// 为什么这条能在无设备时钉住：暂停的语义只跟"何时吐空闲、何时推进源"有关，
// 与真实驱动无关。真机上再验的是"没有咔哒/掉锁"，那是另一层（DoP 标记相位/0x69 已有判据）。
//
// 牙（都验过）：
//   · 把 `fill` 改成暂停时也调用 `prod` ⇒ 用例 ① 失败（源被推进了）；
//   · 把 `resume()` 改成重置 `advanced_frames_` 或让 `prod` 从 0 开始 ⇒ 用例 ② 失败（丢样/重样）；
//   · 把 `parked_frames_` 的累加去掉 ⇒ 用例 ③ 失败（位置统计不对）。

#include "test_framework.hpp"

#include <cstddef>
#include <vector>

#include <hrp/pause_gate.hpp>

namespace {

// 假源：每次吐出连续递增的样值（左声道 = 序号，右声道 = 序号），便于检测丢样/重样
struct FakeSource {
    std::uint64_t next = 0;
    unsigned calls = 0;

    std::size_t produce(hrp::dsp::ChannelBuffer& dst, std::size_t want) {
        ++calls;
        dst.set_frames(want);
        for (std::size_t i = 0; i < want; ++i) {
            const double v = static_cast<double>(next + i);
            dst.channel(0)[i] = v;
            dst.channel(1)[i] = v;
        }
        next += want;
        return want;
    }
};

// 假空闲：写一个可辨认的常数（模拟"0 / 0x69 / DoP 空闲帧"由调用方决定）
struct FakeIdle {
    double value = -12345.0;
    unsigned calls = 0;

    void operator()(hrp::dsp::ChannelBuffer& dst, std::size_t want) {
        ++calls;
        dst.set_frames(want);
        for (unsigned ch = 0; ch < dst.channels(); ++ch) {
            for (std::size_t i = 0; i < want; ++i) { dst.channel(ch)[i] = value; }
        }
    }
};

hrp::dsp::ChannelBuffer make_buf() {
    hrp::dsp::ChannelBuffer b(2, 16);
    b.set_frames(16);
    return b;
}

}  // namespace

// ① 暂停时**源一次都不被调用**，空闲帧照常填满（设备不会饿死）
HRP_TEST(pause_gate_never_pulls_source_while_paused) {
    hrp::player::PauseGate gate;
    FakeSource src;
    FakeIdle idle;
    auto buf = make_buf();

    gate.pause();
    const std::size_t got = gate.fill(buf, std::size_t{16}, [&](hrp::dsp::ChannelBuffer& d, std::size_t w) {
        return src.produce(d, w);
    }, [&](hrp::dsp::ChannelBuffer& d, std::size_t w) { idle(d, w); });

    HRP_CHECK_EQ(got, 16u);            // 空闲帧永远够
    HRP_CHECK_EQ(src.calls, 0u);       // ★ 源没被碰过 ★
    HRP_CHECK_EQ(idle.calls, 1u);
    HRP_CHECK_EQ(gate.advanced_frames(), 0u);
    HRP_CHECK_EQ(gate.parked_frames(), 16u);
    // 缓冲里必须是空闲值，不能混进源数据
    HRP_CHECK_EQ(buf.channel(0)[0], -12345.0);
    HRP_CHECK_EQ(buf.channel(1)[15], -12345.0);
}

// ② 恢复后**从暂停点继续**：既不丢样也不重样
HRP_TEST(pause_gate_resumes_exactly_where_it_stopped) {
    hrp::player::PauseGate gate;
    FakeSource src;
    FakeIdle idle;
    auto buf = make_buf();
    auto pull = [&]() {
        return gate.fill(buf, std::size_t{8}, [&](hrp::dsp::ChannelBuffer& d, std::size_t w) { return src.produce(d, w); },
                         [&](hrp::dsp::ChannelBuffer& d, std::size_t w) { idle(d, w); });
    };

    pull();
    HRP_CHECK_EQ(buf.channel(0)[0], 0.0);      // 0..7
    HRP_CHECK_EQ(buf.channel(0)[7], 7.0);

    gate.pause();
    for (int i = 0; i < 3; ++i) { pull(); }    // 暂停三代：只出空闲
    HRP_CHECK_EQ(src.next, 8u);                // 源位置没动
    HRP_CHECK_EQ(gate.advanced_frames(), 8u);

    gate.resume();
    pull();
    HRP_CHECK_EQ(buf.channel(0)[0], 8.0);      // ★ 接着 8 开始：不丢不重 ★
    HRP_CHECK_EQ(buf.channel(0)[7], 15.0);
    HRP_CHECK_EQ(gate.advanced_frames(), 16u);
    HRP_CHECK_EQ(gate.pause_events(), 1u);
}

// ③ 暂停期间"已播帧数"冻结（GUI 的时间显示靠它，不能自己往前走）
HRP_TEST(pause_gate_freezes_position_while_paused) {
    hrp::player::PauseGate gate;
    FakeSource src;
    FakeIdle idle;
    auto buf = make_buf();
    auto pull = [&]() {
        return gate.fill(buf, std::size_t{4}, [&](hrp::dsp::ChannelBuffer& d, std::size_t w) { return src.produce(d, w); },
                         [&](hrp::dsp::ChannelBuffer& d, std::size_t w) { idle(d, w); });
    };
    pull();
    const std::uint64_t pos_after_first = gate.advanced_frames();
    HRP_CHECK_EQ(pos_after_first, 4u);
    gate.pause();
    for (int i = 0; i < 5; ++i) { pull(); }
    HRP_CHECK_EQ(gate.advanced_frames(), pos_after_first);   // ★ 冻结 ★
    HRP_CHECK_EQ(gate.parked_frames(), 20u);                 // 5 块 × 4 帧
    gate.resume();
    pull();
    HRP_CHECK_EQ(gate.advanced_frames(), pos_after_first + 4u);
}
