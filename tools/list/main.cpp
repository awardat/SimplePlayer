// sp-list —— 设备清单与属性（只读）
//
// 为什么单独成工具：`simpleplayer --list` 只报"渲染端点 + 独占格式 + ASIO 驱动名"，
// 而排障时真正需要的是**输入侧**与**在线 ASIO 属性**（通道数、缓冲、延迟、采样率、DSD 格式）。
// 把它放进一个新工具，而不是把 --list 撑大：
//   · `--list` 是给 GUI/脚本用的**稳定接口**（JSON 结构已被 GUI 依赖），不该随手加字段；
//   · 这个工具可以自由加诊断信息，也不进发布包（只在 build/bin 里给开发用）。
//
// ★ 副作用声明（重要）★
//   · 输入/输出端点的**独占能力探测** = 激活 IAudioClient + 逐个 IsFormatSupported。
//     只读，但会**短暂**创建 client；不打开流、不改设备格式。
//   · ASIO 的 `--asio-probe`（默认开）会 `init()` 驱动并 `getSampleRate()`；
//     实测这**会改变设备的当前采样率**（MUSILAND：176400 → 48000）。
//     所以：只想知道"装了哪些 ASIO 驱动"时用 `--no-asio-probe`（纯读注册表，零副作用）。
//
// 用法：
//   sp-list                       # 全量：输入 + 输出 + ASIO 在线属性
//   sp-list --json                # 机器可读（结构见下方 print_json）
//   sp-list --no-asio-probe       # 只读注册表枚举 ASIO 驱动（不改采样率）
//   sp-list --no-input            # 跳过采集端点
//   sp-list --no-caps             # 跳过独占能力探测（最快、零 COM 副作用）
//   sp-list --volume              # 附带端点音量（只读）

#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <hrp/asio_info.hpp>
#include <hrp/asio_pcm.hpp>
#include <hrp/bounded_call.hpp>
#include <hrp/console.hpp>
#include <hrp/wasapi_pcm.hpp>

namespace {

struct Options {
    bool json = false;
    bool input = true;
    bool caps = true;
    // ★ 默认**开探测**（2026-10-29 用户要求）★ 端口/位深/采样率这些详细信息只有 probe 才有；
    //   而"探测超时会丢整张表"已经用"先只读拿全表 + 再单独 probe 合并"解决了 ⇒ 默认开不再有那个风险。
    //   只想看驱动清单、不想让驱动被 init（会改设备采样率）时用 --no-asio-probe。
    bool asio_probe = true;
    bool volume = false;
    unsigned timeout_ms = 5000;
};

void usage() {
    std::printf(
        "sp-list —— 设备清单与属性（只读）\n"
        "\n"
        "  sp-list [选项]\n"
        "\n"
        "  --json            机器可读输出\n"
        "  --no-input        跳过采集（输入）端点\n"
        "  --no-caps         跳过独占能力探测（最快；不激活 IAudioClient）\n"
        "  --no-asio-probe   只枚举 ASIO 驱动清单，不 init 驱动（**不改设备采样率**），但没有端口细节\n"
        "  --volume          附带端点音量（只读）\n"
        "  --fast            只要设备/驱动名，跳过所有格式探测（最快；无端口细节）\n"
        "  --timeout-ms N    单个设备调用上限（默认 5000；0 = 不设）\n"
        "\n"
        "注意：ASIO 探测会 init() 驱动并读采样率 —— 实测会改变设备当前采样率。\n"
        "      只想知道装了哪些驱动时用 --no-asio-probe。\n");
}

// JSON 字符串转义（只处理必须的那些；设备名里的引号/反斜杠都出现过）
std::string jesc(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (const char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8] = {};
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c) & 0xFFu);
                    o += buf;
                } else {
                    o += c;
                }
                break;
        }
    }
    return o;
}

std::string jstr(const std::string& s) { return "\"" + jesc(s) + "\""; }

const char* flow_label(bool input) { return input ? "采集（输入）" : "渲染（输出）"; }

