// 增益级（M6：音量）—— **默认旁通**，`0 dB` 时整级不进入
//
// 依据：[`docs/设计记录-音量与增益.md`](../../../docs/设计记录-音量与增益.md)
//   · 插入点只有一个合理位置：**量化之前的 double 域**（对所有位深/格式统一，量化器已有 ±1 钳位）；
//   · 它是**不变量 1（零处理）的例外**，所以必须守四条纪律（§4）；
//   · `0 dB` 必须是**真旁通**（不进入该级、不做运算、不引入延迟），**不是 `× 1.0`**
//     —— 见 `README.md` §0「关闭 = 真旁通」。
//
// 本类怎么保证"真旁通"：`configure()` 在 `gain_db == 0` 时把 `enabled_` 置假；
// 调用方必须写成 `if (gain.enabled()) { gain.process(...); }` —— **那个 if 就是"不进入"**。
// 判据（`tests/test_gain_stage.cpp`）同时钉住两件事：
//   ① `enabled() == false`（级未被进入）；② 启用后 `process()` 的数学与 ramp。

#pragma once

#include <cmath>
#include <cstddef>

#include <hrp/channel_buffer.hpp>

namespace hrp::dsp {

class GainStage {
  public:
    // 配置：`gain_db == 0` ⇒ 旁通（`enabled()` 为假，调用方**不得**调用 `process()`）。
    // 每次重新配置都从"当前值"开始 ramp（避免拖动时爆音）；首次配置 `current_ = 1.0`。
    void configure(double gain_db) {
        gain_db_ = gain_db;
        enabled_ = (gain_db != 0.0);
        target_ = enabled_ ? std::pow(10.0, gain_db / 20.0) : 1.0;
        if (!enabled_) {
            current_ = 1.0;
        }
    }

    [[nodiscard]] bool enabled() const noexcept { return enabled_; }
    [[nodiscard]] double gain_db() const noexcept { return gain_db_; }

    // 自报用的代价（设计记录 §3）：衰减 6.02 dB ≈ 少 1 位有效位。
    // 我们**不做抖动/整形**，所以这个损失是真实的，必须说出来。
    [[nodiscard]] double bits_lost() const noexcept {
        return enabled_ ? (std::fabs(gain_db_) / 6.020600) : 0.0;
    }

    // 处理一块：增益从 `current_` **线性 ramp** 到 `target_`（zipper noise 纪律，§4-4）。
    // 纯计算、无分配、无 I/O —— 与"回调里不分配"的纪律兼容。
    // ★ 调用方必须先查 `enabled()`；本函数在旁通时应**完全不被调用** ★
    void process(ChannelBuffer& buf, std::size_t frames) noexcept {
        if (!enabled_ || frames == 0) {
            return;
        }
        const double from = current_;
        const double step = (target_ - from) / static_cast<double>(frames);
        for (std::size_t i = 0; i < frames; ++i) {
            const double g = from + step * static_cast<double>(i + 1);
            for (unsigned c = 0; c < buf.channels(); ++c) {
                buf.channel(c)[i] *= g;
            }
        }
        current_ = target_;
    }

    // 当前实际使用的增益（判据用；ramp 结束后 == target）
    [[nodiscard]] double current_gain() const noexcept { return current_; }

  private:
    double gain_db_ = 0.0;
    double target_ = 1.0;
    double current_ = 1.0;
    bool enabled_ = false;
};

}  // namespace hrp::dsp
