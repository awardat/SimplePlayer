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
// ★★ 2026-10-19 修掉一个真缺陷：worker 曾经引用调用方的栈 ★★
//   旧实现：`std::thread worker([&fn, &done, probe_ms]{ … done.store(true); })`
//   —— worker 捕获的是**调用方栈上的可调用对象**与**本帧里的局部 `atomic`**。
//   超时后 `detach()` 并返回 ⇒ 那个 worker 仍然会去写**已经销毁的栈帧**
//   （`done.store`）并调用**已经销毁的可调用对象** ⇒ **use-after-scope / use-after-free**。
//   **实测**（2026-10-19）：把判据里被 detach 的 worker 时长从 300 ms 拉到 3 s 之后，
//   在 4 个满核忙循环的负载下 `sp-tests` **6 次里崩 3 次**（退出码 `0xC0000005` 访问违例，
//   输出停在任意一条用例上）；而在同一负载下、worker 只睡 300 ms 时 5/5 全绿
//   —— 短睡眠只是让它**多数时候**落在还没被复用的栈上，缺陷一直在。
//   **修法**：worker **按值拥有**它需要的一切（可调用对象 + 完成标志都放进 `shared_ptr`），
//   于是 detach 之后它不碰调用方栈上的任何东西。
//
// ★ 使用纪律 ★
//   返回 false（超时）之后，**不要依赖 fn 的任何副作用**：那个工作线程还在里面（已 detach）。
//   本实现已把你的可调用对象**按值**复制进共享状态，所以你自己的局部变量可以先销毁；
//   但若你的 lambda 捕获了**引用**，超时后被引用的对象仍可能已销毁 —— 别这么做。
//   正道是：打印一句能说明问题的自报，然后立刻退出进程。

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <memory>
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
    // ★ worker 拥有它需要的一切（不引用调用方栈）★
    struct State {
        std::function<void()> fn;
        std::atomic<bool> done{false};
    };
    auto state = std::make_shared<State>();
    state->fn = std::forward<Fn>(fn);
    std::thread worker([state, probe_ms]() {
        if (probe_ms != 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(probe_ms));
        }
        state->fn();
        state->done.store(true, std::memory_order_release);
    });
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!state->done.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            // 绝不 join：它可能永远不返回。交给进程退出去回收。
            // worker 持有自己的 shared_ptr ⇒ detach 之后不会碰本帧的任何东西。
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
