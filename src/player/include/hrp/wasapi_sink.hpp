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
#include <functional>
#include <string>

#include <hrp/sink.hpp>
#include <hrp/wasapi_pcm.hpp>

namespace hrp::player {

class WasapiSink : public Sink {
  public:
    // `src_bits` 是**源的位深**：旁通档直接拿它当容器首选；auto 档只把它当参考。
    // `bits_mode`：0 = **旁通**（按源位深请求容器，默认）；1 = auto（从上往下 32→24→16）；
//   **10016 / 10024 = "16 in 32" / "24 in 32"**（容器固定 32、有效位 16/24）—— 2026-10-29 加；
    //              16/24/32 = 只认那一个
    explicit WasapiSink(std::string device_id = std::string(), unsigned buffer_ms = 500,
                        unsigned bits_mode = 0, unsigned src_bits = 24)   // 默认旁通（按源位深）
        : device_id_(std::move(device_id)), buffer_ms_(buffer_ms), bits_mode_(bits_mode), src_bits_(src_bits) {}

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
        // ★ 位深策略（用户口径 2026-10-23 更新）★
        //   旁通（0，默认）：按**源位深**请求容器（16→16 / 24→24 / 32→32）；
        //       设备不收这个宽度时只允许库做**容器**降级（改容器宽度，不改采样率/通道/有效位），
        //       并在 note() 里如实自报 —— 24 位数据的位是逐位不变的，容器变宽不是转换。
        //   auto（1）：**从上往下**请求 32 → 24 → 16，第一个被接受的赢；
        //   显式 16/24/32（也是显式值本身）：**只认那一个**，设备不接受就明确失败（不变量 2）。
        const unsigned ladder_auto[3] = {32, 24, 16};
        bool opened = false;
        std::string last_err;
        if (bits_mode_ == 1) {
            for (const unsigned want_bits : ladder_auto) {
                cfg.bits = want_bits;
                cfg.valid_bits = (want_bits == 32) ? 24u : 0u;   // 32 位优先"容器 32 + 24 有效"
                const hrp::io::ChosenOutput ch = hrp::io::choose_output_format(cfg);
                if (!ch.ok) { last_err = ch.error; continue; }
                cfg = ch.config;
                note_ = ch.note;
                if (!out_.open(cfg, error)) { last_err = (error != nullptr) ? *error : "open 失败"; continue; }
                opened = true;
                break;
            }
        } else if (bits_mode_ == 0) {
            // 旁通：按源走。DSD（DoP）的"源位深"是 1 位 —— 载体必须是 24 位，故归一化到 24。
            unsigned prefer = src_bits_;
            if (prefer != 16 && prefer != 24 && prefer != 32) { prefer = 24; }
            cfg.bits = prefer;
            cfg.valid_bits = 0;
            const hrp::io::ChosenOutput ch = hrp::io::choose_output_format(cfg);
            if (!ch.ok) {
                if (error != nullptr) {
                    *error = "该端点在独占模式下不接受 " + std::to_string(prefer) +
                             " 位容器（" + ch.error + "）；请改选 auto 或用 --list 查支持的格式";
                }
                return false;
            }
            cfg = ch.config;
            note_ = ch.note;
            if (!out_.open(cfg, error)) { return false; }
            opened = true;
        } else {
            // ★ 显式档：容器与有效位分别来自 bits_mode_to_format（唯一来源，有单元判据）★
            //   以前这里直接 `cfg.bits = bits_mode_`，于是 "24 in 32"（编码 10024）被当成
            //   10024 位去协商，报错里就出现"而选的是 10024 位"（2026-11-04 用户实测）。
            unsigned want_container = 0;
            unsigned want_valid = 0;
            if (!hrp::io::bits_mode_to_format(bits_mode_, want_container, want_valid)) {
                if (error != nullptr) { *error = "位深档非法：" + std::to_string(bits_mode_); }
                return false;
            }
            const unsigned want_norm = (want_valid == 0) ? want_container : want_valid;
            cfg.bits = want_container;
            cfg.valid_bits = want_valid;
            // ★ "容器 ≠ 有效位"（24-in-32）必须**跳过 IsFormatSupported、直接开流** ★
            // ★ "容器 ≠ 有效位"（24-in-32）：**完全跳过格式选择**，直接把 (32,24) 交给 Initialize ★
            //   依据 docs/方案-WASAPI独占24in32.md §1：`IsFormatSupported(独占, 24-in-32)` 返回
            //   0x88890008（说不支持），但 `Initialize` 实际**能成功**（18 组矩阵全过）。
            //   ★ 这里必须连 `choose_output_format` 一起跳过 ★ —— 它内部就是 IsFormatSupported，
            //     会把这个格式"协商"成设备自报的 16/16（2026-11-04 实测：报错说
            //     "设备只接受 16 位容器 / 16 位有效，而选的是 32 位容器 / 24 位有效"）。
            //   用户口径：放弃让驱动自报 24/32 位能力，直接尝试开流。
            if (want_valid != 0 && want_valid != want_container) {
                cfg.skip_probe = true;
                step("24-in-32：跳过 IsFormatSupported 与格式选择，直接尝试独占 Initialize（"
                     + std::to_string(want_container) + "/" + std::to_string(want_valid) + "）");
                note_ = "24-in-32：直接开流（不依赖 IsFormatSupported）";
                if (!out_.open(cfg, error)) { return false; }
                opened = true;
            } else {
                const hrp::io::ChosenOutput ch = hrp::io::choose_output_format(cfg);
                if (!ch.ok) {
                    if (error != nullptr) {
                        *error = "该端点在独占模式下不接受 " + std::to_string(want_container) +
                                 " 位容器 / " + std::to_string(want_norm) + " 位有效（" + ch.error +
                                 "）；请改选 auto 或用 --list 查支持的格式";
                    }
                    return false;
                }
                // 显式档**不允许降级**：协商结果必须就是要求的 (容器, 有效位)
                const unsigned got_bits = ch.config.bits;
                const unsigned got_valid =
                    (ch.config.valid_bits == 0) ? ch.config.bits : ch.config.valid_bits;
                if (got_bits != want_container || got_valid != want_norm) {
                    if (error != nullptr) {
                        *error = "设备只接受 " + std::to_string(got_bits) + " 位容器 / " +
                                 std::to_string(got_valid) + " 位有效，而选的是 " +
                                 std::to_string(want_container) + " 位容器 / " +
                                 std::to_string(want_norm) + " 位有效 ⇒ 明确失败（不静默降有效位）";
                    }
                    return false;
                }
                cfg = ch.config;
                note_ = ch.note;
                if (!out_.open(cfg, error)) { return false; }
                opened = true;
            }
            opened = true;
        }
        if (!opened) {
            if (error != nullptr) {
                *error = "该端点在独占模式下不接受 32/24/16 任何容器（" + last_err + "）；用 --list 查支持的格式";
            }
            return false;
        }
        // ★ 曾经这里还有一次 out_.open(cfg, error) ★（2026-10-23 删掉）
        //   三个分支都已经开过设备了，那次重复 open 会把同一个独占端点再开一遍 ——
        //   白白多一轮协商，且失败时错误信息会覆盖掉真正的第一个原因。
        // ★ 预填 **然后必须 start()** ★
        //   只 prefill 不 start 的后果（2026-10-21 实测）：设备不消费，但 `GetBuffer` 照样
        //   立刻返回空间 ⇒ 提交"成功"、written 飞涨（2 秒里写出 50 秒音频），实际一个字节都没播。
        //   这种"看起来在跑、其实没跑"是最难查的一类，所以写在这里当判据。
        // ★ DoP 载体必须 ≥24 位（2026-10-26 审核 C7）★ 协商结果不够就直接失败，
        //   不要把标记压坏后送去设备（那会掉出 DoP 锁：出声但是噪声，且不报错）。
        if (require_dop_) {
            const hrp::io::OutputConfig& neg = out_.negotiated();
            if (!hrp::io::dop_carrier_ok(neg.bits, neg.valid_bits, neg.is_float)) {
                if (error != nullptr) {
                    *error = "DoP 需要 >=24 位载体，而设备只给 " + std::to_string(neg.bits) +
                             " 位（有效 " + std::to_string(neg.valid_bits) +
                             "）⇒ 明确失败（把标记压到 16 位会掉出 DoP 锁，听起来是噪声）";
                }
                out_.stop();
                out_.close();
                return false;
            }
        }
        if (!out_.prefill(error)) { return false; }
        if (!out_.start()) {
            if (error != nullptr) { *error = "WASAPI Start 失败（设备可能被抢占）"; }
            return false;
        }
        return true;
    }

