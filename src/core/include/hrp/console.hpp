#pragma once

// ============================================================================
// 控制台 UTF-8 输出修正
// ============================================================================
// 现象：工具输出的是 UTF-8 字节，而 Windows 控制台默认代码页是 936(GBK)，
//   于是在 pwsh / cmd 里**直接运行**时中文变乱码。
//
// 做法：把控制台输出代码页临时设为 65001(UTF-8)，析构时**恢复**。
//
// 为什么是"改控制台"而不是"改自己的输出编码"：
//   控制台里的字节流只有一种解释方式。让控制台按 UTF-8 解释，成本最低，
//   而且**不改变字节流**——输出被重定向到文件时依然是干净的 UTF-8。
//
// 为什么必须恢复：
//   控制台代码页是**整个控制台会话**的全局状态。不恢复会污染同一窗口里
//   后续命令（包括用户自己的脚本）。析构恢复是 RAII 的基本要求。
//
// 为什么只在 stdout 是控制台时才动手：
//   输出走管道/文件时（例如 `hrp-probe > out.txt`、或被别的程序捕获），
//   控制台代码页与这段字节流无关，改了只是无谓地影响别的程序。
//
// 用法：在 main 的第一行放 `hrp::core::ConsoleUtf8 console_utf8;`
//
// 注意：本文件刻意做成 header-only —— 它只依赖两个 Win32 调用，
//   为它单开一个编译单元并改动构建列表并不划算。

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <cstdio>

namespace hrp::core {

class ConsoleUtf8 {
public:
    ConsoleUtf8() noexcept {
#ifdef _WIN32
        // 只有 stdout 确实是控制台时才改；被重定向时保持不动
        const HANDLE out = ::GetStdHandle(STD_OUTPUT_HANDLE);
        DWORD mode = 0;
        if (out == nullptr || out == INVALID_HANDLE_VALUE ||
            ::GetConsoleMode(out, &mode) == 0) {
            return;
        }
        const UINT cp = ::GetConsoleOutputCP();
        if (cp == CP_UTF8) {
            return;  // 已经是 UTF-8：不需要改，也就没有需要恢复的东西
        }
        if (::SetConsoleOutputCP(CP_UTF8) != 0) {
            previous_cp_ = cp;
            active_ = true;
        }
#endif
    }

    ~ConsoleUtf8() {
#ifdef _WIN32
        if (active_) {
            ::SetConsoleOutputCP(previous_cp_);
        }
#endif
    }

    ConsoleUtf8(const ConsoleUtf8&) = delete;
    ConsoleUtf8& operator=(const ConsoleUtf8&) = delete;
    ConsoleUtf8(ConsoleUtf8&&) = delete;
    ConsoleUtf8& operator=(ConsoleUtf8&&) = delete;

    // 是否真的改了控制台代码页（输出被重定向时为 false）
    [[nodiscard]] bool active() const noexcept { return active_; }

private:
    unsigned previous_cp_ = 0;
    bool active_ = false;
};

}  // namespace hrp::core
