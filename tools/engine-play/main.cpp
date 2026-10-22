// sp-engine-play —— Engine + 真设备的最小驱动（诊断 + 冒烟）
//   sp-engine-play <文件> [--seconds N] [--device id] [--gain dB]
// 它不打印花哨东西，只把 Engine 的每一步结果与统计打出来：
//   打开/协商/块长/每块 got/曲终原因；失败时给出**具体哪一步**。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include <hrp/engine.hpp>
#include <hrp/player_source.hpp>
#include <chrono>

#include <hrp/wasapi_sink.hpp>

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("用法: sp-engine-play <文件.wav|.flac> [--seconds N] [--device id] [--gain dB]\n");
        return 2;
    }
    std::string path = argv[1];
    double seconds = 2.0;
    std::string device;
    double gain_db = 0.0;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) { seconds = std::atof(argv[++i]); }
        else if (std::strcmp(argv[i], "--device") == 0 && i + 1 < argc) { device = argv[++i]; }
        else if (std::strcmp(argv[i], "--gain") == 0 && i + 1 < argc) { gain_db = std::atof(argv[++i]); }
    }

    hrp::player::Source src;
    std::string err;
    if (!src.open(path, &err)) { std::printf("打开失败: %s\n", err.c_str()); return 1; }
    std::printf("源: %s / %u Hz / %u ch / %u bit / %zu 帧（%.3f 秒）\n", src.kind().c_str(), src.rate(),
                src.channels(), src.bits(), src.frame_count(), static_cast<double>(src.frame_count()) / src.rate());

    hrp::player::WasapiSink sink(device, 500, src.bits());
    hrp::player::Engine eng(src, sink);
    const std::size_t block = 0;   // 0 = 让设备报首选块长（独占模式的硬要求）
    if (!eng.prepare(block, &err)) { std::printf("prepare 失败: %s\n", err.c_str()); return 1; }
    std::printf("设备缓冲: %zu 帧（%.1f ms）；块长: %zu 帧；协商: %s\n",
                sink.output().buffer_frames(), sink.output().buffer_ms(), eng.block_frames(), sink.note().empty() ? "（与请求一致）" : sink.note().c_str());
    eng.set_gain(gain_db);
    if (!eng.play(&err)) { std::printf("play 失败: %s\n", err.c_str()); return 1; }

    // ★ 按**墙钟**跑，不按固定 tick 数 ★
    //   块长由设备决定（本机独占 500 ms/块），用"50 块/秒"去数会跑成 50 秒（实测）。
    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t t = 0;; ++t) {
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (elapsed >= seconds) { break; }
        std::string terr;
        const auto t_start = std::chrono::steady_clock::now();
        const bool more = eng.tick(&terr);
        const auto t_end = std::chrono::steady_clock::now();
        const double tick_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
        if (t < 3 || !terr.empty()) {
            std::printf("  tick %zu (%.1f ms): more=%d err='%s' written=%llu idle=%llu starv=%llu pos=%llu\n", t,
                        tick_ms,
                        more ? 1 : 0, terr.c_str(),
                        static_cast<unsigned long long>(eng.stats().written_frames),
                        static_cast<unsigned long long>(eng.stats().idle_frames),
                        static_cast<unsigned long long>(eng.stats().starvations),
                        static_cast<unsigned long long>(eng.transport().position_frames()));
        }
        if (!terr.empty()) { std::printf("失败: %s\n", terr.c_str()); return 1; }
        if (!more) { std::printf("曲终（第 %zu 次 tick）\n", t); break; }
    }
    // ★ 分段计时：停止到底卡在哪一步 ★
    const auto t_stop0 = std::chrono::steady_clock::now();
    // 分段计时：**先 stop 再 close**（与 Engine::stop 的路径一致）。
    // 实测（2026-10-22）：这台驱动上 `IAudioClient::Stop()` 要 **≈4.0 s**；
    // 跳过它直接 `close()` 也要 **≈4.0 s** —— 说明代价在"释放/排空"本身，换个入口躲不掉。
    sink.halt();
    const auto t_halt = std::chrono::steady_clock::now();
    eng.stop();                                    // Engine::stop → sink.close()
    const auto t_close = std::chrono::steady_clock::now();
    std::printf("  停止耗时: halt %.1f ms + close %.1f ms\n",
                std::chrono::duration<double, std::milli>(t_halt - t_stop0).count(),
                std::chrono::duration<double, std::milli>(t_close - t_halt).count());
    std::printf("统计: 写出 %llu 帧、空闲 %llu 帧、饿死 %llu、暂停/恢复 %llu/%llu\n",
                static_cast<unsigned long long>(eng.stats().written_frames),
                static_cast<unsigned long long>(eng.stats().idle_frames),
                static_cast<unsigned long long>(eng.stats().starvations),
                static_cast<unsigned long long>(eng.transport().pauses()),
                static_cast<unsigned long long>(eng.transport().resumes()));
    return 0;
}
