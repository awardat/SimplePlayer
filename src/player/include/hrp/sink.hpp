// 输出汇（设备抽象）—— 让 Engine 的时序可以在**没有声卡**的情况下被判据钉住
//
// 为什么需要这一层：Engine 里最容易错的东西是**时序**（暂停时吐什么、曲终怎么收、饿死怎么办），
// 而不是某次 WASAPI 调用。把设备抽象成一个两方法的接口，就能用假设备把时序跑成单测；
// 真设备（WASAPI/ASIO）以后只实现这个接口。
//
// 约定：
//   · `write()` 收的是**已经过增益、准备送设备**的样值（交错由实现自己做）；
//   · `on_idle()` 表示"这一段是空闲帧"（PCM 全 0 / DoP 合法空帧 / DSD 0x69 由实现决定）；
//   · 任何失败都通过 `error` 明确返回，**不返回假成功**。

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include <hrp/channel_buffer.hpp>

namespace hrp::player {

struct EngineStats {
    std::uint64_t source_frames = 0;    // 从源取出的帧（含被暂停挡住的？不含：只有真取出的）
    std::uint64_t written_frames = 0;   // 真正交给设备的**音频**帧
    std::uint64_t idle_frames = 0;      // 暂停期间交给设备的空闲帧
    std::uint64_t starvations = 0;      // 源暂时没数据（≠ 结束）
    // ★ 曲末补齐的帧数（2026-10-27）★ 独占模式只能整块写，最后不足一块要补静音；
    //   这个数字让"补了多少"可查（不是偷偷加的）
    std::uint64_t tail_padded_frames = 0;
    std::uint64_t underruns = 0;        // 设备侧报告（由实现填）
    // ★ 单次 tick 的分段耗时（2026-12-31 诊断"复用后每块 ~107 ms"）★
    //   wait_us  = wait_ready 等了多久（等设备事件）；work_us = 取数+提交耗时。
    std::uint64_t wait_us_last = 0;
    std::uint64_t work_us_last = 0;
};

class Sink {
  public:
    virtual ~Sink() = default;

    // 打开设备并（在实现里）完成协商。channels/rate 是**源**的几何。
    virtual bool open(unsigned channels, unsigned rate, std::string* error) = 0;
    // 硬停流：**只让设备停止消费**，不释放资源。
    // ★ 为什么需要它 ★ 独占模式下 `GetBuffer` 在没有空间时会**无限阻塞**；
    //   不先停流就去 join 工作线程，join 永远不返回（实测：按停止后界面卡住）。
    virtual void halt() {}

    virtual void close() {}
    // ★ 能否写入 ★ 返回 true 表示"现在写不会长时间阻塞"（设备腾出了空间）。
    // 为什么加它（而不是让 write 自己等）：Engine 必须**在取源之前**知道设备能不能收 ——
    // 先取再发现写不出去，就只能把这一块丢掉（丢样），或者自己缓存（复杂且容易算错位置）。
    // 语义：最多等 `timeout_ms`；返回 false = 这一轮没空间，调用方**什么都别做**，下轮再试。
    // 取消标志：实现应把它传给底层的"可取消等待"；置位后 wait_ready 应在几十毫秒内返回 false
    virtual void set_cancel(const std::atomic<bool>* cancel) { (void)cancel; }

    [[nodiscard]] virtual bool wait_ready(unsigned timeout_ms) {
        (void)timeout_ms;
        return true;
    }

    // 写一段音频（`frames` 帧，`buf` 里是多声道**未交错**样值）
    virtual bool write(const hrp::dsp::ChannelBuffer& buf, std::size_t frames, std::string* error) = 0;
    // 首选块长（帧）。**必须在 open() 之后**查询。
    // ★ 为什么需要它 ★ WASAPI 独占下 `GetBuffer` 要求请求帧数是**设备周期的整数倍**，
    //   任意块长（例如 rate/50）会直接失败 —— 实测 2026-10-21：96000 Hz 源、block=1920 ⇒
    //   第一块 `GetBuffer` 就返回失败，现象是"播放瞬间结束、err 为空"（若不是先报错）。
    //   返回 0 = 没有偏好（Engine 用调用方给的块长）。
    [[nodiscard]] virtual std::size_t preferred_block() const { return 0; }

    // 这个 Sink 能否直接复用于 (channels, rate)？—— 不能就得重新协商（那要释放设备）。
    [[nodiscard]] virtual bool is_reusable_for(unsigned channels, unsigned rate) const {
        (void)channels;
        (void)rate;
        return false;
    }

    // 写一段空闲帧（语义见文件头）
    virtual bool write_idle(std::size_t frames, std::string* error) {
        (void)frames;
        (void)error;
        return true;
    }
};

}  // namespace hrp::player