// ---- ASIO 端口枚举（2026-10-29）----
//
// 背景（用户口径）：多路设备在 **ASIO 里是一个设备**，在 **WASAPI 里每对 IO 是一个端点**。
// 所以要按驱动给的**通道名**把通道聚成"端口组"，用户才能把 ASIO 的端口和 WASAPI 的设备对上。
// 为什么按名字而不是固定 2 路切：驱动给的名字就是 WASAPI 端点名的来源（MOTU：
// `Main Out 1-2` ↔ `MOTU Main Out 1-2`）；固定切 2 路遇到单声道/非成对端口会切错。

// 位深文字：32 容器 + 24 有效这类必须分开说，别只报一个数
std::string depth_text(const hrp::io::asio::SampleTypeInfo& ti) {
    if (ti.container_bits == 0) {
        return std::string("未知类型");
    }
    if (ti.is_dsd) {
        return std::string("DSD 1 位/样本（") + ti.name + "）";
    }
    std::string s;
    if (ti.valid_bits != 0 && ti.valid_bits != ti.container_bits) {
        s = std::to_string(ti.container_bits) + " 容器 / " + std::to_string(ti.valid_bits) +
            " 有效";
    } else {
        s = std::to_string(ti.container_bits) + " 位" + (ti.is_float ? "浮点" : "");
    }
    s += std::string("（") + ti.name + "）";
    return s;
}

// 按"名字相同"数端口组
std::size_t group_count(const hrp::io::asio::DriverReport& d, bool want_input) {
    std::size_t groups = 0;
    std::string last;
    bool have = false;
    for (const auto& ch : d.channels) {
        if (ch.is_input != want_input) {
            continue;
        }
        if (!have || ch.name != last) {
            ++groups;
            last = ch.name;
            have = true;
        }
    }
    return groups;
}

// 忽略大小写的子串（设备名是英文，中文不做大小写）
bool contains_ci(const std::string& haystack, const std::string& needle) {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    auto lower = [](char c) {
        return static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c);
    };
    for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        std::size_t k = 0;
        while (k < needle.size() && lower(haystack[i + k]) == lower(needle[k])) {
            ++k;
        }
        if (k == needle.size()) {
            return true;
        }
    }
    return false;
}

