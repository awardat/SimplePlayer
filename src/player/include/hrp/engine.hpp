// Engine —— 播放时序的核心（M5 第 2 片收尾的第一步）
//
// 它只做三件事，**按固定顺序**：
//   ① 取数（`Source`，两段式：take 只拷贝、top_up 才 I/O）
//   ② 增益（`GainStage`，0 dB = 真旁通，整级不进入）
//   ③ 提交（`Sink`，真设备或假设备）
// 以及一条旁路：
//   暂停（`Transport` + `PauseGate`）⇒ **不取源**，改让 Sink 收空闲帧（语义 A：设备不关）
//
// ★ 为什么把它单独成类 ★
//   这些顺序**不是可以随意的细节**：先 top_up 再 take（否则实时路径里做 I/O）、
//   暂停时不碰源（否则丢样）、增益在提交之前（否则输出层要懂增益）、
//   曲终要等源真的空了才收（否则截掉尾巴）。把顺序写死在一个地方，才不会在 GUI/CLI 两份里漂移。
//
// 线程模型（本阶段）：**单线程、tick 驱动**。`tick()` 由调用方在自己的安全点反复调用
// （CLI 在 submit 之后、GUI 在定时器里）；实时回调里的"取一块"由真设备的实现去切 `Sink`。
// 这样时序判据不需要线程与声卡，等接真设备时再把它放进设备回调。

#pragma once

#include <cstddef>
#include <memory>
#include <string>

#include <hrp/channel_buffer.hpp>
#include <hrp/gain_stage.hpp>
#include <hrp/level_meter.hpp>
#include <hrp/pause_gate.hpp>
#include <hrp/player_source.hpp>
#include <hrp/sink.hpp>
#include <hrp/src_stream.hpp>
#include <hrp/transport.hpp>

namespace hrp::player {

class Engine {
  public:
    Engine(Source& src, Sink& sink) : src_(src), sink_(sink) {}
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // 准备：分配块、预读第一块、打开设备。返回 false 时 `error` 必有原因。
    bool prepare(std::size_t block_frames, std::string* error);

    // 播放控制（转发给 Transport，但**额外**要求已 prepare）
    // ★ 复用**已经打开**的设备 ★（曲目之间无缝切换用：不 close、不重新协商）
    //   调用方保证：同一个 Sink 已经 open 且格式未变（率/通道相同）。
    //   与 prepare() 的区别只有一条：**不调用 sink_.open()** —— 那正是 4 秒释放的来源。
    bool prepare_reuse(std::string* error);

    // ★ SRC 目标率（可选）★ `target == 0` 或 `== 源率` ⇒ **真旁通**（不建滤波器、不卷积、不延迟）。
    //   必须在 prepare()/prepare_reuse() **之前**调用：prepare 会按目标率打开设备。
    //   为什么这么设计：设备块长只有 prepare 之后才知道，而"按哪个率开设备"必须一开始就定。
    void set_src_target(unsigned target_rate, std::size_t taps_per_phase = 160) noexcept {
        src_target_rate_ = target_rate;
        src_taps_ = taps_per_phase;
    }
    [[nodiscard]] bool src_enabled() const noexcept { return src_stream_ != nullptr; }
    [[nodiscard]] unsigned src_target_rate() const noexcept { return src_target_rate_; }
    [[nodiscard]] const hrp::dsp::SrcStream* src_stream() const noexcept { return src_stream_.get(); }

    bool play(std::string* error);
    bool pause(std::string* error);
    void stop() noexcept;

    // 增益（0 dB ⇒ 真旁通）
    void set_gain(double db) noexcept { gain_.configure(db); }
    [[nodiscard]] bool gain_enabled() const noexcept { return gain_.enabled(); }
    [[nodiscard]] double gain_db() const noexcept { return gain_.gain_db(); }

    // 推进一块。返回值：
    //   true  = 还有内容（可能刚吐了空闲帧，也可能刚写了音频）
    //   false = **曲终**（源已空且已排空）；此时状态被置回 Idle
    // `error` 非空 = 失败（设备写失败等），调用方必须停下来并如实报告。
    bool tick(std::string* error);

    // ★ 曲终后的"保温"（2026-12-31）★ 继续往设备写空闲帧、**不取源**。
    //   为什么需要：WASAPI 独占的事件回调在设备流"已排空"后不再来 —— 曲终后 worker 若立刻退出，
    //   设备流就停在那儿；GUI 随即复位用同一设备时，新引擎的 wait_ready 会一直超时
    //   （用户实测：复用成功后 10 秒 written 恒 0）。让 worker 在曲终后继续写空闲帧，
    //   设备流保持活着，GUI 的复用就和"手动下一曲"完全一样（那时设备正在跑，从未出过问题）。
    //   与 pause 一样只写空闲帧：不推进源、不推进位置、不改变已送出帧数。
    bool idle_tick(std::string* error);

    [[nodiscard]] const Transport& transport() const noexcept { return transport_; }
    [[nodiscard]] const EngineStats& stats() const noexcept { return stats_; }
    [[nodiscard]] std::size_t block_frames() const noexcept { return block_; }

    // 电平（只读）：增益之后、写设备之前的每声道峰值。界面拿它画表。
    // 读的是原子值，可以在别的线程随时读；DSD 路径不走这里（那里的样值是 DoP 字，测出来无意义）。
    [[nodiscard]] const hrp::dsp::LevelMeter& level() const noexcept { return level_; }

  private:
    Source& src_;
    Sink& sink_;
    hrp::dsp::ChannelBuffer buf_;
    hrp::dsp::GainStage gain_;
    hrp::dsp::LevelMeter level_;
    std::unique_ptr<hrp::dsp::SrcStream> src_stream_;   // 空 = 没开 SRC（真旁通）
    unsigned out_rate_ = 0;                            // 0 = 与源同率
    unsigned src_target_rate_ = 0;                      // SRC 目标率（0 = 不升频）
    std::size_t src_taps_ = 160;
    PauseGate gate_;
    Transport transport_;
    EngineStats stats_;
    std::size_t block_ = 0;
    bool open_ = false;
    // ★ 凑满一块再提交（2026-10-27）★ 独占模式的 GetBuffer 只接受**整块**；
    //   无缝拼接时前一首的尾块不满一块，直接写会被拒 ⇒ `tick` 返回 false ⇒ 上层当成曲终
    //   （实测：DoP 拼接时 已送出 停在 1,746,360，而源已产出 1,763,328）。
    //   做法：从源取到的样值先攒在 `pending_` 里，攒满 `block_` 才提交；曲末（源已尽）允许短块。
    hrp::dsp::ChannelBuffer fill_;      // 临时：take() 只能从 0 写，再拷进 buf_ 的偏移处
    // 注：`buf_` 本身就是"攒满一块"的缓冲（capacity = block_），pending_frames_ 是它已填多少。
    std::size_t pending_frames_ = 0;
    std::uint64_t tail_padded_frames_ = 0;   // 曲末补齐了多少帧（自报用：不是偷偷加的）
    // ★ 曲末（源已取尽）★ 2026-10-26：**不在这里关设备** —— 关设备的代价是本机 ~4 秒，
    //   而 GUI 的无缝切曲正要复用这台设备。关设备交给 owner 的 stop()。
    bool at_end_ = false;
};

}  // namespace hrp::player
