// 播放报告（键值 + text）—— 从 tools/player/main.cpp 抽出（M5 第 2 片）
//
// 为什么值得独立：**判据全依赖它**。CLI 的 `--report` 输出、check-*.ps1 的断言、
// 每一份实测记录里的数字，都是从这里出去的。它必须是纯数据、可单测、**不许有副作用**。
//
// ★ 形状是**兼容性契约**（改了会让所有既有脚本静默失配，所以有判据钉住）★
//   `text()` 逐行 `key=value\n`；`put_b` 写 **"1"/"0"**（不是 true/false）；
//   `put_d` 默认 3 位小数。
//   JSON 输出**不在这里**：`--list --json` / `--dsf-info --json` 是各自 printf 的
//   （它们的值是**数字**，不是字符串，与这里无关）。别在 Report 上伪造一个 json()。

#pragma once

#include <cstddef>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace hrp::player {

class Report {
  public:
    void put(const std::string& key, const std::string& value) { items.emplace_back(key, value); }
    void put_u(const std::string& key, unsigned long long value) {
        items.emplace_back(key, std::to_string(value));
    }
    void put_i(const std::string& key, long long value) { items.emplace_back(key, std::to_string(value)); }
    void put_b(const std::string& key, bool value) { items.emplace_back(key, value ? "1" : "0"); }
    void put_d(const std::string& key, double value, int prec = 3) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.*f", prec, value);
        items.emplace_back(key, buf);
    }

    [[nodiscard]] std::string text() const {
        std::string s;
        for (const auto& kv : items) {
            s += kv.first;
            s += '=';
            s += kv.second;
            s += '\n';
        }
        return s;
    }

    [[nodiscard]] bool empty() const noexcept { return items.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return items.size(); }
    [[nodiscard]] const std::vector<std::pair<std::string, std::string>>& all() const noexcept {
        return items;
    }

  private:
    std::vector<std::pair<std::string, std::string>> items;
};

}  // namespace hrp::player