// 打印一个 ASIO 驱动的 IO 端口：按方向分组、给位深、给设备级采样率、给与 WASAPI 的对应
void print_ports(const hrp::io::asio::DriverReport& d,
                 const std::vector<hrp::io::AudioEndpointInfo>& endpoints) {
    if (d.channels.empty()) {
        std::printf("      IO 端口    : （驱动未提供通道信息）\n");
        return;
    }
    // 把合成的通道名收集起来（输出方向，给"与 WASAPI 对应"用）
    std::vector<std::pair<std::string, std::string>> pairs;   // (组名, 未解析端点)
    for (int pass = 0; pass < 2; ++pass) {
        const bool want_input = (pass == 1);
        std::size_t total = 0;
        for (const auto& ch : d.channels) {
            if (ch.is_input == want_input) {
                ++total;
            }
        }
        if (total == 0) {
            std::printf("      %s端口    : （无）\n", want_input ? "输入" : "输出");
            continue;
        }
        std::printf("      %s端口    : %zu 路 → %zu 组（按驱动给的通道名分组；"
                    "WASAPI 里每对是一台设备，ASIO 里只有这一台）\n",
                    want_input ? "输入" : "输出", total, group_count(d, want_input));
        std::size_t ordinal = 0;   // **方向内**的 1 基编号（ASIO 全局号输入从 15 起，容易误解）
        std::size_t i = 0;
        while (i < d.channels.size()) {
            if (d.channels[i].is_input != want_input) {
                ++i;
                continue;
            }
            const std::string name = d.channels[i].name;
            const std::size_t first = ordinal + 1;
            std::size_t j = i;
            std::string first_type;
            bool mixed = false;
            while (j < d.channels.size() && d.channels[j].is_input == want_input &&
                   d.channels[j].name == name) {
                const std::string dt =
                    depth_text(hrp::io::asio::describe_sample_type(d.channels[j].sample_type));
                if (first_type.empty()) {
                    first_type = dt;
                } else if (dt != first_type) {
                    mixed = true;
                }
                ++j;
                ++ordinal;
            }
            const std::size_t last = ordinal;
            const bool disabled =
                (name.empty() || name.find("Bank Disabled") != std::string::npos);
            std::printf("        ch %2zu-%2zu  %-20s %s%s\n", first, last,
                        name.empty() ? "(无名)" : name.c_str(),
                        mixed ? "（各通道类型不同，见下）" : first_type.c_str(),
                        disabled ? "  ← 驱动报告该方向未启用（Bank Disabled）" : "");
            if (mixed) {
                std::size_t k = i;
                std::size_t n = first;
                while (k < j) {
                    std::printf("                      ch %2zu      %s\n", n,
                                depth_text(hrp::io::asio::describe_sample_type(
                                               d.channels[k].sample_type))
                                    .c_str());
                    ++k;
                    ++n;
                }
            }
            if (!want_input && !disabled) {
                pairs.emplace_back(name, std::string());
            }
            i = j;
        }
        if (want_input) {
            bool all_disabled = true;
            for (const auto& ch : d.channels) {
                if (ch.is_input && ch.name.find("Bank Disabled") == std::string::npos) {
                    all_disabled = false;
                }
            }
            if (all_disabled) {
                std::printf("        ↳ 输入通道名全是 Bank Disabled：驱动侧输入 bank 未启用"
                            "（MOTU 的输入要在其驱动面板里打开）。这不是我们没枚举到。\n");
            }
        }
    }
    // ★ 与 WASAPI 端点对照 ★ 名字同源 ⇒ 互为子串即配对；配不上就明说，不硬编序号。
    if (!pairs.empty()) {
        std::printf("      与 WASAPI 对应 :\n");
        for (auto& pr : pairs) {
            bool found = false;
            for (std::size_t e = 0; e < endpoints.size(); ++e) {
                if (contains_ci(endpoints[e].friendly_name, pr.first)) {
                    std::printf("        %-20s → [%zu] %s\n", pr.first.c_str(), e,
                                endpoints[e].friendly_name.c_str());
                    found = true;
                    break;
                }
            }
            if (!found) {
                std::printf("        %-20s → （WASAPI 里没有同名端点）\n", pr.first.c_str());
            }
        }
    }
    // ASIO 的采样率是**设备级**，不是每对端口一个 —— 这点和 WASAPI（每端点各协商）不同
    std::printf("      采样率     : 设备级 %.1f Hz（属于整个设备，不属于单个端口对）\n",
                d.current_rate);
}

