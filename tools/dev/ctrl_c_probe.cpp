// Ctrl+C 优雅收尾的探针（**不进构建**；只在开发机上跑，用来给"按 Ctrl+C 会优雅收尾"这条
// 用户可见行为提供判据）。
//
// 为什么需要它：`SetConsoleCtrlHandler` 的接线是那种"看起来写了、其实没生效"的代码 ——
// 只有真的发一次 CTRL_C_EVENT 才知道。做法：
//   ① 用 CREATE_NEW_PROCESS_GROUP 在同一控制台里起 simpleplayer（长文件、不设 --seconds）；
//   ② 等它把步骤打印到"开始播放"；
//   ③ `GenerateConsoleCtrlEvent(CTRL_C_EVENT, 子进程 pid)`；
//   ④ 看它是否**优雅退出**（退出码 0）、报告里 interrupted=1、verdict=PASS。
//
// 用法：ctrl_c_probe.exe <simpleplayer.exe> <音频文件> <报告输出路径> [等待秒数]

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <shellapi.h>  // CommandLineToArgvW（必须在 windows.h 之后）

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

[[nodiscard]] std::wstring to_wide(const std::string& s) {
    if (s.empty()) {
        return {};
    }
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

[[nodiscard]] std::string utf8_from_wide(const std::wstring& w) {
    if (w.empty()) {
        return {};
    }
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                        nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr,
                          nullptr);
    return s;
}

[[nodiscard]] std::string read_ascii(const std::string& path) {
    HANDLE h = ::CreateFileW(to_wide(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return {};
    }
    char buf[8192] = {};
    DWORD got = 0;
    ::ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
    ::CloseHandle(h);
    return std::string(buf, got);
}

}  // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    // ★ 必须用宽字符命令行取参数 ★：C 运行时的 argv 在 Windows 上按 ANSI 代码页解码，
    // 非 ASCII 路径会变成乱码（实测：日文文件名打不开）。本项目全线走宽字符路径。
    int wargc = 0;
    wchar_t** wargv = ::CommandLineToArgvW(::GetCommandLineW(), &wargc);
    if (wargv == nullptr || wargc < 4) {
        std::printf("用法: ctrl_c_probe.exe <simpleplayer.exe> <音频文件> <报告路径> [等待秒数]\n");
        return 2;
    }
    const std::wstring exe = wargv[1];
    const std::wstring file = wargv[2];
    const std::wstring report_w = wargv[3];
    const std::string report = utf8_from_wide(report_w);
    const int wait_s = (wargc >= 5) ? std::atoi(utf8_from_wide(wargv[4]).c_str()) : 4;
    // argv[5..] 原样透传给播放器（例如 --asio），方便对两条输出路径各跑一遍
    std::wstring extra;
    for (int i = 5; i < wargc; ++i) {
        extra += L" ";
        extra += wargv[i];
    }

    std::wstring cmdline = L"\"" + exe + L"\" \"" + file + L"\" --yes --report \"" +
                           report_w + L"\" --progress-ms 500 --stall-ms 0 --seconds 30" + extra;
    std::vector<wchar_t> mutable_cmd(cmdline.begin(), cmdline.end());
    mutable_cmd.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    // CREATE_NEW_PROCESS_GROUP：让 CTRL_C_EVENT 只送到它，不波及本探针
    if (::CreateProcessW(exe.c_str(), mutable_cmd.data(), nullptr, nullptr, FALSE,
                         CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &si, &pi) == 0) {
        std::printf("  CreateProcess 失败（%lu）\n", ::GetLastError());
        return 2;
    }
    std::printf("  已启动 simpleplayer（pid %lu），等 %d 秒后发 CTRL_BREAK_EVENT…\n", pi.dwProcessId,
                wait_s);
    ::Sleep(static_cast<DWORD>(wait_s) * 1000);
    ::DeleteFileW(report_w.c_str());

    // ★ 为什么是 CTRL_BREAK_EVENT 而不是 CTRL_C_EVENT ★
    // Windows 文档明确：CTRL_C_EVENT **不能**发给进程组 —— 传非零组号时函数返回成功，
    // 但组内进程**收不到**该信号（实测：子进程于是完整播完 163 秒，interrupted=0）。
    // CTRL_BREAK_EVENT 可以发给进程组。我们的处理器对两者走同一条路径
    // （console_ctrl_handler 同时处理 CTRL_C_EVENT 与 CTRL_BREAK_EVENT），
    // 所以这条判据验证的是"信号 → 标志 → 优雅收尾"这整条接线。
    if (::GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pi.dwProcessId) == 0) {
        std::printf("  GenerateConsoleCtrlEvent 失败（%lu）\n", ::GetLastError());
        ::TerminateProcess(pi.hProcess, 99);
        return 2;
    }
    std::printf("  已发送 CTRL_BREAK_EVENT（进程组），等待进程退出…\n");
    DWORD waited = ::WaitForSingleObject(pi.hProcess, 25000);
    DWORD code = 99;
    if (waited != WAIT_OBJECT_0) {
        // 兜底：绝不让探针挂住（子进程还有 --seconds 30 的上限）
        std::printf("  25 秒内没退出 ⇒ 强杀（这本身就是失败）\n");
        ::TerminateProcess(pi.hProcess, 98);
        ::WaitForSingleObject(pi.hProcess, 5000);
        waited = ::WaitForSingleObject(pi.hProcess, 5000);
    }
    ::GetExitCodeProcess(pi.hProcess, &code);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    std::printf("  等待结果: %s；退出码 %lu\n", waited == WAIT_OBJECT_0 ? "已退出" : "仍未退出",
                static_cast<unsigned long>(code));

    const std::string text = read_ascii(report);
    if (text.empty()) {
        std::printf("  ✗ 没写出报告 —— 说明进程是被硬杀的，不是优雅收尾\n");
        return 1;
    }
    const bool has_interrupted = text.find("interrupted=1") != std::string::npos;
    const bool verdict_pass = text.find("verdict=PASS") != std::string::npos;
    // "提前停下"的证据：写入帧数明显小于 --seconds 30 的上限（44100×30 = 1323000）
    // 写入帧数的键名随模式不同：WASAPI 是 submitted_frames，ASIO 是 frames_written
    long long written = -1;
    for (const char* key : {"submitted_frames=", "frames_written="}) {
        const std::size_t at = text.find(key);
        if (at != std::string::npos) {
            written = std::atoll(text.c_str() + at + std::strlen(key));
            break;
        }
    }
    std::printf("  报告: interrupted=1 %s；verdict=PASS %s；写入帧数=%lld（上限 1323000）\n",
                has_interrupted ? "有" : "★缺", verdict_pass ? "有" : "★缺", written);
    if (code == 0 && has_interrupted && verdict_pass && written > 0 && written < 1323000) {
        std::printf("  ✔ 优雅收尾成立（退出码 0、自报被中断、且确实提前停下）\n");
        return 0;
    }
    std::printf("  ✗ 未达预期\n");
    return 1;
}
