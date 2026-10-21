// 播放状态机（Transport）—— 暂停语义 A 的"转盘逻辑"，**不含任何 I/O**
//
// 为什么要单独一类：状态迁移（Idle→Playing→Paused→Playing→Stopped）是**语义**，
// 不是界面细节。让它留在 GUI 里，就会出现"GUI 一套、引擎又一套"的分裂 —— 而两者对
// "暂停后按播放是恢复还是重开"的回答必须一致（用户口径 2026-10-21：都是**恢复**）。
//
// 语义（实测 HQPlayer = A）：
//   · 暂停：**设备保持打开**、照常提交空闲帧、源不前进、位置冻结（`PauseGate` 负责后两条）；
//   · 从 Paused 按 play() **或** pause() 都回到 Playing（用户明确要求"两个键都能恢复"）；
//   · stop()：释放设备（走另一条资源路径）；
//   · 非法迁移**明确失败**（返回 false），不静默吞掉。
//
// 本类只管状态与位置计数；真正的取数/协商/提交由调用方在各自回调里做。

#pragma once

#include <cstdint>
#include <string>

namespace hrp::player {

enum class TransportState { Idle, Playing, Paused };

[[nodiscard]] inline const char* transport_state_name(TransportState s) noexcept {
    switch (s) {
        case TransportState::Idle: return "空闲";
        case TransportState::Playing: return "播放";
        case TransportState::Paused: return "暂停";
    }
    return "?";
}

class Transport {
  public:
    [[nodiscard]] TransportState state() const noexcept { return state_; }
    [[nodiscard]] bool playing() const noexcept { return state_ == TransportState::Playing; }
    [[nodiscard]] bool paused() const noexcept { return state_ == TransportState::Paused; }
    [[nodiscard]] bool idle() const noexcept { return state_ == TransportState::Idle; }

    // 开始（或从暂停恢复）。没有打开的曲目时**失败**（调用方要给出明确错误，而不是假装在放）。
    bool play(std::string* error) {
        if (!loaded_) {
            if (error != nullptr) { *error = "没有打开的曲目"; }
            return false;
        }
        if (state_ == TransportState::Playing) { return true; }
        if (state_ == TransportState::Paused) { ++resumes_; }   // 从暂停恢复
        state_ = TransportState::Playing;
        return true;
    }

    // 暂停 / 从暂停恢复（用户口径：两个键都能恢复）
    bool pause(std::string* error) {
        if (!loaded_) {
            if (error != nullptr) { *error = "没有打开的曲目"; }
            return false;
        }
        if (state_ == TransportState::Paused) {
            state_ = TransportState::Playing;                    // 再按一次 = 恢复
            ++resumes_;
            return true;
        }
        if (state_ == TransportState::Idle) {
            if (error != nullptr) { *error = "还没开始播放"; }
            return false;
        }
        state_ = TransportState::Paused;
        ++pauses_;
        return true;
    }

    // 停止：回到 Idle，位置清零（下次播放从头开始）
    void stop() noexcept {
        state_ = TransportState::Idle;
        position_frames_ = 0;
        ++stops_;
    }

    // 曲目装载/卸载（open 成功 = loaded；stop 不清 loaded，换曲才清）
    void set_loaded(bool on) noexcept {
        loaded_ = on;
        if (!on) {
            state_ = TransportState::Idle;
            position_frames_ = 0;
        }
    }
    [[nodiscard]] bool loaded() const noexcept { return loaded_; }

    // 位置：只在真正推进时增加（暂停时调用方**不该**调用它）
    void advance(std::uint64_t frames) noexcept { position_frames_ += frames; }
    [[nodiscard]] std::uint64_t position_frames() const noexcept { return position_frames_; }
    void set_total_frames(std::uint64_t n) noexcept { total_frames_ = n; }
    [[nodiscard]] std::uint64_t total_frames() const noexcept { return total_frames_; }

    // 秒数（0 帧率时返回 0，避免除零）
    [[nodiscard]] double position_seconds(unsigned rate) const noexcept {
        return rate == 0 ? 0.0 : static_cast<double>(position_frames_) / static_cast<double>(rate);
    }
    [[nodiscard]] double total_seconds(unsigned rate) const noexcept {
        return rate == 0 ? 0.0 : static_cast<double>(total_frames_) / static_cast<double>(rate);
    }

    // 可观察量（自报/判据）
    [[nodiscard]] std::uint64_t pauses() const noexcept { return pauses_; }
    [[nodiscard]] std::uint64_t resumes() const noexcept { return resumes_; }
    [[nodiscard]] std::uint64_t stops() const noexcept { return stops_; }

  private:
    TransportState state_ = TransportState::Idle;
    bool loaded_ = false;
    std::uint64_t position_frames_ = 0;
    std::uint64_t total_frames_ = 0;
    std::uint64_t pauses_ = 0;
    std::uint64_t resumes_ = 0;
    std::uint64_t stops_ = 0;
};

}  // namespace hrp::player
