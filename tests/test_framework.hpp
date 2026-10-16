// HRPlayer —— 极简自包含测试框架（不引入任何第三方依赖）
#pragma once

#include <sstream>
#include <string>
#include <vector>

namespace hrp::test {

struct TestCase {
    std::string name;
    void (*fn)();
};

std::vector<TestCase>& registry();
int failure_count();
void report_failure(const char* file, int line, const std::string& message);

// 写出"需要真实文件"的夹具（供 ctest 的过程级判据用）。
// 为什么由测试二进制写、而不是在 CMake 里拼：CMake 的 `string(ASCII)` **不允许 0**，
// 而 WAV 头里必然有 0 字节 ⇒ CMake 根本写不出一个能解的最小 WAV。
// 由**与单测同一个实现**生成还有个好处：两条判据用的是同一份字节，
// 不会出现"夹具不一致导致的假失败"。
void emit_fixtures(const std::string& dir);

template <typename A, typename B>
void check_eq(const A& a, const B& b, const char* expr_a, const char* expr_b,
              const char* file, int line) {
    if (!(a == b)) {
        std::ostringstream os;
        os << "期望相等: " << expr_a << " == " << expr_b << "  (左=" << a << ", 右=" << b << ")";
        report_failure(file, line, os.str());
    }
}

}  // namespace hrp::test

#define HRP_TEST(name)                                                          \
    static void hrp_test_##name();                                              \
    static const bool hrp_test_registered_##name =                              \
        (::hrp::test::registry().push_back({#name, &hrp_test_##name}), true);   \
    static void hrp_test_##name()

#define HRP_CHECK(cond)                                                         \
    do {                                                                        \
        if (!(cond)) {                                                          \
            ::hrp::test::report_failure(__FILE__, __LINE__, "断言失败: " #cond); \
        }                                                                       \
    } while (false)

#define HRP_CHECK_EQ(a, b) \
    ::hrp::test::check_eq((a), (b), #a, #b, __FILE__, __LINE__)
