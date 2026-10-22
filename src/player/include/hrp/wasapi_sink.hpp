// WASAPI 独占的 Sink —— 把现成的 `WasapiOutput` 接到 `hrp::player::Engine` 上
//
// ★ 为什么是"包一层"而不是重写 ★
//   `WasapiOutput` 已经带着一整套实测过的坑与纪律（独占协商退让、prefill/drain、
//   空闲帧生成器、大缓冲、`GetBuffer` 必须整块……）。Engine 只关心**时序**，
//   设备细节就该留在原处。这一层只做三件翻译：几何 → OutputConfig、write → submit、
//   write_idle → submit_silence（或 idle 生成器）。
//
// 已知边界（本类不负责，留给调用方）：
//   · **DSD 不走这里**（DoP 由 DsfDopReader 生成 24 位字，但仍以 PCM 提交 ⇒ 走这里没问题；
//     native DSD 必须走 ASIO Sink）；
//   · 协商结果的**人读自报**仍在 CLI 侧（它知道要打印成什么格式）。

#pragma once

#include <memory>
#include <string>

#include <hrp/sink.hpp>
#include <hrp/wasapi_pcm.hpp>

namespace hrp::player {

class WasapiSink : public Sink {
  public:
    // `src_bits` 是**源的位深**：它只是协商的**首选**，实际容器/有效位由 choose_output_format 决定
    // （并会通过 `note()` 如实自报降级原因）。
    explicit WasapiSink(std::string device_id = std::string(), unsigned buffer_ms = 500,
                        unsigned src_bits = 24)
        : device_id_(std::move(device_id)), buffer_ms_(buffer_ms), src_bits_(src_bits) {}

    // 设备打开 + 协商（`channels`/`rate` 来自源）
    bool open(unsigned channels, unsigned rate, std::string* error) override {
        hrp::io::OutputConfig cfg;
        cfg.device_id = device_id_;
        cfg.sample_rate = rate;
        cfg.channels = channels;
        cfg.buffer_ms = buffer_ms_;
        // ★ 必须先走库里的**容器降级协商**（2026-10-21 实测教训）★
        //   直接传"源位深"会在 96k/24 这种端点上被拒（0x88890008），而该端点其实接受
        //   96k/16、96k/32、96k/32(v24)。CLI 一直用的是 choose_output_format，GUI 这条新路径
        //   漏了它 —— 现象就是"设备拒绝该独占格式"。降级只改容器/有效位，**不改率、不改通道**。
        cfg.bits = src_bits_;
        const hrp::io::ChosenOutput chosen = hrp::io::choose_output_format(cfg);
        if (!chosen.ok) {
            if (error != nullptr) {
                *error = "该端点在独占模式下不接受任何候选格式（" + chosen.error + "）；用 --list 查支持的格式";
            }
            return false;
        }
        cfg = chosen.config;
        note_ = chosen.note;
        if (!out_.open(cfg, error)) { return false; }
        // ★ 预填 **然后必须 start()** ★
        //   只 prefill 不 start 的后果（2026-10-21 实测）：设备不消费，但 `GetBuffer` 照样
        //   立刻返回空间 ⇒ 提交"成功"、written 飞涨（2 秒里写出 50 秒音频），实际一个字节都没播。
        //   这种"看起来在跑、其实没跑"是最难查的一类，所以写在这里当判据。
        if (!out_.prefill(error)) { return false; }
        if (!out_.start()) {
            if (error != nullptr) { *error = "WASAPI Start 失败（设备可能被抢占）"; }
            return false;
        }
        return true;
    }

    void halt() override { out_.stop(); }

    void close() override {
        // ★ 停止时**不排空** ★
        //   2026-10-22 实测：`close()` 内部等缓冲排空，GUI 停止按下去 1 秒以上没反应
        //   （帧数冻住、状态栏还显示"播放中"）。用户按停止的语义是"现在停"，
        //   不是"把缓冲放完"——先 `stop()` 硬停，再 `close()` 释放。
        out_.stop();
        out_.close();
    }

    bool write(const hrp::dsp::ChannelBuffer& buf, std::size_t frames, std::string* error) override {
        // ★ 提交前必须**等设备腾出空间** ★
        //   2026-10-21 实测：不等待时 `submit` 每块只花 1.8 ms、1 秒里写出 50 秒音频 ——
        //   因为独占下 `GetBuffer` 只要缓冲区有空位就立刻返回，节奏完全由调用方决定。
        //   CLI 一直用 `wait_for_space()`/`writable_frames()` 做这件事；Sink 必须照做，
        //   否则就是"提交成功但根本没按实时送"（最难查的一类假成功）。
        // ★ 节奏来自**事件**，不是"可用帧数" ★
        //   独占模式下 `writable_frames()` 恒等于整块（见 wasapi_pcm.cc 的注释），
        //   真正表示"设备消费了一块"的是 `wait_for_space()` 的 WAAI 事件。
        //   不在这里等，就会"提交飞快、实际没播"（实测：1 秒写出 50 秒音频）。
        const std::size_t woke = out_.wait_for_space(120);
        if (woke == 0 && !out_.is_open()) {
            if (error != nullptr) { *error = "WASAPI 设备已关闭（等待设备周期时）"; }
            return false;
        }
        // 超时（设备仍在但没给事件）不当作失败：照常提交，让 WasapiOutput 统计欠载。
        if (!out_.submit(buf, frames)) {
            if (error != nullptr) { *error = "WASAPI 提交失败（设备可能已断开或被抢占）"; }
            return false;
        }
        return true;
    }

    [[nodiscard]] std::size_t preferred_block() const override { return out_.buffer_frames(); }

    bool write_idle(std::size_t frames, std::string* error) override {
        // ★ 空闲帧同样要等设备周期 ★
        //   2026-10-22 实测：只有 `write()` 等、`write_idle()` 不等时，暂停期间工作线程会**空转**——
        //   1.6 秒里提交了 68165 块 × 48000 帧（空闲统计涨到 32.7 亿），CPU 空烧、停止也变慢。
        //   空闲帧和音频帧在设备看起来是同一件事，节奏必须一样。
        const std::size_t woke = out_.wait_for_space(120);
        if (woke == 0 && !out_.is_open()) {
            if (error != nullptr) { *error = "WASAPI 设备已关闭（空闲帧等待设备周期时）"; }
            return false;
        }
        if (!out_.submit_silence(frames)) {
            if (error != nullptr) { *error = "WASAPI 静音提交失败"; }
            return false;
        }
        return true;
    }

    // 协商自报：空 = 与请求一致；否则说明降级了什么
    [[nodiscard]] const std::string& note() const noexcept { return note_; }
    [[nodiscard]] const hrp::io::WasapiOutput& output() const noexcept { return out_; }
    [[nodiscard]] hrp::io::WasapiOutput& output() noexcept { return out_; }

  private:
    hrp::io::WasapiOutput out_;
    std::string device_id_;
    unsigned buffer_ms_ = 500;
    unsigned src_bits_ = 24;
    std::string note_;
};

}  // namespace hrp::player