int run(const Options& opt) {
    std::string err;

    // ---- 端点枚举 ----
    std::vector<hrp::io::AudioEndpointInfo> outs;
    std::vector<hrp::io::AudioInputEndpointInfo> ins;
    if (!hrp::core::bounded_call(opt.timeout_ms, [&]() {
            outs = hrp::io::enumerate_endpoints(&err);
        })) {
        std::fprintf(stderr, "  枚举渲染端点超时（%u ms）\n", opt.timeout_ms);
        return 1;
    }
    if (opt.input) {
        std::string ierr;
        if (!hrp::core::bounded_call(opt.timeout_ms, [&]() {
                ins = hrp::io::enumerate_input_endpoints(&ierr);
            })) {
            std::fprintf(stderr, "  枚举采集端点超时（%u ms）\n", opt.timeout_ms);
            return 1;
        }
        if (ins.empty() && !ierr.empty()) {
            err = ierr;
        }
    }

    // ---- 独占能力（可选）----
    std::vector<hrp::io::EndpointCapabilities> ocaps(outs.size());
    std::vector<hrp::io::EndpointCapabilities> icaps(ins.size());
    if (opt.caps) {
        for (std::size_t i = 0; i < outs.size(); ++i) {
            hrp::io::EndpointCapabilities c;
            (void)hrp::core::bounded_call(opt.timeout_ms, [&]() {
                c = hrp::io::probe_endpoint_capabilities(outs[i].id);
            });
            ocaps[i] = std::move(c);
        }
        for (std::size_t i = 0; i < ins.size(); ++i) {
            hrp::io::EndpointCapabilities c;
            (void)hrp::core::bounded_call(opt.timeout_ms, [&]() {
                c = hrp::io::probe_input_capabilities(ins[i].id);
            });
            icaps[i] = std::move(c);
        }
    }

    // ---- 端点音量（可选，只读）----
    std::vector<hrp::io::EndpointVolumeInfo> ovol(outs.size());
    std::vector<hrp::io::EndpointVolumeInfo> ivol(ins.size());
    if (opt.volume) {
        for (std::size_t i = 0; i < outs.size(); ++i) {
            (void)hrp::core::bounded_call(opt.timeout_ms, [&]() {
                ovol[i] = hrp::io::query_endpoint_volume(outs[i].id);
            });
        }
        for (std::size_t i = 0; i < ins.size(); ++i) {
            (void)hrp::core::bounded_call(opt.timeout_ms, [&]() {
                ivol[i] = hrp::io::query_endpoint_volume(ins[i].id);
            });
        }
    }

    // ---- ASIO 驱动（在线属性可选）----
    // ★ ASIO：**先只读拿全表**，再（可选）补在线属性 ★
    //   为什么分两步：probe 要对每个驱动 init()，某个驱动慢/卡会拖垮整批调用
    //   （实测 2026-10-29：MOTU 的 .DRV + 5 秒上限 ⇒ 整张表变空 —— 用户看到的就是"驱动没列出"）。
    //   现在即使 probe 失败，清单也一定在；在线属性缺失会**明说**。
    std::vector<hrp::io::asio::DriverReport> asio;
    {
        std::string aerr;
        if (!hrp::core::bounded_call(opt.timeout_ms, [&]() {
                asio = hrp::io::asio::enumerate_drivers(&aerr, false);
            })) {
            std::fprintf(stderr, "  枚举 ASIO 注册表超时（%u ms）\n", opt.timeout_ms);
        }
    }
    std::string asio_probe_note;   // 在线属性为什么缺失（有值就打印）
    if (opt.asio_probe && !asio.empty()) {
        // 探测要对每个驱动 init()，本机实测 5 秒左右 —— 先把话说在前面，别让人以为卡死。
        // --json 时不打这条：脚本里常见 `2>&1`，进度提示会污染 JSON 流
        if (!opt.json) {
        std::fprintf(stderr, "  正在探测 %zu 个 ASIO 驱动的在线属性（可能要几秒）…\n",
                         asio.size());
            std::fflush(stderr);
        }
        std::vector<hrp::io::asio::DriverReport> probed;
        const bool ok = hrp::core::bounded_call(opt.timeout_ms * 4u, [&]() {
            probed = hrp::io::asio::enumerate_drivers(nullptr, true);
        });
        if (!ok) {
            asio_probe_note = "在线属性未取到（探测超时）";
        } else {
            std::size_t merged = 0;
            for (const auto& pd : probed) {
                for (auto& d : asio) {
                    if (d.registry_name == pd.registry_name) {
                        const std::string keep_src = d.module_source;
                        const std::string keep_path = d.dll_path;
                        d = pd;
                        if (d.module_source.empty()) { d.module_source = keep_src; }
                        if (d.dll_path.empty()) { d.dll_path = keep_path; }
                        ++merged;
                        break;
                    }
                }
            }
            if (merged == 0) {
                asio_probe_note = "在线属性未取到（探测未返回任何驱动）";
            }
        }
    }

    if (opt.json) {
        std::printf("{\"inputs\":[");
        for (std::size_t i = 0; i < ins.size(); ++i) {
            const hrp::io::AudioInputEndpointInfo& e = ins[i];
            if (i != 0) {
                std::printf(",");
            }
            std::printf("{\"index\":%zu,\"id\":%s,\"friendly_name\":%s,\"is_default\":%s,"
                        "\"mix\":{\"channels\":%u,\"rate\":%u,\"bits\":%u,\"is_float\":%s}",
                        i, jstr(e.id).c_str(), jstr(e.friendly_name).c_str(),
                        e.is_default ? "true" : "false", e.mix_channels, e.mix_rate, e.mix_bits,
                        e.mix_is_float ? "true" : "false");
            if (opt.caps) {
                std::printf(",\"exclusive_supported\":[");
                const auto& fs = icaps[i].exclusive_supported;
                for (std::size_t k = 0; k < fs.size(); ++k) {
                    const hrp::io::ExclusiveFormat& f = fs[k];
                    if (k != 0) {
                        std::printf(",");
                    }
                    std::printf("{\"rate\":%u,\"channels\":%u,\"bits\":%u,\"valid_bits\":%u,"
                                "\"is_float\":%s}",
                                f.rate, f.channels, f.bits, f.valid_bits,
                                f.is_float ? "true" : "false");
                }
                std::printf("]");
                if (!icaps[i].probed) {
                    std::printf(",\"probe_error\":%s", jstr(icaps[i].error).c_str());
                }
            }
            if (opt.volume && ivol[i].ok) {
                std::printf(",\"volume\":{\"scalar\":%.4f,\"muted\":%s}", ivol[i].scalar,
                            ivol[i].muted ? "true" : "false");
            }
            std::printf("}");
        }
        std::printf("],\"outputs\":[");
        for (std::size_t i = 0; i < outs.size(); ++i) {
            const hrp::io::AudioEndpointInfo& e = outs[i];
            if (i != 0) {
                std::printf(",");
            }
            std::printf("{\"index\":%zu,\"id\":%s,\"friendly_name\":%s,\"is_default\":%s,"
                        "\"mix\":{\"channels\":%u,\"rate\":%u,\"bits\":%u,\"is_float\":%s}",
                        i, jstr(e.id).c_str(), jstr(e.friendly_name).c_str(),
                        e.is_default ? "true" : "false", e.mix_channels, e.mix_rate, e.mix_bits,
                        e.mix_is_float ? "true" : "false");
            if (opt.caps) {
                std::printf(",\"exclusive_supported\":[");
                const auto& fs = ocaps[i].exclusive_supported;
                for (std::size_t k = 0; k < fs.size(); ++k) {
                    const hrp::io::ExclusiveFormat& f = fs[k];
                    if (k != 0) {
                        std::printf(",");
                    }
                    std::printf("{\"rate\":%u,\"channels\":%u,\"bits\":%u,\"valid_bits\":%u,"
                                "\"is_float\":%s}",
                                f.rate, f.channels, f.bits, f.valid_bits,
                                f.is_float ? "true" : "false");
                }
                std::printf("]");
                if (!ocaps[i].probed) {
                    std::printf(",\"probe_error\":%s", jstr(ocaps[i].error).c_str());
                }
                const hrp::io::DsdCarrierSupport dsd = hrp::io::evaluate_dsd_carriers(ocaps[i]);
                std::printf(",\"dsd\":{\"dop64\":%s,\"dop128\":%s,\"native\":%s,\"note\":%s}",
                            dsd.dop64 ? "true" : "false", dsd.dop128 ? "true" : "false",
                            dsd.native ? "true" : "false", jstr(dsd.note).c_str());
            }
            if (opt.volume && ovol[i].ok) {
                std::printf(",\"volume\":{\"scalar\":%.4f,\"muted\":%s}", ovol[i].scalar,
                            ovol[i].muted ? "true" : "false");
            }
            std::printf("}");
        }
        std::printf("],\"asio\":[");
        for (std::size_t i = 0; i < asio.size(); ++i) {
            const hrp::io::asio::DriverReport& d = asio[i];
            if (i != 0) {
                std::printf(",");
            }
            std::printf("{\"index\":%zu,\"registry_name\":%s,\"driver_name\":%s,\"clsid\":%s,"
                        "\"module\":%s,\"module_source\":%s,\"probe_ms\":%ld,\"probed\":%s",
                        i, jstr(d.registry_name).c_str(), jstr(d.driver_name).c_str(),
                        jstr(d.clsid).c_str(), jstr(d.dll_path).c_str(),
                        jstr(d.module_source).c_str(), d.probe_ms,
                        opt.asio_probe ? "true" : "false");
            if (opt.asio_probe) {
                std::printf(",\"asio_version\":%ld,\"driver_version\":%ld,"
                            "\"input_channels\":%ld,\"output_channels\":%ld,"
                            "\"input_latency\":%ld,\"output_latency\":%ld,"
                            "\"min_buffer\":%ld,\"max_buffer\":%ld,\"preferred_buffer\":%ld,"
                            "\"granularity\":%ld,\"current_rate\":%.1f,\"native_dsd\":%s",
                            d.asio_version, d.driver_version, d.input_channels, d.output_channels,
                            d.input_latency, d.output_latency, d.min_buffer, d.max_buffer,
                            d.preferred_buffer, d.granularity, d.current_rate,
                            "null");
                std::printf(",\"supported_rates\":[");
                for (std::size_t k = 0; k < d.supported_rates.size(); ++k) {
                    std::printf("%s%.1f", k == 0 ? "" : ",", d.supported_rates[k]);
                }
                std::printf("],\"output_channel_types\":[");
                for (std::size_t k = 0; k < d.output_channel_types.size(); ++k) {
                    std::printf("%s%s", k == 0 ? "" : ",", jstr(d.output_channel_types[k]).c_str());
                }
                std::printf("]");
                // 结构化通道（2026-10-29）：让脚本能自己分组，不必解析文本
                std::printf(",\"channels\":[");
                for (std::size_t k = 0; k < d.channels.size(); ++k) {
                    const hrp::io::asio::DriverReport::Channel& c = d.channels[k];
                    const hrp::io::asio::SampleTypeInfo ti =
                        hrp::io::asio::describe_sample_type(c.sample_type);
                    if (k != 0) { std::printf(","); }
                    std::printf("{\"index\":%ld,\"input\":%s,\"sample_type\":%ld,"
                                "\"type_name\":%s,\"container_bits\":%u,\"valid_bits\":%u,"
                                "\"is_float\":%s,\"is_dsd\":%s,\"name\":%s}",
                                c.index, c.is_input ? "true" : "false", c.sample_type,
                                jstr(ti.name).c_str(), ti.container_bits, ti.valid_bits,
                                ti.is_float ? "true" : "false", ti.is_dsd ? "true" : "false",
                                jstr(c.name).c_str());
                }
                std::printf("],\"native_dsd_probed\":false");
                if (!d.error.empty()) {
                    std::printf(",\"probe_error\":%s", jstr(d.error).c_str());
                }
            }
            std::printf("}");
        }
        std::printf("]}\n");
        return 0;
    }

    // ---- 文本输出 ----
    if (opt.input) {
    std::printf("===== 采集（输入）端点：%zu 个 =====\n", ins.size());
    if (ins.empty()) {
        std::printf("  未找到活动的采集端点（没插麦克风/线路输入时就是这种情况）\n");
    }
    for (std::size_t i = 0; i < ins.size(); ++i) {
        const hrp::io::AudioInputEndpointInfo& e = ins[i];
        std::printf("  [%zu]%s %s\n", i, e.is_default ? "（默认）" : "",
                    e.friendly_name.empty() ? "(无友好名)" : e.friendly_name.c_str());
        std::printf("      混音格式 : %u ch / %u Hz / %u 位 %s（共享模式；仅供参考）\n",
                    e.mix_channels, e.mix_rate, e.mix_bits, e.mix_is_float ? "float" : "int");
        if (opt.caps) {
            if (!icaps[i].probed) {
                std::printf("      独占支持 : （探测失败：%s）\n", icaps[i].error.c_str());
            } else {
                std::printf("      独占支持 : %s\n",
                            hrp::io::format_exclusive_caps(icaps[i].exclusive_supported).c_str());
            }
        }
        if (opt.volume && ivol[i].ok) {
            std::printf("      端点音量 : %.1f%%%s（只读）\n", ivol[i].scalar * 100.0,
                        ivol[i].muted ? "，已静音" : "");
        }
        std::printf("      端点 ID  : %s\n", e.id.c_str());
    }

    }   // if (opt.input)

    std::printf("\n===== 渲染（输出）端点：%zu 个 =====\n", outs.size());
    for (std::size_t i = 0; i < outs.size(); ++i) {
        const hrp::io::AudioEndpointInfo& e = outs[i];
        std::printf("  [%zu]%s %s\n", i, e.is_default ? "（默认）" : "",
                    e.friendly_name.empty() ? "(无友好名)" : e.friendly_name.c_str());
        std::printf("      混音格式 : %u ch / %u Hz / %u 位 %s（仅供参考；本播放器只做独占）\n",
                    e.mix_channels, e.mix_rate, e.mix_bits, e.mix_is_float ? "float" : "int");
        if (opt.caps) {
            if (!ocaps[i].probed) {
                std::printf("      独占支持 : （探测失败：%s）\n", ocaps[i].error.c_str());
            } else {
                std::printf("      独占支持 : %s\n",
                            hrp::io::format_exclusive_caps(ocaps[i].exclusive_supported).c_str());
                const hrp::io::DsdCarrierSupport dsd = hrp::io::evaluate_dsd_carriers(ocaps[i]);
                std::printf("      DSD 载体 : %s\n", dsd.note.c_str());
            }
        }
        if (opt.volume && ovol[i].ok) {
            std::printf("      端点音量 : %.1f%%%s（只读）\n", ovol[i].scalar * 100.0,
                        ovol[i].muted ? "，已静音" : "");
        }
        std::printf("      端点 ID  : %s\n", e.id.c_str());
    }

    std::printf("\n===== ASIO 驱动：%zu 个%s =====\n", asio.size(),
                opt.asio_probe ? "（在线属性）" : "（只读注册表，未探测）");
    if (asio.empty()) {
        std::printf("  未找到已注册的 ASIO 驱动（装了驱动才会出现）\n");
    }
    for (std::size_t i = 0; i < asio.size(); ++i) {
        const hrp::io::asio::DriverReport& d = asio[i];
        std::printf("  [%zu] %s\n", i, d.registry_name.c_str());
        if (!d.driver_name.empty()) {
            std::printf("      驱动声明名 : %s\n", d.driver_name.c_str());
        }
        if (!d.dll_path.empty()) {
        if (!d.dll_path.empty()) {
            // 标签用"模块"而不是"DLL"：MOTU 注册的是 **.DRV**（2026-10-29 用户指出）。
            const bool is_drv =
                d.dll_path.size() > 4 &&
                (d.dll_path.compare(d.dll_path.size() - 4, 4, ".drv") == 0 ||
                 d.dll_path.compare(d.dll_path.size() - 4, 4, ".DRV") == 0);
            std::printf("      模块       : %s%s（来源 %s）\n", d.dll_path.c_str(),
                        is_drv ? "  ← .drv：驱动包装模块，不是普通 DLL" : "",
                        d.module_source.empty() ? "未知" : d.module_source.c_str());
        } else {
            std::printf("      模块       : （注册表里没有模块路径）\n");
        }
        }
        if (opt.asio_probe) {
            if (!d.error.empty()) {
                std::printf("      探测       : 失败：%s\n", d.error.c_str());
                if (d.probe_ms > 0) {
                    std::printf("      探测耗时   : %ld ms\n", d.probe_ms);
                }
            } else {
                // 驱动上报的是**打包值**：高 16 位 ASIO 版本、低 16 位驱动版本。
                // 有的驱动（本机 MUSILAND）只回 1 ⇒ ASIO 版本读出来是 0，不是我们没读到。
                std::printf("      ASIO 版本  : %ld（驱动版本 %ld；驱动上报的打包值 = %ld）\n",
                            d.asio_version, d.driver_version,
                            (d.asio_version << 16) | (d.driver_version & 0xFFFF));
                if (d.probe_ms > 0) {
                    // 每个驱动单独计时：有的驱动 init 就要几秒，能指出是哪个
                    std::printf("      探测耗时   : %ld ms\n", d.probe_ms);
                }
                std::printf("      通道       : 输入 %ld / 输出 %ld\n", d.input_channels,
                            d.output_channels);
                std::printf("      延迟(样本) : 输入 %ld / 输出 %ld\n", d.input_latency,
                            d.output_latency);
                std::printf("      缓冲(样本) : %ld..%ld（首选 %ld，粒度 %ld）\n", d.min_buffer,
                            d.max_buffer, d.preferred_buffer, d.granularity);
                std::printf("      当前采样率 : %.1f Hz\n", d.current_rate);
                std::printf("      支持采样率 : %s\n",
                            d.supported_rates.empty()
                                ? "(驱动未枚举)"
                                : [&d] {
                                      std::string s;
                                      for (std::size_t k = 0; k < d.supported_rates.size(); ++k) {
                                          if (k != 0) {
                                              s += " / ";
                                          }
                                          s += std::to_string(static_cast<long>(d.supported_rates[k]));
                                      }
                                      return s;
                                  }().c_str());
                // ★ IO 端口 / 位深 / 采样率 / 与 WASAPI 的对应（2026-10-29 用户要求）★
                //   原来的"通道采样类型"整行已删：14 个通道挤一行既读不了，也和下面重复。
                print_ports(d, outs);
                std::printf("      native DSD : 本工具不切换 IO 格式，未判定（播放时由 kAsioSetIoFormat 决定）\n");
            }
        }
    }

    if (opt.asio_probe && !asio.empty()) {
        std::printf("\n  注：ASIO 探测会 init() 驱动并读取采样率 —— 实测**会改变设备当前采样率**。\n"
                    "      只想看驱动清单时用 `sp-list --no-asio-probe`。\n");
    }
    std::printf("\n  注：DSD 载体按 PCM 通路判定（DoP 需 176.4k/24 起）；native DSD 在 WASAPI 无标准容器 ⇒ 只能走 ASIO。\n");
    (void)flow_label;
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    // ★ 必须最先建：把控制台切成 UTF-8（2026-10-28 用户实测：不建就中文乱码）★
    //   只在 stdout 真的是控制台时才改（重定向时不动），退出时自动恢复。
    const hrp::core::ConsoleUtf8 console_utf8;
    Options opt;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](const char* what) -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "  %s 需要一个值\n", what);
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--json") {
            opt.json = true;
        } else if (a == "--no-input") {
            opt.input = false;
        } else if (a == "--fast") {
            // 只要"有哪些设备/驱动"，不要逐个格式探测（实测能从 10 秒降到 1 秒内）
            opt.caps = false;
            opt.asio_probe = false;
        } else if (a == "--no-caps") {
            opt.caps = false;
        } else if (a == "--asio-probe") {
            opt.asio_probe = true;
        } else if (a == "--no-asio-probe") {
            opt.asio_probe = false;
        } else if (a == "--volume") {
            opt.volume = true;
        } else if (a == "--timeout-ms") {
            opt.timeout_ms = static_cast<unsigned>(std::strtoul(next("--timeout-ms").c_str(), nullptr, 10));
        } else if (a == "-h" || a == "--help") {
            usage();
            return 0;
        } else {
            std::fprintf(stderr, "  无法识别的参数：%s\n", a.c_str());
            usage();
            return 2;
        }
    }
    return run(opt);
}








