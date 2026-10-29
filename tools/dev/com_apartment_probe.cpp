// 探针（不进构建）：定位"GUI 里探测线程卡死"的原因。
//
// 现象：sp-gui 里在后台线程调 enumerate_drivers(probe=true) 会**永远不返回**（>40 s）；
// 而控制台探针在工作线程里只要 ~5 s。两者最明显的差别是：GUI 主线程已经 CoInitializeEx(STA)。
//
// 这个探针把差别逐个试出来：
//   A. 主线程不碰 COM，工作线程默认（库内部会请求 STA）      ← 已知能成功
//   B. 主线程先 STA，工作线程默认                            ← 复现 GUI 的情形
//   C. 主线程先 STA，工作线程显式 MTA                        ← 候选修法
// 每一步都带 20 s 上限，卡住就打印并跳过。

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

#include <hrp/asio_info.hpp>
#include <hrp/asio_pcm.hpp>

namespace {

struct Result {
    bool returned = false;
    long long ms = 0;
    std::size_t drivers = 0;
    std::size_t ports = 0;
};

// 在工作线程里探测；main_apartment 决定主线程先占哪种 COM 单元
Result run_case(const char* name, DWORD main_apartment, DWORD worker_apartment) {
    if (main_apartment != 0) {
        ::CoInitializeEx(nullptr, main_apartment);
    }
    Result r;
    std::thread th([&]() {
        if (worker_apartment != 0) {
            ::CoInitializeEx(nullptr, worker_apartment);
        }
        const auto t0 = std::chrono::steady_clock::now();
        std::string err;
        const auto reports = hrp::io::asio::enumerate_drivers(&err, true);
        r.ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - t0)
                   .count();
        r.drivers = reports.size();
        for (const auto& d : reports) {
            r.ports += hrp::io::asio::output_port_groups(d).size();
        }
        r.returned = true;
    });
    const auto t0 = std::chrono::steady_clock::now();
    while (!r.returned &&
           std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (r.returned) {
        th.join();
        std::printf("  %-46s 返回 %lld ms，驱动 %zu 个，端口组 %zu\n", name, r.ms, r.drivers,
                    r.ports);
    } else {
        th.detach();
        std::printf("  %-46s **20 秒内没返回（卡住）**\n", name);
    }
    if (main_apartment != 0) {
        ::CoUninitialize();
    }
    std::fflush(stdout);
    return r;
}

}  // namespace

int main() {
    std::printf("=== ASIO 探测：主线程 COM 单元 vs 探测线程 ===\n");
    run_case("A 主线程无 COM，工作线程默认", 0, 0);
    run_case("B 主线程 STA，工作线程默认", COINIT_APARTMENTTHREADED, 0);
    run_case("C 主线程 STA，工作线程 MTA", COINIT_APARTMENTTHREADED, COINIT_MULTITHREADED);
    std::printf("=== 完 ===\n");
    return 0;
}
