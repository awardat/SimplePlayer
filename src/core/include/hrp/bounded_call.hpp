#pragma once

// ============================================================================
// 有上限的调用（bounded_call）—— 给"可能永远不返回"的设备调用设一个上限
// ============================================================================
// 为什么需要它（2026-10-18 实测）：
//   Windows 独占模式下，音频引擎向驱动发的 IOCTL **可能不返回**。gdb 现场：
//       主线程  ntdll!ZwDeviceIoControlFile
//               ← KERNELBASE!DeviceIoControl
//               ← AUDIOKSE.dll（4 帧）
//               ← AudioSes.dll（3 帧）
//   此时进程 CPU 只有 0.05 s、转储 0 字节，**没有任何输出**，看起来像"卡住不动"。
//
//   更糟的是它会**放大**：独占模式占着端点 ⇒ 之后每次尝试都跟着阻塞 ——
//   实测连 `--list`（枚举/探测）、`--dry-run`（协商要碰设备）乃至 ASIO 的 `ASIOInit`
//   全部一起卡住，现象上像"驱动彻底坏了"。
//   （实测止损：把残留进程杀干净后，`--dry-run`/ASIO/WASAPI 立刻全部恢复。）
//
// 所以：**碰设备的调用必须有上限**。超时后**不可能**把那个调用中断（它在驱动里），
// 唯一可靠的做法是**尽快结束进程**（进程一死，端点即释放）。
// 本工具只负责"按时放弃并交出控制权"，退不退、怎么报由调用方决定。
//
// ★ 使用纪律 ★
//   返回 false（超时）之后，调用方**不得再访问** fn 捕获的任何对象 ——
//   那个工作线程还在里面（已 detach），继续碰就是数据竞争。
//   正道是：打印一句能说明问题的自报，然后立刻退出进程。

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <utility>

namespace hrp::core {

// 在**工作线程**上执行 fn；timeout_ms 到点仍未完成则返回 false（并把线程 detach）。
//   · 返回 true：fn 已执行完，其写入对本线程可见（join 提供了同步）
//   · 返回 false：已超时，工作线程被 detach（进程退出时由 OS 回收）
//   · timeout_ms == 0：不设上限，直接在本线程调用（便于"--xxx-ms 0 = 关闭"的既有口径）
template <typename Fn>
[[nodiscard]] bool bounded_call(unsigned timeout_ms, Fn&& fn) {
    if (timeout_ms == 0) {
        fn();
        return true;
    }
    // 判据用的**注入点**（只影响行为验证，不进任何音频逻辑）：
    //   环境变量 SP_BOUNDED_CALL_PROBE_MS=<n> ⇒ 工作线程在真正调用前先睡 n 毫秒。
    // 为什么需要它：本机的设备调用只要 1–2 ms，撞不上很小的上限 ⇒ "超时 ⇒ 报错 ⇒ 退出"
    // 这条链路**无法被稳定触发**，判据就没有牙。注入点让它可以被判据确定性地走一遍。
    unsigned probe_ms = 0;
    if (const char* env = std::getenv("SP_BOUNDED_CALL_PROBE_MS")) {
        probe_ms = static_cast<unsigned>(std::strtoul(env, nullptr, 10));
    }
    std::atomic<bool> done{false};
    std::thread worker([&fn, &done, probe_ms]() {
        if (probe_ms != 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(probe_ms));
        }
        fn();
        done.store(true, std::memory_order_release);
    });
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!done.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            // 绝不 join：它可能永远不返回。交给进程退出去回收。
            worker.detach();
            return false;
        }
        // 轮询间隔（2 ms）：上限的"准度"取决于它 —— 10 ms 会让"上限 1 ms"这类小值失真。
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    worker.join();
    return true;
}

}  // namespace hrp::core
