// bounded_call 判据
//
// 为什么这个原语要单独测：它是"驱动卡住时能把控制权交回来"的**唯一**依靠。
// 一旦它自己写错（比如超时后仍然 join、或返回值搞反），后果是**进程永远挂住** ——
// 而那正是它要解决的问题，会以"越修越糟"的形式出现。
//
// 覆盖四点：
//   ① 正常完成 ⇒ true，且副作用可见
//   ② 超时 ⇒ false（且**不能** join 卡住自己）
//   ③ timeout_ms == 0 ⇒ 直通（不设上限的既有口径）
//   ④ 超时后进程仍然活着（被 detach 的线程不会把进程带走）

#include "test_framework.hpp"

#include <atomic>
#include <chrono>
#include <thread>

#include <hrp/bounded_call.hpp>

// 时间敏感判据用的 worker 时长（文件作用域 ⇒ 下面的 lambda 保持**空捕获**，
// 这样被 detach 的线程不会碰到任何已销毁的对象）。
// 取值原则：相对被测上限留**两个数量级**余量 —— 机器再忙也不会让 worker 先结束而假失败。
constexpr long long kWorkerMs = 3000;      // 对 30 ms 上限：100× 余量
constexpr long long kLeakWorkerMs = 600;   // 对 10 ms 上限：60× 余量

HRP_TEST(bounded_call_completes_and_exposes_side_effects) {
    int value = 0;
    const bool finished = hrp::core::bounded_call(5000, [&value]() { value = 42; });
    HRP_CHECK_EQ(finished, true);
    HRP_CHECK_EQ(value, 42);  // join 之后可见
}

HRP_TEST(bounded_call_times_out_without_blocking_the_caller) {
    // ★ 时间敏感判据的写法（2026-10-19 修：这条曾经**飘过**）★
    // 原来：上限 30 ms、worker 睡 300 ms，并断言"调用方在 **250 ms** 内返回"。
    // 机器繁忙时这不成立：调用方若被调度延迟 >300 ms，worker 反而**先**结束
    // ⇒ `finished` 变成 true ⇒ **假失败**。
    // 实测依据：本机刚跑完一次 649 MB 解码 + 真机播放之后，全套用例出现过一次假失败
    //（连跑 5 次不复现 —— 典型的负载相关飘移）。
    // 现在两条都改稳：① worker 时长拉到 **3000 ms**（相对上限 100× 余量）；
    //                    ② "没被阻塞"的判据写成**相对**形式（远早于 worker 结束），不用绝对毫秒。
    const auto t0 = std::chrono::steady_clock::now();
    // 捕获空，避免被 detach 的线程在用例返回后碰到已销毁的对象
    const bool finished = hrp::core::bounded_call(30, []() {
        std::this_thread::sleep_for(std::chrono::milliseconds(kWorkerMs));
    });
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    HRP_CHECK_EQ(finished, false);
    // 相对判据：在 worker 自然结束的 1/3 之前就返回 ⇒ 说明确实"没等它"
    HRP_CHECK_EQ(elapsed < kWorkerMs / 3, true);
    // 让被 detach 的线程继续跑（它不碰任何共享状态），这里只留一点余量避免与后续用例交错
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

HRP_TEST(bounded_call_zero_timeout_means_no_limit) {
    int value = 0;
    const bool finished = hrp::core::bounded_call(0, [&value]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        value = 7;
    });
    HRP_CHECK_EQ(finished, true);
    HRP_CHECK_EQ(value, 7);
}

HRP_TEST(bounded_call_survives_a_leaked_worker) {
    // 连续超时多次：被 detach 的线程不能把进程带走，也不能影响后面的调用。
    // ★ 同样把 worker 时长拉开（10 ms 上限 vs 600 ms worker = 60× 余量）★：
    // 原来只有 60 ms，机器一忙调用方被延迟超过它就看不到超时 ⇒ 假失败。
    for (int i = 0; i < 3; ++i) {
        const bool finished = hrp::core::bounded_call(10, []() {
            std::this_thread::sleep_for(std::chrono::milliseconds(kLeakWorkerMs));
        });
        HRP_CHECK_EQ(finished, false);
    }
    int value = 0;
    const bool ok = hrp::core::bounded_call(5000, [&value]() { value = 1; });
    HRP_CHECK_EQ(ok, true);
    HRP_CHECK_EQ(value, 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
}

HRP_TEST(bounded_call_worker_owns_its_callable) {
    // ★ 这条钉住 2026-10-19 修掉的那个缺陷的**形状**（确定性，不靠运气）★
    // 旧实现：worker 捕获 `&fn`（**调用方栈上**的可调用对象）与 `&done`（本帧的局部 atomic）。
    //   超时 detach 之后，那个 worker 仍会去调**已销毁**的可调用对象、写**已销毁**的栈帧。
    //   实测：把被 detach 的 worker 时长拉到 3 s 后，4 核满载下 `sp-tests` **6 次里崩 3 次**
    //   （退出码 0xC0000005）；worker 只睡 300 ms 时 5/5 全绿 —— 短睡眠只是让它多数时候
    //   落在还没被复用的栈上，缺陷一直在。
    // 新实现：worker **按值拥有**可调用对象（搬进 shared_ptr 的共享状态）。
    // 判据用 `use_count` 直接量"谁还持有它"：
    //   · 语句结束（调用方的临时 lambda 已销毁）之后，若 worker 手里还有一份 ⇒ use_count ≥ 2；
    //   · worker 结束之后 ⇒ 回到 1。
    auto token = std::make_shared<int>(7);
    const bool finished = hrp::core::bounded_call(10, [token]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    });
    HRP_CHECK_EQ(finished, false);
    // 注意：这一行在**下一条语句**里 —— 调用方的临时 lambda 已经销毁。
    // 旧实现到这里 use_count == 1（worker 只握着一个悬空引用）⇒ 判据失败。
    HRP_CHECK_EQ(token.use_count() >= 2, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    HRP_CHECK_EQ(token.use_count(), 1);   // worker 已结束并释放它那一份
}
