// Report 的判据 —— 钉住**兼容性契约**（所有既有的 check-*.ps1 与实测记录都依赖这个形状）
//
// 契约（见 src/core/include/hrp/report.hpp）：
//   · text() 逐行 `key=value\n`；
//   · put_b 写 **"1"/"0"**（不是 true/false）；
//   · put_d 默认 **3 位小数**、可显式指定精度；
//   · 顺序 = 插入顺序（脚本按行 grep，不按字母序）。
//
// 牙（验过）：把 put_b 改成写 true/false ⇒ 用例 ① 失败；把 put_d 的默认精度改成 6 ⇒ 用例 ② 失败。

#include "test_framework.hpp"

#include <string>

#include <hrp/report.hpp>

// ① 布尔用 "1"/"0"，且顺序就是插入顺序
HRP_TEST(report_bool_uses_one_zero_in_insertion_order) {
    hrp::player::Report r;
    r.put("verdict", "PASS");
    r.put_b("bit_perfect", true);
    r.put_b("dsd", false);
    HRP_CHECK_EQ(r.text(), std::string("verdict=PASS\nbit_perfect=1\ndsd=0\n"));
    HRP_CHECK_EQ(r.size(), 3u);
    HRP_CHECK_EQ(r.empty(), false);
}

// ② 数字：默认 3 位小数，显式精度生效；整数走 put_u/put_i
HRP_TEST(report_numbers_format_is_stable) {
    hrp::player::Report r;
    r.put_d("driver_rate", 2813000.0);
    r.put_d("ratio", 1.0012345, 6);
    r.put_u("frames", 2822400u);
    r.put_i("silence_db", -90);
    HRP_CHECK_EQ(r.text(), std::string("driver_rate=2813000.000\nratio=1.001235\nframes=2822400\nsilence_db=-90\n"));
}

// ③ 空报告 = 空字符串（不是 "\n"），便于脚本判断"没东西"
HRP_TEST(report_empty_text_is_empty) {
    hrp::player::Report r;
    HRP_CHECK_EQ(r.empty(), true);
    HRP_CHECK_EQ(r.text(), std::string());
    HRP_CHECK_EQ(r.all().size(), 0u);
}
