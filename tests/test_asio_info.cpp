// ASIO 驱动枚举的判据（M2）
//
// 能断言什么、不能断言什么：
//   · **不能**断言"本机一定有 ASIO 驱动"（无驱动的机器/CI 上那是环境问题，不是缺陷）；
//   · **能**断言：枚举在有无驱动两种情况下都**不崩**、返回的字段自洽（有 CLSID 才有 ID、
//     有探测结果才有采样率与通道数）、以及 `probe_capabilities=false` 时**绝不**填探测字段
//     （那条路径一旦填了探测结果，就说明它偷偷 init 了驱动 —— 会改掉设备采样率）。

#include "test_framework.hpp"

#include <cstdio>
#include <string>
#include <vector>

#include <hrp/asio_info.hpp>

HRP_TEST(asio_enumeration_is_safe_and_self_consistent) {
    std::string err;
    // 只读注册表（播放路径用的就是这一种）
    const std::vector<hrp::io::asio::DriverReport> drivers =
        hrp::io::asio::enumerate_drivers(&err, false);

    std::printf("    注册表里的 ASIO 驱动：%zu 个", drivers.size());
    for (const hrp::io::asio::DriverReport& d : drivers) {
        std::printf(" [%s]", d.registry_name.c_str());
    }
    std::printf("\n");

    for (const hrp::io::asio::DriverReport& d : drivers) {
        // 有名字是必须的（枚举键名）
        HRP_CHECK_EQ(d.registry_name.empty(), false);
        // 没有 CLSID 的项必须带 error（而不是静默留空）
        if (d.clsid.empty()) {
            HRP_CHECK_EQ(d.error.empty(), false);
        } else {
            // CLSID 文本形态：{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}
            HRP_CHECK_EQ(d.clsid.size() >= 38, true);
            HRP_CHECK_EQ(d.clsid.front(), '{');
            HRP_CHECK_EQ(d.clsid.back(), '}');
        }
        // ★ 关键：只读模式下**不许**有探测结果（否则说明它偷偷 init 了驱动）
        HRP_CHECK_EQ(d.output_channels, 0L);
        HRP_CHECK_EQ(d.current_rate, 0.0);
        HRP_CHECK_EQ(d.supported_rates.empty(), true);
        HRP_CHECK_EQ(d.output_channel_types.empty(), true);
        // ★ 结构化通道在只读模式下也必须为空（2026-10-29 加）★
        //   channels 要靠 getChannelInfo() 拿，那是 init() 之后才有效的东西 ⇒
    //   只读模式下只要有内容，就说明有人在"只读"路径里偷偷 init 了驱动。
        HRP_CHECK_EQ(d.channels.empty(), true);
        // ★ 模块来源必须在允许集合里（2026-10-29 加，用户实测 MOTU）★
        //   背景：以前只认 InprocServer32，且把字段当成"DLL"；实际还有两种形态：
        //   ① ASIO 键下直接写 dll 值；② 写 drv 值（MOTU 装的是 **.DRV** 包装模块）。
        //   这条判据允许"没有模块路径"（有些驱动注册确实只给 CLSID），但**不许**出现
        //   集合外的来源串 —— 那说明有人又加了识别路径却没登记，sp-list 就可能又漏驱动。
        const std::string& src = d.module_source;
        const bool legal_src = src.empty() || src == "asio-key:dll" ||
                               src == "asio-key:drv" || src == "inprocserver32";
        HRP_CHECK_EQ(legal_src, true);
        // 有路径就必须是绝对路径（相对路径是"读错了值"的经典症状）
        if (!d.dll_path.empty()) {
            const char c1 = d.dll_path.size() > 2 ? d.dll_path[1] : 0;
            const char c2 = d.dll_path.size() > 2 ? d.dll_path[2] : 0;
            const bool absolute = (c1 == ':' && (c2 == '\\' || c2 == '/'));
            HRP_CHECK_EQ(absolute, true);
        }
    }
    // 有错误时必须有内容（空指针语义）
    (void)err;
}

// 注：**没有**在这里做 `probe_capabilities = true` 的判据。
// 实测（2026-10-18）：那条判据会在 sp-tests 里真的 `ASIOInit()` 驱动，
// 后果有两个 —— ① 驱动会把设备采样率改成它自己的值（旧仓库实测：176400 -> 48000）；
// ② 在没有消息泵的环境下会直接访问违规（实测退出码 0xC0000005）。
// 探测能力（驱动名/通道数/缓冲/采样类型）由**过程级**判据覆盖：
//   tools/dev/check-m2.ps1（它真的播放，并且在自报里逐项检查这些字段）。

