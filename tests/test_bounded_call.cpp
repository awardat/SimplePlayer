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

HRP_TEST(bounded_call_completes_and_exposes_side_effects) {
    int value = 0;
    const bool finished = hrp::core::bounded_call(5000, [&value]() { value = 42; });
    HRP_CHECK_EQ(finished, true);
    HRP_CHECK_EQ(value, 42);  // join 之后可见
}

HRP_TEST(bounded_call_times_out_without_blocking_the_caller) {
    const auto t0 = std::chrono::steady_clock::now();
    // 捕获空，避免被 detach 的线程在用例返回后碰到已销毁的对象
    const bool finished = hrp::core::bounded_call(30, []() {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    });
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    HRP_CHECK_EQ(finished, false);
    // 必须在"上限附近"就返回（不能等到那 300 ms 结束）——留足调度余量
    HRP_CHECK_EQ(elapsed < 250, true);
    // 等那个被 detach 的线程自然结束，免得与后续用例交错
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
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
    // 连续超时多次：被 detach 的线程不能把进程带走，也不能影响后面的调用
    for (int i = 0; i < 3; ++i) {
        const bool finished = hrp::core::bounded_call(10, []() {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
        });
        HRP_CHECK_EQ(finished, false);
    }
    int value = 0;
    const bool ok = hrp::core::bounded_call(5000, [&value]() { value = 1; });
    HRP_CHECK_EQ(ok, true);
    HRP_CHECK_EQ(value, 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
}
