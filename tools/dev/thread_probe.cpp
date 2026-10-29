// 探针（不进构建）：从**工作线程**里探测 ASIO，确认"探测会不会卡住"。
//
// 背景：GUI 的端口下拉要异步探测（不能阻塞 UI），但实测发现探测线程一直不返回。
// 这个探针把场景缩到最小：主线程不碰 COM，起一个 std::thread 跑 enumerate_drivers(true)，
// 主线程带超时等待。如果这里也卡，就说明是"库/驱动在非主线程上的行为"，与 GUI 集成无关。

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include <hrp/asio_info.hpp>
#include <hrp/asio_pcm.hpp>

int main() {
    std::printf("=== 工作线程里探测 ASIO ===\n");
    for (int attempt = 1; attempt <= 2; ++attempt) {
        std::vector<hrp::io::asio::DriverReport> reports;
        std::string err;
        std::atomic<bool> done{false};
        const auto t0 = std::chrono::steady_clock::now();
        std::thread th([&]() {
            reports = hrp::io::asio::enumerate_drivers(&err, true);
            done.store(true);
        });
        // 10 秒上限
        while (!done.load() &&
               std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        if (!done.load()) {
            std::printf("  第 %d 次：**10 秒内没有返回** ⇒ 卡住了（线程仍未结束）\n", attempt);
            th.detach();
            continue;
        }
        th.join();
        std::printf("  第 %d 次：%lld ms，驱动 %zu 个%s%s\n", attempt,
                    static_cast<long long>(ms), reports.size(), err.empty() ? "" : "，err=",
                    err.c_str());
        for (const auto& r : reports) {
            std::printf("    [%s] probe=%ld ms in/out=%ld/%ld ports=%zu%s%s\n",
                        r.registry_name.c_str(), r.probe_ms, r.input_channels,
                        r.output_channels,
                        hrp::io::asio::output_port_groups(r).size(),
                        r.error.empty() ? "" : " err=", r.error.c_str());
        }
    }
    std::printf("=== 完 ===\n");
    return 0;
}
