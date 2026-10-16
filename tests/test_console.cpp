// 控制台 UTF-8 守卫测试
//
// 能被自动验证的是**不变量**：构造/析构之后控制台输出代码页必须回到原值。
// 这一条最容易写错，而写错的后果是"污染同一控制台窗口里后续的命令"——
// 属于会让人莫名其妙的问题，值得用测试钉住。
//
// 注：控制台代码页"是否真的变成 UTF-8"只能在真实控制台里肉眼确认
//（被重定向/走管道时守卫按设计不做任何改动）。

#include "test_framework.hpp"

#include <hrp/console.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

HRP_TEST(console_utf8_guard_restores_code_page) {
#ifdef _WIN32
    const UINT before = ::GetConsoleOutputCP();

    {
        hrp::core::ConsoleUtf8 guard;
        // 构造后要么已是 UTF-8、要么改成了 UTF-8、要么因为输出非控制台而未改动；
        // 三种情况都合法，这里只确认对象状态自洽。
        const UINT during = ::GetConsoleOutputCP();
        const bool is_utf8 = (during == CP_UTF8);
        HRP_CHECK_EQ(guard.active() ? is_utf8 : true, true);
    }

    const UINT after = ::GetConsoleOutputCP();
    // 关键不变量：析构必须恢复
    HRP_CHECK_EQ(after == before, true);

    // 重复构造/析构也必须稳定（不能把 UTF-8 当成"原值"记下来）
    for (int i = 0; i < 3; ++i) {
        hrp::core::ConsoleUtf8 g;
    }
    HRP_CHECK_EQ(::GetConsoleOutputCP() == before, true);
#else
    // 非 Windows 平台：守卫应为空操作
    hrp::core::ConsoleUtf8 guard;
    HRP_CHECK_EQ(guard.active(), false);
#endif
}