    void halt() override { out_.stop(); }

    // ★ 复用同一台设备切曲后，显式重启同一设备的流（2026-12-31）★
    //   现场日志（用户 2026-12-31）：曲终自动切曲时 `prepare_reuse` 成功、新 worker 也起来了，
    //   但之后 10 秒 `written` 始终为 0（被零帧看门狗判失败重开）。
    //   机制：曲终那一轮 `Engine::tick` 已把源取尽、不再往设备写，会停在设备流的"已排空"状态
    //   （事件不再来）；注意此时**不能**重新协商（不 open），只需把同一 client 的流 stop→prefill→start。
    //   与手动切换的区别：手动切换时设备正在跑，事件还在，所以那次 written 正常增长。
    bool restart_stream(std::string* error) {
        if (!out_.is_open()) {
            if (error != nullptr) { *error = "设备未打开，无法重启流"; }
            return false;
        }
        out_.stop();
        if (!out_.prefill(error)) { return false; }
        if (!out_.start()) {
            if (error != nullptr) { *error = "复用后 WASAPI Start 失败（设备可能被抢占）"; }
            return false;
        }
        return true;
    }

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
        // 节奏由调用方的 `wait_ready()` 管（Engine 在取源前就问过了）——
        // 这里只管提交，别再加等待，否则等待会重复。
        if (!out_.submit(buf, frames)) {
            if (error != nullptr) { *error = "WASAPI 提交失败（设备可能已断开或被抢占）"; }
            return false;
        }
        return true;
    }

    [[nodiscard]] std::size_t preferred_block() const override { return out_.buffer_frames(); }

    void set_cancel(const std::atomic<bool>* cancel) override { cancel_ = cancel; }

    // ★ 这一段数据是 **DoP**（2026-10-26 审核 C7）★
    //   DoP 的字是 24 位（标记 8 + 载荷 16）。若设备只接受 16 位容器，量化会把标记压坏，
    //   设备掉出 DoP 锁（出噪声）却不报错 ⇒ 必须在协商之后**明确失败**。
    //   以前这条只写在文档和 `evaluate_dsd_carriers()` 里，播放路径没有执行。
    void set_dop(bool v) noexcept { require_dop_ = v; }

    [[nodiscard]] bool is_reusable_for(unsigned channels, unsigned rate) const override {
        if (!out_.is_open()) { return false; }
        const hrp::io::OutputConfig& neg = out_.negotiated();
        return neg.channels == channels && neg.sample_rate == rate;
    }

    // ★ DoP 的空闲帧不能是裸 0 ★
    //   DoP 的字是"标记 + 16 位 DSD 载荷"，写裸 0 会让标记相位断掉（规范：缺 1 个标记就掉回 PCM）。
    //   把源提供的合法空帧（载荷 0x6969、标记接续）接给 WasapiOutput 的预填/排空/暂停路径。
    void set_idle(hrp::io::WasapiOutput::IdleFn fn) { out_.set_idle(std::move(fn)); }

    // 等设备周期事件（**可取消**）：等到 = 可以写；取消/超时 = 这一轮别写
    [[nodiscard]] bool wait_ready(unsigned timeout_ms) override {
        if (!out_.is_open()) { return false; }
        return out_.wait_for_space_or_cancel(timeout_ms, cancel_) != 0;
    }

    bool write_idle(std::size_t frames, std::string* error) override {
        if (!out_.submit_silence(frames)) {
            if (error != nullptr) { *error = "WASAPI 静音提交失败"; }
            return false;
        }
        return true;
    }

    // 协商自报：空 = 与请求一致；否则说明降级了什么
    [[nodiscard]] const std::string& note() const noexcept { return note_; }

    // ★ debug 级步骤回调（2026-11-04 用户要求）★
    //   把"每个候选格式怎么协商、为什么失败"逐条报出来 —— 出问题时能看清
    //   是"位深不支持"还是"采样率不支持"，而不是只有一句"打不开"。
    std::function<void(const std::string&)> on_step;
    void step(const std::string& s) const { if (on_step) { on_step(s); } }
    [[nodiscard]] const hrp::io::WasapiOutput& output() const noexcept { return out_; }
    [[nodiscard]] hrp::io::WasapiOutput& output() noexcept { return out_; }

  private:
    hrp::io::WasapiOutput out_;
    std::string device_id_;
    unsigned buffer_ms_ = 500;
    unsigned bits_mode_ = 0;   // 0=auto(32→24→16)；16/24/32=只认那一个
    unsigned src_bits_ = 24;
    bool require_dop_ = false;   // true ⇒ 协商结果必须能承载 24 位 DoP 字
    std::string note_;
    const std::atomic<bool>* cancel_ = nullptr;
};

}  // namespace hrp::player
