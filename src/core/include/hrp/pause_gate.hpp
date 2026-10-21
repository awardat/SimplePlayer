// 暂停闸门 —— 暂停语义 **A**（用户 2026-10-21 定；实测 HQPlayer 是 A、foobar 是 B）
//
// 语义 A：**保持设备打开**，暂停期间照常提交**空闲帧**，但**源不前进**、播放位置不前进。
//   · 恢复延迟 ≈ 0（下一块就是真数据，不需要重新协商、不需要重设 DSD 率）；
//   · 代价：暂停期间仍占着独占端点（别的程序用不了这张卡）—— 这正是用户要的行为；
//   · 停止（Stop）才释放设备，走的是另一条路。
//
// 为什么值得单独成类：三种路径的"空闲帧"各不相同，各有坑 ——
//   · PCM（WASAPI 独占）：全 0；
//   · DoP：`(marker<<16)|0x6969`，且**标记相位要继续交替**（缺 1 个标记 DAC 就掉回 PCM，
//     见 docs/DoP规范-v1.1.md）；
//   · DSD native（ASIO）：0x69（实测：DSD 静音必须是 0x69，0xAA 会响）。
// 本类只管"何时吐空闲、何时吐真数据"这一件事；三种空闲帧由调用方注入 ⇒ 不把格式知识塞进来。
//
// ★ 判据（tests/test_pause_gate.cpp，不需要设备）★
//   ① 暂停时 `prod` **一次都不被调用**（源不前进），`idle` 被调用且帧数正确；
//   ② 恢复后源**从暂停点继续**：既不丢样也不重样（用递增序列钉死）；
//   ③ 暂停期间"已播帧数"**不前进**（位置冻结）。

#pragma once

#include <cstddef>
#include <cstdint>

#include <hrp/channel_buffer.hpp>

namespace hrp::player {

class PauseGate {
  public:
    void pause() noexcept {
        if (!paused_) {
            paused_ = true;
            ++pause_events_;
        }
    }
    void resume() noexcept { paused_ = false; }
    [[nodiscard]] bool paused() const noexcept { return paused_; }

    // 取一块：暂停时用 `idle` 填满（**不碰 `prod`**），否则用 `prod`。
    // 返回**本次写入的帧数**（暂停时恒为 want：空闲帧永远够）。
    // 约定：`prod` 返回 0 表示"暂时没数据"（饿死），调用方照旧处理 —— 暂停不改变这一点。
    template <class Prod, class Idle>
    std::size_t fill(hrp::dsp::ChannelBuffer& dst, std::size_t want, Prod&& prod, Idle&& idle) {
        if (want == 0) {
            return 0;
        }
        if (paused_) {
            idle(dst, want);
            parked_frames_ += static_cast<std::uint64_t>(want);
            return want;
        }
        const std::size_t got = prod(dst, want);
        advanced_frames_ += static_cast<std::uint64_t>(got);
        return got;
    }

    // 可观察量（自报/判据用）
    [[nodiscard]] std::uint64_t advanced_frames() const noexcept { return advanced_frames_; }
    [[nodiscard]] std::uint64_t parked_frames() const noexcept { return parked_frames_; }
    [[nodiscard]] std::uint64_t pause_events() const noexcept { return pause_events_; }

  private:
    bool paused_ = false;
    std::uint64_t advanced_frames_ = 0;   // 真正从源送出去的帧
    std::uint64_t parked_frames_ = 0;     // 暂停期间送出的空闲帧
    std::uint64_t pause_events_ = 0;
};

}  // namespace hrp::player
