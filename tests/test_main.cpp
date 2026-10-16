#include <hrp/console.hpp>
#include "test_framework.hpp"

#include <cstdio>
#include <exception>

namespace hrp::test {
namespace {

int g_failure_count = 0;
std::vector<TestCase> g_tests;

}  // namespace

std::vector<TestCase>& registry() { return g_tests; }

int failure_count() { return g_failure_count; }

void report_failure(const char* file, int line, const std::string& message) {
    ++g_failure_count;
    std::printf("      [FAIL] %s:%d  %s\n", file, line, message.c_str());
}

}  // namespace hrp::test

int main() {
    // ★ stdout 改成**不缓冲** ★
    // 理由：进程崩溃（访问违例等）时 stdio 的块缓冲不会被冲出，于是"崩在哪个用例"
    // 变成猜谜。代价在测试里可忽略，换来的是"最后一行 = 崩溃点"这条可靠线索。
    // ⚠ 这里必须用 _IONBF：第一版用了 `_IOLBF` + size=0，而"buf 为 null 时 size 决定
    //   新缓冲大小" ⇒ 0 字节缓冲，输出被截断成半行（实测：连用例名字都缺一半，
    //   还让人以为字符串被踩了）。
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    hrp::core::ConsoleUtf8 console_utf8;  // 让 UTF-8 中文在当前控制台正确显示

    using namespace hrp::test;

    // 注：旧仓库这里还有一个 `--emit-fixtures <目录>` 模式（为 CD/EQ 的 ctest 写夹具）。
    // 那条线不在本仓库范围内，所以连同夹具生成器一起删掉了 —— 本仓库的判据都是
    // **自包含**的（不需要外部素材，也不依赖 res/）。将来若需要进程级判据，再加回来。

    std::printf("== SimplePlayer 单元测试 =============================\n");

    int failed_tests = 0;
    for (const TestCase& test : registry()) {
        const int before = failure_count();
        std::printf("  - %s\n", test.name.c_str());
        try {
            test.fn();
        } catch (const std::exception& e) {
            report_failure("<exception>", 0, std::string("未捕获异常: ") + e.what());
        } catch (...) {
            report_failure("<exception>", 0, "未捕获的未知异常");
        }
        if (failure_count() > before) {
            ++failed_tests;
        }
    }

    const int total = static_cast<int>(registry().size());
    std::printf("------------------------------------------------------\n");
    std::printf("用例 %d 个，失败 %d 个，断言失败 %d 处\n", total, failed_tests,
                failure_count());
    std::printf("%s\n", failed_tests == 0 ? "全部通过。" : "存在失败。");

    return failed_tests == 0 ? 0 : 1;
}
