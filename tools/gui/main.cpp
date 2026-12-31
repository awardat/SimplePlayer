// SimplePlayer GUI —— M5（界面 + 播放：WASAPI 与 ASIO 两条路径）
//
// ★ 纪律（AGENTS §1）★：GUI **只是壳** —— 不得含任何音频/DSP 逻辑。
//   本文件只做：Windows 控件、布局、把用户动作变成"命令"（下一片接到引擎）。
//   DSD 变灰、音量步进这些是**界面规则**，不是 DSP；真正的增益在 hrp::dsp::GainStage 里。
//
// 依赖：user32 / gdi32 / comctl32（全是系统 DLL），**没有第三方库**。
//
// 明确不做的：
//   · 不播放（播放键置灰）：引擎抽取（把 tools/player 的取数/协商逻辑变成库）是下一片；
//   · 不读标签：曲目号/专辑/歌曲先用**文件名与目录名**推，列名照最终样子摆好；
//   · 时长未知（要解码才知道）⇒ 显示 "—"。
//   这样做的好处：布局现在就能看、能改，不等着音频链路。

// 全用宽字符 API（项目内部 UTF-8，边界处转宽字符）
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>

// 版本号来自构建系统（与 simpleplayer 的 --version 同源）；直接编译单文件时兜底
#ifndef SP_VERSION_STR
#define SP_VERSION_STR "v0.0"
#endif
// ★ 发布文件夹名（package.ps1 打包时经 -DSP_RELEASE_TAG 传入）；空 = 开发构建，回退 SP_VERSION_STR
#ifndef SP_RELEASE_TAG
#define SP_RELEASE_TAG ""
#endif


#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <thread>
#include <fstream>
#include <iterator>
#include <cwchar>
#include <cwctype>
#include <algorithm>
#include <limits>
#include <unordered_map>
#include <string>
#include <vector>

#include <hrp/asio_info.hpp>
#include <hrp/asio_pcm.hpp>
#include <hrp/gain_stage.hpp>
#include <hrp/dsf_reader.hpp>
#include <hrp/engine.hpp>
#include <hrp/level_meter.hpp>
#include <hrp/media_naming.hpp>
#include <hrp/playlist_scan.hpp>
#include <hrp/player_source.hpp>
#include <hrp/wasapi_sink.hpp>
#include <hrp/state_store.hpp>
#include <hrp/tags.hpp>
#include <hrp/transport.hpp>
#include <hrp/utf8_path.hpp>
#include <hrp/bounded_call.hpp>
#include <hrp/src_stream.hpp>
#include <hrp/src_target.hpp>
#include <hrp/wasapi_pcm.hpp>

#include <shlobj.h>   // SHBrowseForFolderW（打开文件夹）

#include "resource_ids.h"   // IDI_APP_ICON（与 sp-gui.rc 共用，见该文件注释）

namespace {

using hrp::core::utf8_to_wide;

constexpr int ID_COMBO_DEV = 1001;
// ★ 端口下拉（2026-10-29）★ 用独立 ID：万一与设备下拉撞号，WM_COMMAND 会认错控件
constexpr int ID_COMBO_PORT = 1099;
constexpr int ID_BTN_PREV = 1002;
constexpr int ID_BTN_PLAY = 1003;
constexpr int ID_BTN_STOP = 1004;
constexpr int ID_BTN_NEXT = 1005;
constexpr int ID_BTN_RESCAN = 1006;
constexpr int ID_COMBO_SRC = 1012;
constexpr int ID_BTN_PAUSE = 1013;
constexpr int ID_COMBO_BITS = 1014;
constexpr int ID_BTN_CLEAR = 1015;   // 清空播放列表
constexpr int ID_BTN_OPEN = 1016;    // 打开文件夹（加入播放列表）
constexpr int ID_VOL = 1007;
constexpr int ID_LIST = 1008;
constexpr int ID_INFO_TRACK = 1009;
constexpr int ID_INFO_PLAY = 1010;
constexpr int ID_STATUS = 1011;

// 一行的曲目（标签读不到时回退文件名）
struct Track {
    std::wstring path;
    std::wstring playlist_no;   // 列表里的排序号
    std::wstring track_no;      // 标签里的曲目号（未知就给 "—"）
    std::wstring duration;      // 时长（未知给 "—"）
    std::wstring album;
    std::wstring title;
    std::wstring artist;
    bool is_dsd = false;        // .dsf ⇒ 音量要变灰
    // 源格式（未播放时信息面板也要显示它；0 = 未知）
    unsigned sample_rate = 0;
    unsigned bits = 0;
};

struct DeviceEntry {
    std::wstring label;      // 下拉里显示的文字
    std::wstring id;         // WASAPI 端点 id；ASIO 用注册表名
    bool asio = false;
};

// ---------- 播放：所有权集中在一个对象里 ----------
struct Playback {
    std::unique_ptr<hrp::player::Source> src;
    std::unique_ptr<hrp::player::WasapiSink> sink;
    std::unique_ptr<hrp::player::Engine> eng;
    std::thread worker;
    std::atomic<bool> stop{false};
    std::atomic<bool> damaged{false};   // 曲末发现"少读了帧" ⇒ 可能损坏（审核 C4）
    std::atomic<bool> pause{false};
    std::atomic<bool> done{false};
    std::atomic<std::uint64_t> written{0};
    // ★ 切曲后的"零帧"看门狗（2026-10-27）★ 复用/重开之后若一直是 0 帧，
    //   说明这条路没把数据送出去（用户实测到过：状态"播放中 | 已送出 0 帧"）。
    //   这里只做**兜底**：超时就退回"重开设备"，并把情况说出来，而不是永远卡住。
    std::atomic<unsigned long long> switch_ms{0};   // 本次起播的时刻（steady_clock ms）
    // （重试计数放 App 里，因为 pb 会在重开时被销毁）
    std::atomic<std::uint64_t> idle{0};
    // ASIO 流健康度（由 play_pcm 的 on_progress 写入，信息面板读）
    std::atomic<unsigned long long> asio_callbacks{0};
    std::atomic<unsigned long long> asio_underruns{0};
    int bits_mode = 0;   // 起播时的位深档位（含 10024 = 24-in-32）
    std::atomic<std::uint64_t> pos{0};
    std::atomic<unsigned> rate{0};
    // 源格式 → 实际输出格式（行 2 要显示 "16 / 44.1k -> 16 / 176.4k" 这类）
    unsigned src_bits = 0;
    unsigned src_rate = 0;
    unsigned out_bits = 0;
    unsigned out_valid_bits = 0;   // 有效位（0 = 与容器相同）；界面要自报它，见 §2 不变量 3
    unsigned out_rate = 0;
    double total_seconds = 0.0;      // 曲目总时长（秒；0 = 未知）
    std::atomic<double> pos_seconds{0.0};   // 已播秒数
    // ASIO 模式（设备自己驱动，与 WASAPI 的 tick 驱动并存）
    bool use_asio = false;
    // ★ 输出端口（2026-10-29）★ 多路 ASIO 设备里选哪一对；0 = 原路线（通道 1-2）
    long first_output_channel = 0;
    std::wstring port_name;   // 自报用（界面/状态栏显示）
    std::string driver;
    hrp::dsp::GainStage gain;
    std::wstring src_note;    // SRC 自报（如 8× / uto：8×）
    // ---- 无缝播放记账（2026-10-26）----
    int current_index = -1;               // 这一"段连续流"的起点曲目
    // ASIO PCM 那条路没有 Engine，所以 SRC 流放在这里（WASAPI 走 Engine 内部那份）
    std::unique_ptr<hrp::dsp::SrcStream> src_stream;
    // 电平（只读测量）：WASAPI 走 Engine 里那份，ASIO PCM 用它（在 fill 里测）。
    // DSD 两种载体都不测 —— DoP 字/DSD 字节不是音频样值，测出来没有意义。
    hrp::dsp::LevelMeter meter;
    // native DSD（ASIO 类型 33）：字节流，不是 double 样值
    std::unique_ptr<hrp::io::DsfReader> dsf;
    std::mutex dsf_mu;                 // dsf 指针的互斥（pull 线程 vs 界面线程）
    // ★ native DSD 的无缝拼接（2026-10-27）★
    //   ASIO 的 DSD 流是"字节流"，拼接就是在 pull 里接着读下一个文件 —— 设备不重开、
    //   流不断。前提是两首的 DSD 率与声道数一致（否则必须重开设备）。
    bool native_dsd = false;
    std::mutex info_mu;
    std::wstring info;                 // 最近一次自报/错误（供状态栏显示）

    ~Playback() {
        stop.store(true);
        if (worker.joinable()) { worker.join(); }
    }
};

struct App {
    HWND hwnd = nullptr;
    HWND combo = nullptr;
    // ★ 端口下拉（2026-10-29 用户要求）★ 只在设备是 ASIO 时有效；
    //   选了 ASIO 设备后异步探测它的输出端口，默认选第一个。
    HWND combo_port = nullptr;
    HWND label_port = nullptr;
    std::vector<std::wstring> port_labels;   // 下拉里的文字
    std::vector<long> port_first_channel;    // 与上一行一一对应（起始硬件通道）
    std::string port_driver;                 // 这批端口属于哪个 ASIO 驱动（空 = 尚未探测）
    std::atomic<bool> port_probing{false};
    std::atomic<bool> port_ready{false};
    HWND btn_prev = nullptr;
    HWND btn_play = nullptr;
    HWND btn_stop = nullptr;
    HWND btn_pause = nullptr;
    HWND btn_next = nullptr;
    HWND btn_rescan = nullptr;
    HWND btn_clear = nullptr;    // 清空播放列表（扫把）
    HWND btn_open = nullptr;     // 打开文件夹
    HWND bits = nullptr;
    HWND label_bits = nullptr;
    HWND src = nullptr;
    HWND label_src = nullptr;
    HWND vol = nullptr;
    HWND info_track = nullptr;
    HWND info_play = nullptr;
    HWND list = nullptr;
    HWND label_out = nullptr;
    HWND label_play = nullptr;
    HWND status = nullptr;
    HWND status_vol = nullptr;
    HFONT font = nullptr;
    HFONT font_big = nullptr;
    HFONT font_mono = nullptr;

    std::vector<DeviceEntry> devices;
    std::vector<Track> tracks;
    int sel = -1;            // 当前选中行
    double gain_db = 0.0;    // 界面音量（-60…+6 dB）
    int src_tier = 0;
    int bits_mode = 0;          // 0=旁通（按源位深，默认）/ 1=auto(32→24→16) / 16 / 24 / 32
    bool dsd_now = false;    // 当前曲目是 DSD ⇒ 音量变灰
    // 播放状态：**交给 hrp::player::Transport**（语义只有一份，GUI 不自己实现）
    //   Playing ⇒ ▶ 显示按下；Paused ⇒ ▶ 与 ❚❚ **都**显示按下；从 Paused 按 ▶ 或 ❚❚ 都恢复。
    hrp::player::Transport transport;

    // ★ 播放的全部所有权集中在一个 Playback 里 ★
    //   停止时把整个对象**移交**给后台线程释放（这台驱动释放要 ≈4 s，见计划 §10.20），
    //   界面立刻可用；释放期间播放键锁定并显示倒计时。
    std::unique_ptr<Playback> pb;
    std::shared_ptr<std::atomic<bool>> released = std::make_shared<std::atomic<bool>>(true);
    // 零帧看门狗的重试记账：同一曲目最多自动重开一次（pb 会重建，所以放这里）
    int zero_retry_index = -1;
    int zero_retry_count = 0;
    bool releasing = false;
    int pending_index = -1;          // 释放完成后要起播的曲目（切曲排队）
    std::wstring now_playing; // 当前曲目的标题（播放信息行用）
    std::wstring status_text;
};

App g;

// ---------- 配色与区域（用户口径 2026-10-22：播放列表以外全部浅灰底，区域之间用细线框）----------
// 为什么 240：按钮面子（COLOR_BTNFACE）与 STATIC 的默认底**本来**就是 240 —— 这样面板底、
// 按钮底、标签底三者天然同色，只需要把**窗口底**也刷成 240，再加 1 px 细线框即可；
// 若取别的值（例如 243），按钮会像"贴"在面板上的浅色补丁。
constexpr COLORREF kPanelBg = RGB(240, 240, 240);
constexpr COLORREF kPanelLine = RGB(186, 186, 186);
// 格子内边距：子控件缩进 pad px，这 pad px 的灰就是"面板里的留白"，最外 1 px 给线框。
//   实测（2026-10-22）：pad=1 时字紧贴线框，看着像没画完的框；3 px 才像"面板"。
constexpr int kPanelPad = 3;
HBRUSH panel_brush() {
    static HBRUSH b = ::CreateSolidBrush(kPanelBg);
    return b;
}
HBRUSH panel_line_brush() {
    static HBRUSH b = ::CreateSolidBrush(kPanelLine);
    return b;
}
// 每个"非播放列表"区域的**格子**（不含 1 px 边框）；子控件放在格子里缩进 1 px，边框才看得见。
struct Regions {
    RECT toolbar{};
    RECT track{};
    RECT play{};
    RECT vol{};
    RECT status{};
};
Regions g_regions;

// 前向声明（on_space_key 等交互函数定义在前，界面刷新/列表函数在后）
void update_info_panels();

// ★ 运行日志（2026-11-04 用户要求）★
//   目的：出问题（无声 / 卡住 / 崩溃前）时能回传**事实**，而不是靠回忆现象。
//   写到 exe 旁边的 `sp-gui.log`（追加；超过 1 MB 时轮换为 .1）。
//   记录：每次起播的参数、play_pcm 的每条 [步骤]、结束时的计数与失败原因、用户停止、看门狗触发。
//   多线程（UI + worker）都会写 ⇒ 内部加锁。
void log_line(const std::wstring& text);
void log_line_utf8(const std::string& text);
void timer_playing();   // 播放中：40 ms
void timer_waiting();   // 等待/释放中：250 ms
void refresh_list();
std::wstring album_cell_text(const std::wstring& album);
void add_track(const std::wstring& path);
void state_save();
void state_load();
struct Playback;
bool start_track(int index, std::wstring* why);
void stop_playback();
void worker_loop(Playback* p);
void worker_asio(Playback* p);
void worker_dsd_native(Playback* p);

// ---------- 小工具 ----------
// 单调毫秒（看门狗用；不受系统时间调整影响）
unsigned long long now_ms_steady() {
    return static_cast<unsigned long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}
std::wstring num_w(double v, int decimals) {
    wchar_t buf[64] = {};
    std::swprintf(buf, 64, L"%.*f", decimals, v);
    return buf;
}

// 秒 → mm:ss（负值/未知给 --:--）
std::wstring mmss(double secs) {
    if (secs < 0.0) { return L"--:--"; }
    const int total = static_cast<int>(secs + 0.5);
    wchar_t buf[32] = {};
    std::swprintf(buf, 32, L"%d:%02d", total / 60, total % 60);
    return buf;
}

// 当前选中的输出端口文字（没探测到/没选 = 空）。信息面板与状态栏共用。
std::wstring current_port_text() {
    if (!g.port_ready.load()) { return {}; }
    const int sel = static_cast<int>(SendMessageW(g.combo_port, CB_GETCURSEL, 0, 0));
    if (sel < 0 || sel >= static_cast<int>(g.port_labels.size())) { return {}; }
    return g.port_labels[static_cast<std::size_t>(sel)];
}

// 当前输出方式（用户口径：**界面上不提供 native/DoP 选择** —— 由设备类型决定）
std::wstring output_mode_text(bool is_dsd) {
    const int di = static_cast<int>(SendMessageW(g.combo, CB_GETCURSEL, 0, 0));
    const bool asio = (di >= 0 && di < static_cast<int>(g.devices.size()) &&
                       g.devices[static_cast<std::size_t>(di)].asio);
    if (!is_dsd) {
        if (!asio) { return L"WASAPI 独占"; }
        // 带上选中的输出端口（2026-10-29）：多路设备里"用哪一对"必须看得见，
        // 否则用户只能靠听感猜自己选的是哪一组。
        const std::wstring port = current_port_text();
        return port.empty() ? L"ASIO" : (L"ASIO · " + port);
    }
    // DSD：**不提供选择**，按设备类型自动决定
    if (!asio) { return L"WASAPI 独占 / DoP"; }
    {
        const std::wstring port = current_port_text();
        return port.empty() ? L"ASIO / DSD native" : (L"ASIO / DSD native · " + port);
    }
}

// ★ SRC 目标率（用户口径 2026-10-23：GUI 里 8×/auto 必须真的生效）★
//   以前界面只把档位存进 cfg 就完事 —— 引擎里根本没有 SRC 级，所以"选了没反应"。
//   这里把档位翻成**目标率**：显式档 = 源率 × N；auto = 按设备能力取最高（同 CLI 的口径）。
struct SrcChoice {
    bool on = false;        // 真的要升频（目标率 != 源率）
    unsigned rate = 0;      // 目标率
    unsigned tier = 0;      // 0=off 1=2x 2=4x 3=8x 4=16x 5=auto
    std::wstring note;      // 自报（"8× → 352.8k" / "auto：设备只到 176.4k"）
};

SrcChoice choose_src_for(const DeviceEntry& d, unsigned src_rate) {
    SrcChoice c;
    c.tier = static_cast<unsigned>(g.src_tier < 0 ? 0 : g.src_tier);
    if (c.tier == 0 || src_rate == 0) { return c; }
    const unsigned mult[4] = {2, 4, 8, 16};
    if (c.tier >= 1 && c.tier <= 4) {
        c.rate = src_rate * mult[c.tier - 1];
        c.on = true;
        c.note = num_w(static_cast<double>(mult[c.tier - 1]), 0) + L"× → " +
                 num_w(static_cast<double>(c.rate) / 1000.0, 1) + L"k";
        return c;
    }
    // auto：WASAPI 走能力枚举；ASIO 走 canSampleRate 逐档探测（同 CLI §9.2）
    if (!d.asio) {
        hrp::io::EndpointCapabilities caps;
        const bool ok = hrp::core::bounded_call(5000, [&]() {
            caps = hrp::io::probe_endpoint_capabilities(hrp::core::wide_to_utf8(d.id.c_str()));
        });
        if (!ok || !caps.probed) {
            c.note = L"auto：端点能力探测失败，按直通播";
            return c;
        }
        const hrp::io::SrcTarget tgt = hrp::io::choose_src_target(
            caps.exclusive_supported, src_rate, hrp::io::SrcTier::Auto);
        if (!tgt.ok) {
            c.note = L"auto 失败：" + utf8_to_wide(tgt.error);
            return c;
        }
        if (tgt.rate == src_rate) {
            c.note = L"auto：设备没有更高的整数倍 ⇒ 直通";
            return c;
        }
        c.on = true;
        c.rate = tgt.rate;
        c.note = L"auto：" + num_w(static_cast<double>(c.rate) / static_cast<double>(src_rate), 0) + L"×";
        return c;
    }
    std::vector<double> rates;
    std::string perr;
    if (!hrp::io::asio::probe_driver_rates(hrp::core::wide_to_utf8(d.id.c_str()), &rates, &perr)) {
        c.note = L"auto 失败：" + utf8_to_wide(perr);
        return c;
    }
    for (int i = 3; i >= 0; --i) {
        const double want = static_cast<double>(src_rate) * static_cast<double>(mult[i]);
        bool hit = false;
        for (const double r : rates) {
            if (r == want) { hit = true; break; }
        }
        if (hit) {
            c.on = true;
            c.rate = static_cast<unsigned>(want);
            c.note = L"auto → " + num_w(want / 1000.0, 1) + L"k（" +
                     num_w(static_cast<double>(mult[i]), 0) + L"×）";
            return c;
        }
    }
    c.note = L"auto：驱动不接受任何整数倍 ⇒ 直通";
    return c;
}
void set_status(const std::wstring& s) {
    g.status_text = s;
    if (g.status != nullptr) { SetWindowTextW(g.status, s.c_str()); }
}

void set_status_vol() {
    if (g.status_vol == nullptr) { return; }
    std::wstring s = num_w(g.gain_db, 1) + L" dB";
    if (g.gain_db == 0.0) { s += L" 旁通"; }
    if (g.dsd_now) { s = L"—"; }
    SetWindowTextW(g.status_vol, s.c_str());
}

// 文件名（去扩展名）
std::wstring stem(const std::wstring& path) {
    const std::size_t slash = path.find_last_of(L"\\/");
    std::wstring name = (slash == std::wstring::npos) ? path : path.substr(slash + 1);
    const std::size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) { name = name.substr(0, dot); }
    return name;
}

// 目录名兜底已移到库（hrp::core::naming::album_from_path，见 media_naming.hpp）：
// 里面的 cd1/disc2 拼接规则由 tests/test_media_naming.cpp 咬住，GUI 只负责用。

bool ends_with_dsf(const std::wstring& path) {
    if (path.size() < 4) { return false; }
    std::wstring tail = path.substr(path.size() - 4);
    for (wchar_t& c : tail) { c = static_cast<wchar_t>(::towlower(c)); }
    return tail == L".dsf";
}

// 文件名开头的数字 ⇒ 曲目号（仅在没有标签时兜底）
std::wstring leading_number(const std::wstring& s) {
    std::size_t i = 0;
    while (i < s.size() && s[i] == L' ') { ++i; }
    std::wstring out;
    while (i < s.size() && s[i] >= L'0' && s[i] <= L'9') { out.push_back(s[i]); ++i; }
    return out.empty() ? std::wstring(L"—") : out;
}

// 让按钮显示"按下"（标准按钮用 BM_SETSTATE，按住样子）
void set_pressed(HWND h, bool on) {
    if (h == nullptr) { return; }
    // push-like 复选按钮：BST_CHECKED 就是"按下"的样子（比 BM_SETSTATE 在主题下明显得多）
    SendMessageW(h, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
    InvalidateRect(h, nullptr, TRUE);
}

// ★ ASIO / native DSD 没有"引擎里的 Transport"可抄 ⇒ 由播放对象的实际状态反推 ★
//   2026-10-23 用户实测：WASAPI 修好了、**ASIO 还是老样子**（▶ 不按下、■ 灰的、停不了）。
//   根因就是 start_track 的 ASIO 两个分支从来没写过 g.transport —— 界面一直以为在 Idle。
//   这里只镜像"播放/暂停"两态；曲终与停止仍由 done/stop_playback 那条路处理。
void sync_transport_from_playback() {
    if (!g.pb || !(g.pb->use_asio || g.pb->native_dsd)) { return; }
    std::string err;
    if (g.pb->pause.load()) {
        if (g.transport.playing()) { g.transport.pause(&err); }
    } else if (!g.transport.playing()) {
        g.transport.set_loaded(true);
        g.transport.play(&err);
    }
}

// 只刷新两个键的样子（不动状态栏）：定时器在 ASIO/DSD 分支里用 ——
// 那些分支自己写状态栏（含"已送出 N 帧"），不能被"播放中"盖掉。
void refresh_transport_buttons() {
    sync_transport_from_playback();
    const bool playing = g.transport.playing();
    const bool paused = g.transport.paused();
    set_pressed(g.btn_play, playing || paused);
    set_pressed(g.btn_pause, paused);
    const bool active = (playing || paused);
    EnableWindow(g.btn_play, g.releasing ? FALSE : TRUE);
    EnableWindow(g.btn_pause, active);
    EnableWindow(g.btn_stop, active);
}

// 播放状态 → 两个键的按下样子 + 状态栏
void refresh_transport_ui() {
    refresh_transport_buttons();
    const bool playing = g.transport.playing();
    if (g.transport.idle()) {
        set_status(g.releasing ? L"释放设备中…" : L"停止");
    } else if (playing) {
        set_status(L"播放中");
    } else {
        set_status(L"已暂停");
    }
}

// ★ 空格：未播放 ⇒ 开始；播放中 ⇒ 暂停；暂停 ⇒ 恢复（用户口径 2026-10-21）★
void on_space_key(HWND hwnd) {
    (void)hwnd;
    if (g.sel < 0) {
        // 列表为空/没选中：如果列表里有曲目，选第 1 首再播
        if (!g.tracks.empty()) {
            g.sel = 0;
            ListView_SetItemState(g.list, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            g.transport.set_loaded(true);
            update_info_panels();
        } else {
            set_status(L"播放列表是空的");
            return;
        }
    }
    if (g.releasing) { set_status(L"释放设备中…"); return; }
    if (g.pb) {
        g.pb->pause.store(!g.pb->pause.load());
        refresh_transport_ui();
        return;
    }
    std::wstring why;
    if (!start_track(g.sel, &why)) { set_status(L"无法播放：" + why); return; }
    g.transport.set_loaded(true);
    timer_playing();
    refresh_transport_ui();
}

// ---------- 设备列表 ----------
void rescan_devices() {
    g.devices.clear();
    std::string err;
    for (const auto& ep : hrp::io::enumerate_endpoints(&err)) {
        DeviceEntry d;
        d.label = utf8_to_wide(ep.friendly_name) + L"  [WASAPI 独占]";
        d.id = utf8_to_wide(ep.id);
        d.asio = false;
        g.devices.push_back(d);
    }
    std::string aerr;
    for (const auto& drv : hrp::io::asio::enumerate_drivers(&aerr, false)) {
        DeviceEntry d;
        // 注意：这里 enumerate_drivers(..., false) **不探测**，output_channels 一定是 0
        // ⇒ 不能据此说"无输出"（那是把"没查"说成"没有"）。
        d.label = utf8_to_wide(drv.registry_name) + L"  [ASIO]";
        d.id = utf8_to_wide(drv.registry_name);
        d.asio = true;
        g.devices.push_back(d);
    }
    SendMessageW(g.combo, CB_RESETCONTENT, 0, 0);
    for (const auto& d : g.devices) {
        SendMessageW(g.combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(d.label.c_str()));
    }
    if (!g.devices.empty()) { SendMessageW(g.combo, CB_SETCURSEL, 0, 0); }
    set_status(L"设备 " + std::to_wstring(g.devices.size()) + L" 个 | 就绪");
}

// ---------- 输出端口（仅 ASIO，2026-10-29）----------
//
// 后台探测选中的 ASIO 驱动有哪些输出端口。**必须异步**：init() 一个 ASIO 驱动
// 实测要几百毫秒到几秒（MOTU 217–235 ms、有的驱动更久），放在 UI 线程里会卡窗口。
// 探测结果按 **驱动名** 记账（port_driver）：切换设备时旧结果立刻作废，不会张冠李戴。
void start_port_probe(const std::string& driver) {
    if (g.port_probing.load()) { return; }   // 已有一轮在跑，别叠
    g.port_probing.store(true);
    g.port_ready.store(false);
    g.port_driver = driver;
    std::thread([driver]() {
        // 临时诊断：延迟 3 秒再 init 驱动 —— 试探"是不是启动时端点刚被激活、设备还没放"
        std::this_thread::sleep_for(std::chrono::milliseconds(3000));
        std::vector<hrp::io::asio::AsioPortGroup> groups;
        std::string err;
        // 临时诊断：先只读注册表（很快），再 init 驱动 —— 分段看卡在哪
        {
            std::string rerr;
            const auto quick = hrp::io::asio::enumerate_drivers(&rerr, false);
        }
        const auto reports = hrp::io::asio::enumerate_drivers(&err, true);
        for (const auto& r : reports) {
            if (r.registry_name == driver) {
                if (!r.error.empty()) { err = r.error; }
                groups = hrp::io::asio::output_port_groups(r);
                break;
            }
        }
        // 回到 UI 线程再碰控件：跨线程直接 SendMessage 会等对端，卡住的是自己
        auto* payload = new std::vector<hrp::io::asio::AsioPortGroup>(std::move(groups));
        ::PostMessageW(g.hwnd, WM_APP + 41, reinterpret_cast<WPARAM>(payload), 0);
    }).detach();
}

// UI 线程：把探测结果填进下拉，默认选第一个
void apply_port_probe(std::vector<hrp::io::asio::AsioPortGroup>* groups) {
    std::vector<hrp::io::asio::AsioPortGroup> list;
    if (groups != nullptr) { list = std::move(*groups); delete groups; }
    g.port_labels.clear();
    g.port_first_channel.clear();
    SendMessageW(g.combo_port, CB_RESETCONTENT, 0, 0);
    for (const auto& gr : list) {
        std::wstring text = utf8_to_wide(gr.name.empty() ? "(无名)" : gr.name);
        text += L"  (ch " + std::to_wstring(gr.first_channel + 1) + L"-" +
                std::to_wstring(gr.first_channel + gr.channels) + L")";
        g.port_labels.push_back(text);
        g.port_first_channel.push_back(gr.first_channel);
        SendMessageW(g.combo_port, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
    }
    g.port_probing.store(false);
    g.port_ready.store(true);
    if (!g.port_labels.empty()) {
        SendMessageW(g.combo_port, CB_SETCURSEL, 0, 0);   // 默认：探测到的第一个输出端口
        EnableWindow(g.combo_port, TRUE);
        set_status(L"端口 " + std::to_wstring(g.port_labels.size()) + L" 个（已选第一个）");
    } else {
        EnableWindow(g.combo_port, FALSE);
        set_status(L"该 ASIO 驱动没有报出输出端口");
    }
    refresh_transport_ui();
    // ★ 端口名要立刻反映到信息面板的"输出"那一行（2026-10-29）★
    //   不加这一句就是"下拉里有端口、面板还写 ASIO"—— 用户在两个地方看到不同的说法。
    update_info_panels();
}

// 当前选中的端口（下拉里那一项）→ 起始硬件通道
long selected_first_output_channel() {
    if (!g.port_ready.load()) { return 0; }
    const int sel = static_cast<int>(SendMessageW(g.combo_port, CB_GETCURSEL, 0, 0));
    if (sel < 0 || sel >= static_cast<int>(g.port_first_channel.size())) { return 0; }
    return g.port_first_channel[static_cast<std::size_t>(sel)];
}

// 设备下拉变了：ASIO ⇒ 触发探测并启用下拉；非 ASIO ⇒ 清空并禁用
void on_device_changed() {
    const int di = static_cast<int>(SendMessageW(g.combo, CB_GETCURSEL, 0, 0));
    if (di < 0 || di >= static_cast<int>(g.devices.size())) { return; }
    const DeviceEntry& d = g.devices[static_cast<std::size_t>(di)];
    if (!d.asio) {
        g.port_labels.clear();
        g.port_first_channel.clear();
        g.port_driver.clear();
        g.port_ready.store(false);
        SendMessageW(g.combo_port, CB_RESETCONTENT, 0, 0);
        SendMessageW(g.combo_port, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"（仅 ASIO）"));
        SendMessageW(g.combo_port, CB_SETCURSEL, 0, 0);
        EnableWindow(g.combo_port, FALSE);
        return;
    }
    const std::string driver = hrp::core::wide_to_utf8(d.id.c_str());
    if (g.port_driver == driver && g.port_ready.load()) { return; }   // 已经是这个驱动，不重复探测
    SendMessageW(g.combo_port, CB_RESETCONTENT, 0, 0);
    SendMessageW(g.combo_port, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"探测中…"));
    SendMessageW(g.combo_port, CB_SETCURSEL, 0, 0);
    EnableWindow(g.combo_port, FALSE);
    start_port_probe(driver);
}

// ---------- 播放列表 ----------
void add_track(const std::wstring& path) {
    Track t;
    t.path = path;
    t.playlist_no = std::to_wstring(g.tracks.size() + 1);
    const std::wstring name = stem(path);
    t.is_dsd = ends_with_dsf(path);

    // ★ 先读标签，读不到再回退到文件名/目录名 ★（标签坏了不该让曲目进不了列表）
    hrp::player::Tags tags;
    const bool has_tags = hrp::player::read_tags(hrp::core::wide_to_utf8(path.c_str()), &tags);

    t.title = tags.title.empty() ? name : utf8_to_wide(tags.title);
    t.artist = tags.artist.empty() ? std::wstring(L"—") : utf8_to_wide(tags.artist);
    // 专辑兜底：所在文件夹；若那是 cd1/disc2 这类**分盘目录**，拼上上一级文件夹名
    // （规则与用例在 src/core/include/hrp/media_naming.hpp，见 tests/test_media_naming.cpp）
    if (tags.album.empty()) {
        std::wstring album = hrp::core::naming::album_from_path(path);
        t.album = album.empty() ? std::wstring(L"—") : album;
    } else {
        t.album = utf8_to_wide(tags.album);
    }
    t.track_no = tags.track_no.empty() ? leading_number(name) : utf8_to_wide(tags.track_no);
    t.sample_rate = tags.sample_rate;
    t.bits = tags.bits;
    if (tags.seconds > 0.0) {
        const int total = static_cast<int>(tags.seconds + 0.5);
        wchar_t buf[32] = {};
        std::swprintf(buf, 32, L"%d:%02d", total / 60, total % 60);
        t.duration = buf;
    } else {
        t.duration = L"—";
    }
    (void)has_tags;
    g.tracks.push_back(t);
}

// ★ 按曲目号**数值**排序（2026-11-12 用户实测）★
//   现象：文件名是 `1 - x.flac`、`10 - x.flac`、`2 - x.flac`（**没有前导零**）时，
//   列表按文件名枚举顺序添加 ⇒ 字典序 `1, 10, 2, 3…`，第 10 首跑到第 2 位。
//   （有前导零 `01/02/10` 时字典序恰好等于数值序，所以这个 bug 只在没前导零的专辑上暴露。）
//   规则：曲目号能解析成数字 ⇒ 按数字升序；解析不出来（"—"、非数字）⇒ 排最后，且互相保持原序。
//   ★ 只在**没有在播放**时排序 ★ —— 排序会打乱索引，而 g.sel / current_index / pending_index 都是索引。
void sort_tracks_by_number() {
    if (g.pb || g.releasing) { return; }
    auto num_key = [](const Track& t) -> long long {
        if (t.track_no.empty()) { return std::numeric_limits<long long>::max(); }
        const wchar_t* s = t.track_no.c_str();
        wchar_t* end = nullptr;
        const long long v = std::wcstoll(s, &end, 10);
        if (end == s) { return std::numeric_limits<long long>::max(); }   // 非数字
        return v;
    };
    auto dir_of = [](const std::wstring& path) -> std::wstring {
        const std::size_t slash = path.find_last_of(L"\\/");
        return (slash == std::wstring::npos) ? std::wstring() : path.substr(0, slash);
    };
    // ★ 先按**目录**分组、目录内再按曲目号数值（2026-12-15 用户实测）★
    //   截图里出现 `1, 1, 2, 2, 3, 3…` —— 两张碟（cd1/cd2）的曲目号各自从 1 开始，
    //   上一版"全局按曲目号排序"把它们交错在一起了。
    //   口径：**目录保持加载顺序**（cd1 在前、cd2 在后…），目录内按曲目号数值升序。
    //   目录顺序 = 当前 `g.tracks` 里**首次出现**的先后（那正是加载顺序）。
    std::unordered_map<std::wstring, std::size_t> dir_order;
    {
        std::size_t next = 0;
        for (const Track& t : g.tracks) {
            const std::wstring d = dir_of(t.path);
            if (dir_order.find(d) == dir_order.end()) { dir_order[d] = next++; }
        }
    }
    std::stable_sort(g.tracks.begin(), g.tracks.end(), [&](const Track& a, const Track& b) {
        const std::size_t da = dir_order[dir_of(a.path)];
        const std::size_t db = dir_order[dir_of(b.path)];
        if (da != db) { return da < db; }
        return num_key(a) < num_key(b);
    });
    for (std::size_t i = 0; i < g.tracks.size(); ++i) {
        g.tracks[i].playlist_no = std::to_wstring(i + 1);
    }
}

void refresh_list() {
    ListView_DeleteAllItems(g.list);
    for (std::size_t i = 0; i < g.tracks.size(); ++i) {
        const Track& t = g.tracks[i];
        LVITEMW it{};
        it.mask = LVIF_TEXT;
        it.iItem = static_cast<int>(i);
        it.iSubItem = 0;
        it.pszText = const_cast<wchar_t*>(t.playlist_no.c_str());
        const int row = static_cast<int>(SendMessageW(g.list, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&it)));
        const std::wstring album_cell = album_cell_text(t.album);
        const wchar_t* cells[5] = {t.track_no.c_str(), t.duration.c_str(), album_cell.c_str(), t.title.c_str(),
                                   t.artist.c_str()};
        for (int c = 0; c < 5; ++c) {
            ListView_SetItemText(g.list, row, c + 1, const_cast<wchar_t*>(cells[c]));
        }
    }
}

// STATIC 不会自动省略 ⇒ 自己截断（避免长标题压到下一行）
std::wstring elide(const std::wstring& s, std::size_t max_chars) {
    if (s.size() <= max_chars) { return s; }
    return s.substr(0, max_chars - 1) + L"…";
}


// 专辑名的"尾部"：优先从最后一个 '_' 起截（分盘标记就是 parent_cd1 里的 _cd1），
// 这样省略号后面是 `_cd1` 而不是 `ound track_cd1` 这种从词中间断开的碎片。
std::wstring album_tail(const std::wstring& s, std::size_t max_chars) {
    if (s.empty()) { return s; }
    const std::size_t us = s.find_last_of(L'_');
    if (us != std::wstring::npos && us > 0 && (s.size() - us) <= max_chars) { return s.substr(us); }
    return s.substr((s.size() > max_chars) ? (s.size() - max_chars) : 0);
}

// 列表"专辑"列的显示文本：中间省略、**保住末尾**（_cd1/_cd2 才是区分分盘的那几个字）。
// 宽度按**真实像素**二分裁剪 —— 先按"列宽 ÷ 平均字宽"估过一次，结果估大了，
// 列表自己又砍了一刀（显示成 "…cun…"，两个省略号），等于白拼。这里直接量。
std::wstring album_cell_text(const std::wstring& album) {
    if (g.list == nullptr) { return album; }
    const int colw = static_cast<int>(SendMessageW(g.list, LVM_GETCOLUMNWIDTH, 3, 0));
    HDC dc = GetDC(g.list);
    if (dc == nullptr || colw <= 40) { return album; }
    // ★ 必须用**列表自己的字体**量 ★ 用 g.font 量过一次，比列表实际字体小一号 ⇒
    //   算出来的宽度偏窄，列表又砍掉四五个字（"…ound tra…"），末尾的 _cd1 还是看不见。
    HFONT list_font = reinterpret_cast<HFONT>(SendMessageW(g.list, WM_GETFONT, 0, 0));
    if (list_font == nullptr) { list_font = g.font; }
    HGDIOBJ old = SelectObject(dc, list_font);
    auto width = [&](const std::wstring& s) {
        SIZE sz{};
        GetTextExtentPoint32W(dc, s.c_str(), static_cast<int>(s.size()), &sz);
        return static_cast<int>(sz.cx);
    };
    const int limit = colw - 26;        // 列表自己的左右内边距（实测 16 不够，仍会被它再砍一刀）
    std::wstring out = album;
    if (width(album) > limit) {
        const std::wstring tail_str = album_tail(album, 14);
        out = L"…" + tail_str;
        std::size_t lo = 0;
        std::size_t hi = (album.size() > tail_str.size() + 1) ? (album.size() - tail_str.size() - 1) : 0;
        while (lo <= hi) {
            const std::size_t mid = lo + (hi - lo) / 2;
            const std::wstring cand = album.substr(0, mid) + L"…" + tail_str;
            if (width(cand) <= limit) {
                out = cand;
                if (mid == hi) { break; }
                lo = mid + 1;
            } else {
                if (mid == 0) { break; }
                hi = mid - 1;
            }
        }
    }
    SelectObject(dc, old);
    ReleaseDC(g.list, dc);
    return out;
}

// ---------- 行 2 的文字 ----------
// ★ 只在文字真的变了才重设 ★（2026-10-26 修"曲目信息/播放状态两块不规律闪动"）
//   根因：这两个块每 tick（现在 40 ms）都无条件 `SetWindowTextW`。
//   即使内容一模一样，STATIC 也会**擦掉背景再重画** ⇒ 肉眼看到的就是不规律闪动
//   （两首曲子的文本长度不同时更明显）。比较后再设置，闪动就没有了。
// ★ 定时器周期只有两种含义，别在别处写裸数字 ★
//   · 播放中 40 ms：电平表要跟手、时间要连续；
//   · 等待/释放中 250 ms：只是刷倒计时文案，快也没用。
//   2026-10-26 用户实测「切曲后电平表变慢」的根因就是：进了 250 ms 的那个分支之后，
//   **起播成功时没有人把周期改回 40 ms**（按停止再播放走的是另一条路，所以正常）。
void timer_playing() { SetTimer(g.hwnd, 1, 40, nullptr); }
void timer_waiting() { SetTimer(g.hwnd, 1, 250, nullptr); }
void set_text_if_changed(HWND h, const std::wstring& text) {
    if (h == nullptr) { return; }
    const int cur = GetWindowTextLengthW(h);
    if (cur == static_cast<int>(text.size())) {
        std::wstring cur_text(static_cast<std::size_t>(cur), L'\0');
        if (cur > 0) { GetWindowTextW(h, cur_text.data(), cur + 1); }
        if (cur_text == text) { return; }   // 一模一样：什么都不做（不闪）
    }
    SetWindowTextW(h, text.c_str());
}
// ---- 运行日志的实现（见上面的声明）----
namespace {
std::mutex g_log_mu;
std::FILE* g_log = nullptr;
bool g_log_tried = false;

void log_open_once() {
    if (g_log_tried) { return; }
    g_log_tried = true;
    // 简单的体积保护：超过 1 MB 就把上一次的挪成 .1（覆盖旧的 .1）
    std::FILE* probe = std::fopen("sp-gui.log", "rb");
    if (probe != nullptr) {
        std::fseek(probe, 0, SEEK_END);
        const long sz = std::ftell(probe);
        std::fclose(probe);
        if (sz > 1024 * 1024) {
            std::remove("sp-gui.log.1");
            std::rename("sp-gui.log", "sp-gui.log.1");
        }
    }
    g_log = std::fopen("sp-gui.log", "ab");
}
}  // namespace

void log_line_utf8(const std::string& text) {
    std::lock_guard<std::mutex> lk(g_log_mu);
    log_open_once();
    if (g_log == nullptr) { return; }
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    std::fprintf(g_log, "[%02u:%02u:%02u.%03u] %s\n", st.wHour, st.wMinute, st.wSecond,
                 st.wMilliseconds, text.c_str());
    std::fflush(g_log);   // 崩溃前的最后一行必须已经在盘上
}

void log_line(const std::wstring& text) { log_line_utf8(hrp::core::wide_to_utf8(text.c_str())); }

void update_info_panels() {
    if (g.sel >= 0 && g.sel < static_cast<int>(g.tracks.size())) {
        const Track& t = g.tracks[static_cast<std::size_t>(g.sel)];
        std::wstring s;
        s += L"曲目   " + t.playlist_no + L" / " + std::to_wstring(g.tracks.size()) + L"\r\n";
        s += L"曲目号 " + t.track_no + L"\r\n";
        // 专辑：超过 34 字就"头…尾"，尾优先取 _cd1 这种分盘标记（同列表列的规则）
        {
            const std::wstring alb_tail = album_tail(t.album, 12);
            const std::size_t budget = 34;
            std::wstring alb_show = t.album;
            if (t.album.size() > budget) {
                const std::size_t head = (budget > alb_tail.size() + 1) ? (budget - alb_tail.size() - 1) : 1;
                alb_show = t.album.substr(0, head) + L"…" + alb_tail;
            }
            s += L"专辑   " + alb_show + L"\r\n";
        }
        s += L"歌曲   " + elide(t.title, 34) + L"\r\n";
        s += L"艺术家 " + t.artist + L"\r\n";
        s += L"时长   " + t.duration;
        set_text_if_changed(g.info_track, s);

        std::wstring p;
        p += L"格式   " + std::wstring(t.is_dsd ? L"DSF" : L"PCM") + L"\r\n";
        p += L"输出   " + output_mode_text(t.is_dsd) + L"\r\n";
        {
            // 源 → 现（例如 16 / 44.1k -> 16 / 44.1k）
            // ★ 只报**实际使用的位宽**（用户口径 2026-10-23）★
            //   设备没有纯 24 位容器时，协商会给"32 容器 + 24 有效"；用户明确要求
            //   "升位直接按可用的目标位数升，不用管中间的有效位" ⇒ 这里直接显示 32，
            //   不再写"(24 有效)"。数据仍是左对齐补零、逐位不变（内部 valid_bits 照旧用于写入）。
            //   另外：位深档位已经在第一行下拉框里，这里不再重复"（旁通：按源位深）"这类说明；
            //   SRC 的自报保留 —— 它说的是**这一次实际生效的倍率**，下拉框看不出来。
            auto fmt = [](unsigned bits, unsigned rate) {
                wchar_t buf[48] = {};
                std::swprintf(buf, 48, L"%u / %.1fk", bits, static_cast<double>(rate) / 1000.0);
                return std::wstring(buf);
            };
            if (g.pb) {
                p += L"采样   " + fmt(g.pb->src_bits, g.pb->src_rate) + L" -> " +
                     fmt(g.pb->out_bits, g.pb->out_rate) +
                     // ★ 容器 ≠ 有效位时必须说清楚（2026-10-27 用户反馈）★
                     //   ASIO 驱动只给 32 位容器 ⇒ 16 位源显示 "16 -> 32" 会让人以为升位了；
                     //   DoP 同理（32 容器 / 24 有效）。这里只在两者不等时补一句，
                     //   相等时（WASAPI 16/16）不显示，保持原来的干净。
                     //   只写"有效 N"三个字：够短、不换行，也不会被读成"做了处理"
                     ((g.pb->out_valid_bits != 0 && g.pb->out_valid_bits != g.pb->out_bits)
                          ? (L"（有效 " + std::to_wstring(g.pb->out_valid_bits) + L"）")
                          : std::wstring()) +
                     (g.pb->src_note.empty() ? std::wstring() : (L"｜SRC " + g.pb->src_note)) +
                     L"\r\n";
            } else {
                p += L"采样   " + fmt(t.is_dsd ? 1u : 16u, 44100u) + L" -> （未播放）\r\n";
            }
        }
        {
            const double cur = g.pb ? g.pb->pos_seconds.load() : 0.0;
            const double tot = g.pb ? g.pb->total_seconds : 0.0;
            p += L"时间   " + mmss(g.pb ? cur : 0.0) + L" / " +
                 (tot > 0.0 ? mmss(tot) : std::wstring(L"--:--")) + L"\r\n";
        }
        // ★ 2026-11-12 用户口径：去掉「ASIO N 次回调｜欠载 M 次」与「状态」两行 ★
        //   计数仍在内部记录（sp-gui.log 的结束行里有），只是不再占界面。
        p += L"音量   " + (t.is_dsd ? std::wstring(L"—")
                                    : (num_w(g.gain_db, 1) + L" dB" + (g.gain_db == 0.0 ? L" 旁通" : L"")));
        set_text_if_changed(g.info_play, p);
    } else {
        set_text_if_changed(g.info_track, L"（未选择曲目）");
        set_text_if_changed(g.info_play, L"（未选择曲目）");
    }
    const bool was_dsd = g.dsd_now;
    g.dsd_now = (g.sel >= 0 && g.sel < static_cast<int>(g.tracks.size()) &&
                 g.tracks[static_cast<std::size_t>(g.sel)].is_dsd);
    // ★ DSD：SRC 与音量一起置灰（DSD 不能重采样、也不能做软件音量）★
    if (g.src != nullptr) { EnableWindow(g.src, !g.dsd_now); }
    if (g.label_src != nullptr) { EnableWindow(g.label_src, !g.dsd_now); }
    if (was_dsd != g.dsd_now && g.dsd_now) {
        set_status(L"DSD：位深 / SRC / 音量不可用");
    }
    InvalidateRect(g.vol, nullptr, TRUE);
    set_status_vol();
}

// 工作线程：只碰自己这个 Playback（**不读任何全局**），这样才能安全整体移交
void worker_loop(Playback* p) {
    // 诊断（2026-12-31）：等待设备事件超时 / 开始真正送出数据的锚点 —— 都写日志，
    // 排除"复用后卡顿"到底是事件没来（wait_ready 超时）还是数据已经在流动（内容/其它问题）。
    unsigned long long logged_starvations = 0;
    unsigned long long last_timeout_log_ms = 0;
    unsigned long long prev_written = 0;
    const unsigned long long t_started = now_ms_steady();
    unsigned long long last_progress_ms = t_started;
    unsigned long long last_progress_written = 0;
    unsigned long long max_wait_us = 0;   // 本秒内单次 wait_ready 最长耗时
    unsigned long long max_work_us = 0;   // 本秒内单次 tick 取数+提交最长耗时
    while (!p->stop.load(std::memory_order_relaxed)) {
        if (p->eng == nullptr) { break; }
        const bool want_pause = p->pause.load(std::memory_order_relaxed);
        std::string err;
        if (want_pause != p->eng->transport().paused()) { (void)p->eng->pause(&err); }
        if (!p->eng->tick(&err)) {
            // ★ 曲末"少读了帧" ⇒ 标可能损坏（审核 C4）：dr_flac 会静默跳过 CRC 坏帧，

            //   于是坏文件只是"变短"，不报错；这里把它记下来，界面据此不当正常曲终。
            if (p->src && p->src->ended_short()) { p->damaged.store(true); }
            if (p->src && p->src->frame_count_known() && p->src->produced() < p->src->frame_count()) {
                p->damaged.store(true);   // 声明帧数没送到 ⇒ 也算异常
            }
            p->done.store(true);
            log_line(L"曲终：进入保活（继续写空闲帧，等待 owner 切换/停止）");
            // ★ 曲终后不要立刻退出（2026-12-31）★ 继续往设备写空闲帧，直到 owner 置 stop。
            //   原因：WASAPI 独占的事件在设备流"已排空"后不再来 —— worker 一退出设备就没人喂，
            //   GUI 随即复用同一设备时，新引擎的 wait_ready 会一直超时（实测 10 秒 written 恒 0）。
            //   写空闲帧让设备流保持活着，GUI 的复用就与"手动下一曲"（从未出问题）完全一样。
            while (!p->stop.load(std::memory_order_relaxed)) {
                std::string idle_err;
                (void)p->eng->idle_tick(&idle_err);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            break;
        }
        const hrp::player::EngineStats& st = p->eng->stats();
        p->written.store(st.written_frames);
        p->idle.store(st.idle_frames);
        p->pos.store(p->eng->transport().position_frames());
        if (st.wait_us_last > max_wait_us) { max_wait_us = st.wait_us_last; }
        if (st.work_us_last > max_work_us) { max_work_us = st.work_us_last; }
        // wait_ready 超时（starvations 增长）时落日志，最多每秒一条
        if (st.starvations != logged_starvations) {
            const unsigned long long now = now_ms_steady();
            if (now - last_timeout_log_ms >= 1000) {
                last_timeout_log_ms = now;
                log_line(L"WASAPI 播放：wait_ready 超时累计 " + std::to_wstring(st.starvations) +
                         L" 次｜已送出 " + std::to_wstring(st.written_frames) + L" 帧｜第 " +
                         std::to_wstring(p->current_index + 1) + L" 首");
            }
            logged_starvations = st.starvations;
        }
        // 开始真正送出数据时（包括复用之后）记一次，让日志里有"出声"的锚点
        if (prev_written == 0 && st.written_frames > 0) {
            log_line(L"开始送出数据：第 " + std::to_wstring(p->current_index + 1) +
                     L" 首｜written=" + std::to_wstring(st.written_frames) + L" 帧");
        }
        prev_written = st.written_frames;
        // ★ 进度诊断（2026-12-31 用户回传"仍卡但无 wait_ready 超时"）★
        //   没有超时 ≠ 节奏正常：若每块要 200~500 ms（< 900 ms 超时阈值），仍会一路卡。
        //   (重)起播后的前 20 秒，每秒记一行；之后每 5 秒一行（观察到整曲）：
        //   这一秒送了多少帧（正常应 ≈ 采样率）。
        {
            const unsigned long long now3 = now_ms_steady();
            const unsigned long long interval = (now3 - t_started <= 20000) ? 1000 : 5000;
            if (now3 - last_progress_ms >= interval) {
                const auto& ost = p->sink->output().stats();
                log_line(L"WASAPI 进度：第 " + std::to_wstring(p->current_index + 1) +
                         L" 首｜written=" + std::to_wstring(st.written_frames) + L" 帧（本段 +" +
                         std::to_wstring(st.written_frames - last_progress_written) +
                         L"）｜wakes=" + std::to_wstring(ost.wakes) + L"｜timeouts=" +
                         std::to_wstring(ost.timeouts) + L"｜block=" +
                         std::to_wstring(p->eng->block_frames()) + L" 帧｜wait最大=" +
                         std::to_wstring((max_wait_us + 500) / 1000) + L" ms｜work最大=" +
                         std::to_wstring((max_work_us + 500) / 1000) + L" ms");
                max_wait_us = 0;
                max_work_us = 0;
                last_progress_ms = now3;
                last_progress_written = st.written_frames;
            }
        }
    }
}

// ASIO 的 PCM 播放：设备自己驱动（play_pcm 的 fill 回调），与 WASAPI 那条 tick 路径并存。
//   · 暂停（语义 A）：**不推进源**，往回调里写 0，设备保持运行；
//   · 增益：0 dB 时**不进入** GainStage（真旁通）；
//   · 停止：`should_stop` 返回 true，play_pcm 优雅收尾（会恢复驱动状态）。
void worker_asio(Playback* p) {
    const unsigned ch = p->src->channels();
    // ★ 缓冲要按**回调请求的帧数**给 ★
    //   实测（2026-10-22）：fill 里把取数量硬压成 1024（而回调请求更多）时，`play_pcm`
    //   会认为"没填满"，一个回调也不触发 —— 现象是 played 一直 0 帧、也不报错。
    hrp::dsp::ChannelBuffer buf(ch, 4096);

    auto fill = [p, ch, &buf](double* interleaved, std::size_t frames) -> std::size_t {
        (void)ch;
        if (p->stop.load()) { return 0; }
        if (p->pause.load()) {
            std::memset(interleaved, 0, frames * 2 * sizeof(double));   // 暂停：吐静音，不推进源
            return frames;
        }
        if (frames > buf.frames()) {
            buf = hrp::dsp::ChannelBuffer(p->src->channels(), frames);
        }
        // ★ SRC 就在这里 ★ 与 WASAPI 那条走**同一个** SrcStream（同一套滤波器、同一个真旁通判据）。
        //   `fill()` 返回**输出**帧数；返回 0 = 输入取尽且尾巴已排空 ⇒ 容器（play_pcm）收尾。
        std::size_t got = 0;
        if (p->src_stream) {
            auto pull = [p](hrp::dsp::ChannelBuffer& dst, std::size_t n) -> std::size_t {
                p->src->top_up();
                return p->src->take(dst, n);
            };
            if (p->src->at_end()) { p->src_stream->mark_input_end(); }
            got = p->src_stream->fill(pull, buf, frames);
        } else {
            p->src->top_up();
            got = p->src->take(buf, frames);
        }
        if (got == 0) { return 0; }
        if (p->gain.enabled()) { p->gain.process(buf, got); }
        p->meter.measure(buf, got);   // 电平：与 WASAPI 同口径（增益之后、只读）
        for (std::size_t i = 0; i < got; ++i) {
            interleaved[i * 2 + 0] = buf.channel(0)[i];
            interleaved[i * 2 + 1] = buf.channel(1)[i];
        }
        p->written += got;
        p->pos.store(p->src->produced());
        return got;
    };

    hrp::io::asio::PcmPlaybackOptions opt;
    opt.driver = p->driver;
    opt.rate = static_cast<double>(p->rate.load());
    opt.channels = 2;
    opt.first_output_channel = p->first_output_channel;
    // ★ 把暂停标志交给 play_pcm（2026-12-09）★
    //   否则暂停时只能靠 fill 返回静音，而那批静音会被算成"从源取到的帧数"，
    //   攒满 max_frames 就误判播完（用户实测：暂停超过剩余时长自动跳下一曲，日志 `ASIO 结束：OK`）。
    opt.pause = &p->pause;
    // "24 in 32"：ASIO 的容器由驱动定（MOTU 恒为 32），只能用"有效位"表达
    if (p->bits_mode == 10024) { opt.valid_bits_override = 24; }
    // sysRef：GUI 宿主传主窗口句柄（参考探针传的是控制台窗口）
    opt.host_window = g.hwnd;
    // 分步自报：卡在哪一步要能看见（这是这类"0 帧且不报错"的唯一线索）
    opt.on_step = [p](const std::string& s) {
        std::lock_guard<std::mutex> lk(p->info_mu);
        p->info = L"ASIO [步骤] " + utf8_to_wide(s);
    };
    opt.should_stop = [p]() { return p->stop.load(); };
    // ★ 让界面能"看见"ASIO 的流健康度（2026-10-29）★
    //   用户报"听起来像大量丢帧"，但 CLI 自报是 0 欠载；GUI 里此前没有任何计数可对照。
    //   这里每 500 ms 把回调数/欠载数写进 Playback，由信息面板显示 —— 丢帧与否不用靠听。
    opt.progress_ms = 500;
    opt.on_progress = [p](double /*secs*/, unsigned long long cbs,
                          unsigned long long ur) {
        p->asio_callbacks.store(cbs);
        p->asio_underruns.store(ur);
    };
    // ★ max_frames 不能留 0 ★ CLI 一直传的是"秒数 × 率 × 2"；留 0 时 `play_pcm`
    //   在建立流之后一个回调也不触发（实测：played 恒为 0 帧、也不报错）。
    //   这里给一个够大的上限（源帧数），表示"直到源结束"。
    // ★ 必须按**输出**帧数给 ★（2026-10-23 用户实测：ASIO 播 FLAC 约 15 秒就跳下一曲）
    //   `play_pcm` 数的是"写进驱动的输出帧"；开了 SRC 后输出帧 = 源帧 × 倍率。
    //   以前直接给源帧数 ⇒ 98.4 s 的 44.1k 素材在 352.8k 上只有 12.3 s 就到上限。
    {
        const unsigned src_rt = p->src->rate();
        const unsigned out_rt = p->rate.load();
        const std::uint64_t frames = static_cast<std::uint64_t>(p->src->frame_count());
        opt.max_frames = (src_rt == 0 || out_rt == 0 || src_rt == out_rt)
                             ? frames
                             : frames * out_rt / src_rt;
    }
    hrp::io::asio::PcmPlaybackResult r =
        hrp::io::asio::play_pcm(fill, static_cast<long>(ch), opt);
    // ★ 结果进日志（2026-11-04）★ 这些数字是"这条流到底有没有在跑"的唯一客观记录，
    //   比回看现象可靠：回调/欠载/写入帧/注册通道/outputReady/预热/看门狗/错误。
    {
        std::wstring m = L"ASIO 结束：";
        m += r.ok ? L"OK" : L"FAIL";
        m += L"｜回调 " + std::to_wstring(r.callbacks) + L"｜欠载 " + std::to_wstring(r.underruns) +
             L"｜写入 " + std::to_wstring(r.frames_written) + L" 帧｜请求/实跑 " +
             std::to_wstring(static_cast<long>(r.requested_rate)) + L"/" +
             std::to_wstring(static_cast<long>(r.actual_rate_streaming)) + L" Hz";
        m += L"｜注册 " + std::to_wstring(r.input_channels_registered) + L" 进/" +
             std::to_wstring(r.output_channels_registered) + L" 出";
        m += L"｜outputReady 成功 " + std::to_wstring(r.output_ready_ok) + L" 失败 " +
             std::to_wstring(r.output_ready_err);
        m += L"｜预热 " + std::wstring(r.prewarm_used ? L"是" : L"否") + L"/等待 " +
             std::to_wstring(r.settle_ms_used) + L" ms";
        m += r.stalled ? L"｜看门狗 触发" : L"｜看门狗 未触发";
        if (!r.error.empty()) { m += L"｜错误：" + utf8_to_wide(r.error); }
        if (!r.note.empty()) { m += L"｜说明：" + utf8_to_wide(r.note); }
        log_line(m);
    }
    std::wstring msg = L"ASIO";
    if (!r.ok) {
        msg += L" 失败：" + utf8_to_wide(r.error);
    } else {
        msg += L" 结束：驱动 " + utf8_to_wide(r.registry_name.empty() ? r.driver_name : r.registry_name);
        msg += L"｜请求 " + num_w(r.requested_rate, 0) + L" Hz｜实跑 " +
               num_w(r.actual_rate_streaming, 0) + L" Hz";
        if (!r.note.empty()) { msg += L"｜" + utf8_to_wide(r.note); }
    }
    {
        std::lock_guard<std::mutex> lk(p->info_mu);
        p->info = msg;
    }
            // ★ 曲末"少读了帧" ⇒ 标可能损坏（审核 C4）：dr_flac 会静默跳过 CRC 坏帧，

            //   于是坏文件只是"变短"，不报错；这里把它记下来，界面据此不当正常曲终。
            if (p->src && p->src->ended_short()) { p->damaged.store(true); }
            if (p->src && p->src->frame_count_known() && p->src->produced() < p->src->frame_count()) {
                p->damaged.store(true);   // 声明帧数没送到 ⇒ 也算异常
            }
            p->done.store(true);
}

// native DSD（ASIO）：设备自驱，pull 交的是**每通道字节**（LSB-first ⇒ 按类型 33 反转成 MSB-first）。
//   口径来自真机实测：driver 在 DSD 模式下 1 样本 = 1 DSD 位，载体率 176400 ⇒ 每秒每通道 352800 字节。
void worker_dsd_native(Playback* p) {
    const unsigned ch = p->dsf->format().channels;
    const std::size_t kRaw = static_cast<std::size_t>(ch) * 65536;
    std::vector<std::uint8_t> raw(kRaw, 0);

    hrp::io::asio::DsdNativeOptions opt;
    opt.driver = p->driver;
    opt.rate = 176400.0;
    opt.channels = static_cast<long>(ch);
    opt.first_output_channel = p->first_output_channel;
    // ★ 把暂停标志交给 play_pcm（2026-12-09）★
    //   否则暂停时只能靠 fill 返回静音，而那批静音会被算成"从源取到的帧数"，
    //   攒满 max_frames 就误判播完（用户实测：暂停超过剩余时长自动跳下一曲，日志 `ASIO 结束：OK`）。
    opt.pause = &p->pause;
    // sysRef：GUI 宿主传主窗口句柄（参考探针传的是控制台窗口）
    opt.host_window = g.hwnd;
    opt.max_frames = p->dsf->format().sample_count / 8;   // 每通道字节数上限（1 字节 = 8 位）
    opt.pull = [p, ch, &raw](std::uint8_t* const* dst, std::size_t frames) -> std::size_t {
        if (p->stop.load()) { return 0; }
        if (p->pause.load()) {
            // 暂停（语义 A）：吐**DSD 静音**（0x69），不推进源。0xAA 会响，这是实测结论。
            for (unsigned c = 0; c < ch; ++c) { std::memset(dst[c], 0x69, frames); }
            return frames;
        }
        if (raw.size() < static_cast<std::size_t>(ch) * frames) {
            raw.assign(static_cast<std::size_t>(ch) * frames, 0);
        }
        // native DSD 不再做"跨曲拼接"（2026-10-27 移除该功能：开销/收益不对等）
        //   换曲由上层走"停止 + 重开 ASIO 流"，行为与无缝功能引入前一致。
        std::size_t got = 0;
        {
            std::lock_guard<std::mutex> lk(p->dsf_mu);
            if (p->dsf) { got = p->dsf->read(raw.data(), frames); }
        }
        if (got == 0) { return 0; }
        // ★ 步长 = 本次实读的 got（不是请求的 frames）★（2026-10-26 审核 C1）
        //   规则已抽成库函数 dsf_scatter_channels()，两个播放器都走它 ——
        //   只写在注释里的规则，实测出现过两份错版的拷贝。
        hrp::io::dsf_scatter_channels(dst, raw.data(), got, ch);
        for (unsigned c = 0; c < ch; ++c) {
            // 位序由库层按驱动类型决定（2026-10-26 审核 C2）：32 原样 / 33 反转 / 40 拒绝。
        }
        p->written += got;
        return got;
    };
    opt.on_step = [p](const std::string& s) {
        std::lock_guard<std::mutex> lk(p->info_mu);
        p->info = L"ASIO native DSD [步骤] " + utf8_to_wide(s);
    };
    opt.should_stop = [p]() { return p->stop.load(); };
    // 收尾目标：默认端点的混音率（实测值，不是猜的）
    std::string eerr;
    const std::vector<hrp::io::AudioEndpointInfo> eps = hrp::io::enumerate_endpoints(&eerr);
    for (const hrp::io::AudioEndpointInfo& e : eps) {
        if (e.is_default && e.mix_rate != 0) {
            opt.restore_rate = static_cast<double>(e.mix_rate);
            break;
        }
    }

    const hrp::io::asio::DsdNativeResult r = hrp::io::asio::play_dsd_native(opt);
    std::wstring msg = L"DSD native";
    if (!r.ok) {
        msg += L" 失败：" + utf8_to_wide(r.error);
    } else {
        msg += L" 结束：驱动 " + utf8_to_wide(r.driver_name) + L"｜DSD 率 " + num_w(r.actual_rate, 0);
        if (!r.note.empty()) { msg += L"｜" + utf8_to_wide(r.note); }
    }
    {
        std::lock_guard<std::mutex> lk(p->info_mu);
        p->info = msg;
    }
            // ★ 曲末"少读了帧" ⇒ 标可能损坏（审核 C4）：dr_flac 会静默跳过 CRC 坏帧，

            //   于是坏文件只是"变短"，不报错；这里把它记下来，界面据此不当正常曲终。
            if (p->src && p->src->ended_short()) { p->damaged.store(true); }
            if (p->src && p->src->frame_count_known() && p->src->produced() < p->src->frame_count()) {
                p->damaged.store(true);   // 声明帧数没送到 ⇒ 也算异常
            }
            p->done.store(true);
}

// ★ 无间隙切曲（不释放设备）★
//   条件：当前 WASAPI、未在释放中、新曲目格式与已开设备一致（率/通道）。
//   做法：停 worker → 换 Source → prepare_reuse（**不 open**）→ 重新起 worker。
//   这样避开 4 秒释放，古典多轨可以连着放。
// ★ "无缝现在到底生效吗"的唯一判据 ★（2026-10-26 用户口径：WASAPI 下禁用）
//   存的是**用户意愿**（按钮状态），实际生效还要看输出路径：
//   ★ 2026-10-26 变更：设备复用已修好（位深守卫 + 曲末不关设备），
//   所以 WASAPI 也能无缝 —— 无缝靠的是"源层拼接"（Source::attach_next），
//   与"切曲是否复用设备"是两件事。
// ★ "无缝现在到底对**这一条路径**生效吗" ★（2026-10-27 收紧）
//   实机结论分三档：
//     · WASAPI PCM：**已验证无缝**（已送出跨边界连续增长，无欠载）⇒ 默认开；
//     · WASAPI DoP：接下一首后驱动面板在 PCM/DoP 之间**快速跳动**、只剩噼啪声
//       ⇒ **默认关**（退回"释放重开"，虽然有几秒间隔，但不会出错）；
//     · ASIO：native 已能接上但间隔仍明显；ASIO **FLAC 反而更差**（间隔变大）
//       ⇒ **默认关**。
//   三条都能用环境变量单独打开，方便换声卡时逐条试：
bool switch_track_inplace(int index, std::wstring* why) {
    // ★ 就地复用切曲（2026-10-26 重新启用；`SP_GAPLESS_REUSE=0` 可回退到"释放重开"）★
    //   为什么非修不可：只有复用**不释放设备**，WASAPI 的无缝播放才可能（释放要 ~4 秒）。
    //   历史缺陷在这里逐条处理：
    //     ① 原来只比"声道+采样率" ⇒ 位深不同时 16 位样值写进 24 位容器 = 满幅噪声；
    //     ② 曲终会关设备（已改成不关）⇒ 原来复用可能落在已关闭的设备上；
    //     ③ 旧引擎的记账没清 ⇒ 新曲目的帧数/时间会接着旧值。
    static const bool allow = [] {
        const char* v = std::getenv("SP_GAPLESS_REUSE");
        return !(v != nullptr && v[0] == '0');   // 默认开
    }();
    if (!allow) {
        if (why != nullptr) { *why = L"就地复用被 SP_GAPLESS_REUSE=0 关闭"; }
        return false;
    }
    if (!g.pb || g.pb->use_asio || g.releasing) { return false; }
    if (index < 0 || index >= static_cast<int>(g.tracks.size())) { return false; }
    // ★ 分步计时（2026-12-31）★ 用户报：WASAPI **自动**切下一首 5 秒以上，手动"下一曲"正常、
    //   ASIO 也正常。先量出 5 秒花在哪一步（开文件/比对/等 worker/复用/起播），
    //   并把当时的格式写下来（格式不一致会让复用直接失败、走 4 秒的释放重开）。
    const auto t_sw = std::chrono::steady_clock::now();
    auto mark = [&](const char* what) {
        const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t_sw).count();
        log_line_utf8(std::string("就地复用 ") + what + "：" + std::to_string(ms) + " ms");
    };
    mark("开始");
    const Track& tr = g.tracks[static_cast<std::size_t>(index)];
    // ★ DSD **也能复用**（2026-10-27 更正）★ 两首 DoP 的载体都是 176.4k/24、两首 native 都是同一 DSD 率，
    //   格式一致就该复用 —— 之前一律拒绝，导致 DSD 换曲退化成"释放重开"（慢）。
    //   下面统一用"有效位 == 源位深"判（PCM 16/24、DoP 24 都成立），格式真不同时自然被拦下。

    std::string err;
    auto src = std::make_unique<hrp::player::Source>();
    if (!src->open(hrp::core::wide_to_utf8(tr.path.c_str()), &err)) {
        if (why != nullptr) { *why = utf8_to_wide(err); }
        mark("打开新曲目失败");
        return false;
    }
    mark("打开新曲目完成");
    // ★ 位深/有效位必须一起比（缺陷 ①：只比声道+采样率会满幅噪声）★
    {
        const hrp::io::OutputConfig& neg = g.pb->sink->output().negotiated();
        const unsigned eff_valid = (neg.valid_bits == 0) ? neg.bits : neg.valid_bits;
        // ★ 用"**有效位 == 源位深**"判，而不是"容器位 == 源位深"（2026-10-27）★
        //   实测本机没有纯 24 位容器：24 位数据的协商结果是 32 容器 / 24 有效。
        //   按容器位比会永远拒掉 24 位素材（含所有 DoP），等于关掉了复用。
        const unsigned src_bits = src->bits();
        log_line_utf8("就地复用格式比对：设备 " + std::to_string(neg.bits) + " 位/" +
                      std::to_string(eff_valid) + " 有效 " + std::to_string(neg.sample_rate) +
                      " Hz/" + std::to_string(neg.channels) + " ch；新源 " +
                      std::to_string(src_bits) + " 位 " + std::to_string(src->rate()) + " Hz/" +
                      std::to_string(src->channels()) + " ch");
        if (eff_valid != src_bits) {
            if (why != nullptr) {
                *why = L"设备 " + std::to_wstring(neg.bits) + L" 位/" +
                       std::to_wstring(eff_valid) + L" 有效、源 " + std::to_wstring(src_bits) +
                       L" 位 ⇒ 不能复用";
            }
            mark("位深不匹配 ⇒ 放弃复用");
            return false;
        }
    }
    if (!g.pb->sink->is_reusable_for(src->channels(), src->rate())) {
        if (why != nullptr) { *why = L"声道/采样率不同 ⇒ 不能复用"; }
        mark("声道/采样率不匹配 ⇒ 放弃复用");
        return false;
    }

    // 停当前 worker（**不关设备**：设备仍 started，正是复用的前提）
    g.pb->stop.store(true);
    if (g.pb->worker.joinable()) { g.pb->worker.join(); }
    g.pb->stop.store(false);
    g.pb->pause.store(false);
    mark("等旧 worker 退出完成");

    auto eng = std::make_unique<hrp::player::Engine>(*src, *g.pb->sink);
    eng->set_gain(g.gain_db);
    if (!eng->prepare_reuse(&err)) {
        if (why != nullptr) { *why = L"复用设备失败：" + utf8_to_wide(err); }
        mark("prepare_reuse 失败");
        return false;
    }
    mark("prepare_reuse 完成");
    // 复用前设备流由曲终后仍存活、持续写空闲帧的 worker 保持活着（见 worker_loop），无需重启流。
    if (!eng->play(&err)) {
        if (why != nullptr) { *why = L"无法播放：" + utf8_to_wide(err); }
        mark("eng->play 失败");
        return false;
    }
    mark("eng->play 完成");
    // ★ 顺序很重要（2026-11-04 崩溃修复）★
    //   `Engine` 持有的是 `Source&`。若先替换 `src`（释放旧源）再替换 `eng`，
    //   中间那一瞬**旧引擎仍引用已释放的旧源** —— 它析构/收尾时一碰就是 use-after-free，
    //   表现为堆破坏（Windows 事件日志：ntdll.dll + 0xc0000005），而且"有时"才崩。
    //   ⇒ 先让旧引擎析构（此时旧源仍有效），再释放旧源。
    g.pb->eng = std::move(eng);
    g.pb->src = std::move(src);
    g.pb->written.store(0);
    g.pb->idle.store(0);
    g.pb->pos.store(0);
    g.pb->pos_seconds.store(0.0);
    g.pb->done.store(false);
    g.pb->damaged.store(false);
    g.pb->src_bits = g.pb->src->bits();
    g.pb->src_rate = g.pb->src->rate();
    g.pb->current_index = index;
    g.pb->total_seconds = g.pb->src->rate() == 0
                              ? 0.0
                              : static_cast<double>(g.pb->src->frame_count()) /
                                    static_cast<double>(g.pb->src->rate());
    g.pb->switch_ms.store(now_ms_steady());
    g.pb->worker = std::thread(worker_loop, g.pb.get());
    g.transport = g.pb->eng->transport();
    mark("新 worker 已启动（复用成功）");
    // 复用起播也补一条"起播"日志（用户反馈：复用后日志里看不到起播输出）
    log_line(L"起播：第 " + std::to_wstring(index + 1) + L" 首｜WASAPI 独占（复用同一设备）｜源 " +
             std::to_wstring(g.pb->src_rate) + L" Hz/" + std::to_wstring(g.pb->src_bits) + L" 位");
    return true;
}

bool start_track(int index, std::wstring* why) {
    if (index < 0 || index >= static_cast<int>(g.tracks.size())) {
        *why = L"没有选中的曲目";
        return false;
    }
    const Track& tr = g.tracks[static_cast<std::size_t>(index)];
    std::string err;
    auto src = std::make_unique<hrp::player::Source>();
    if (!src->open(hrp::core::wide_to_utf8(tr.path.c_str()), &err)) {
        *why = utf8_to_wide(err);      // err 自带"打不开：<路径>"，别再套一层前缀
        return false;
    }
    std::string dev;
    bool use_asio = false;
    const int di = static_cast<int>(SendMessageW(g.combo, CB_GETCURSEL, 0, 0));
    if (di >= 0 && di < static_cast<int>(g.devices.size())) {
        const DeviceEntry& d = g.devices[static_cast<std::size_t>(di)];
        use_asio = d.asio;
        dev = hrp::core::wide_to_utf8(d.id.c_str());
    }

    // ★ ASIO：设备自己驱动（play_pcm 的 fill 回调）★
    if (use_asio) {
        // ★ DSD + ASIO ⇒ native DSD（类型 33，字节流）★
        if (src->is_dsd()) {
            auto dsf = std::make_unique<hrp::io::DsfReader>();
            if (!dsf->open(hrp::core::wide_to_utf8(tr.path.c_str()), &err)) {
                *why = L"DSF 打开失败：" + utf8_to_wide(err);
                return false;
            }
            auto pb = std::make_unique<Playback>();
            pb->use_asio = true;
            pb->bits_mode = g.bits_mode;
    pb->first_output_channel = selected_first_output_channel();
            pb->native_dsd = true;
            pb->driver = dev;
            pb->rate.store(dsf->format().dsd_rate);
            pb->src_bits = 1;
            pb->src_rate = dsf->format().dsd_rate;
            pb->out_bits = 1;
            pb->out_rate = dsf->format().dsd_rate;
            pb->total_seconds = dsf->format().seconds();
            pb->dsf = std::move(dsf);
            // ★ native DSD 的无缝记账（2026-10-27）★ 少了这三行，预读会去开"第 0 首"
            pb->current_index = g.sel;
            g.transport.set_total_frames(pb->dsf->format().sample_count);
    pb->switch_ms.store(now_ms_steady());
    // 起播参数进日志：出了问题先看这一行（设备/模式/位深/SRC/端口）
    {
        std::wstring m = L"起播：第 " + std::to_wstring(index + 1) + L" 首｜";
        m += pb->use_asio ? L"ASIO" : L"WASAPI 独占";
        // 设备名要防越界：切曲复用路径上不一定有有效的下拉选中项
        {
            const int sel = static_cast<int>(SendMessageW(g.combo, CB_GETCURSEL, 0, 0));
            if (sel >= 0 && sel < static_cast<int>(g.devices.size())) {
                m += L"｜设备 " + g.devices[static_cast<std::size_t>(sel)].label;
            }
        }
        m += L"｜位深档 " + std::to_wstring(g.bits_mode);
        m += L"｜SRC 档 " + std::to_wstring(g.src_tier);
        if (pb->use_asio) {
            m += L"｜端口起始通道 " + std::to_wstring(pb->first_output_channel);
        }
        m += L"｜源 " + std::to_wstring(pb->src_rate) + L" Hz/" +
             std::to_wstring(pb->src_bits) + L" 位";
        log_line(m);
    }
            pb->worker = std::thread(worker_dsd_native, pb.get());
            g.pb = std::move(pb);
            return true;
        }
        auto pb = std::make_unique<Playback>();
        pb->use_asio = true;
        pb->bits_mode = g.bits_mode;
    pb->first_output_channel = selected_first_output_channel();   // 0 = 原路线
        pb->driver = dev;
        // ★ ASIO 的 SRC（2026-10-23 接通）★ 与 WASAPI 同一套 SrcStream、同一个目标率选择。
        //   以前这条路只把档位存进 cfg（界面写"未接通"）；现在真的按目标率驱动设备。
        //   DSD 不升频（1 位流不能重采样）⇒ 自报后直通。
        unsigned src_target = 0;
        if (src->is_dsd()) {
            if (g.src_tier > 0) { pb->src_note = L"DSD 不支持"; }
        } else if (g.src_tier > 0 && di >= 0 && di < static_cast<int>(g.devices.size())) {
            const SrcChoice sc = choose_src_for(g.devices[static_cast<std::size_t>(di)], src->rate());
            if (sc.on) { src_target = sc.rate; }
            pb->src_note = sc.note;
        }
        const unsigned play_rate = (src_target != 0) ? src_target : src->rate();
        pb->rate.store(play_rate);            // ★ 设备率（回调节拍与位置换算都用它）
        pb->src_bits = src->bits();
        pb->src_rate = src->rate();
        pb->out_bits = 32;                    // ASIO 路径固定 ASIOSTInt32LSB（实测回读）
        pb->out_valid_bits = (src->bits() > 32) ? 32 : src->bits();   // 24 位源左对齐进 32 容器 ⇒ 有效 24
        pb->out_rate = play_rate;
        pb->total_seconds = src->rate() == 0 ? 0.0
                                             : static_cast<double>(src->frame_count()) / static_cast<double>(src->rate());
        // SRC 流必须在 worker 起跑**之前**建好（worker 里只读指针）
        if (src_target != 0) {
            auto stream = std::make_unique<hrp::dsp::SrcStream>();
            hrp::dsp::ResamplerConfig cfg;
            cfg.in_rate = static_cast<double>(src->rate());
            cfg.out_rate = static_cast<double>(src_target);
            cfg.taps_per_phase = 160;
            cfg.attenuation_db = 160.0;
            cfg.phases = 0;
            std::string serr;
            if (!stream->prepare(cfg, src->channels(), 16384, &serr)) {
                *why = L"SRC 准备失败：" + utf8_to_wide(serr);
                return false;
            }
            pb->src_stream = std::move(stream);
        }
        // ★ 必须给 Source 设块长并预读 ★
        //   WASAPI 那条是 Engine::prepare() 做的；ASIO 这条自己驱动，漏了这一步就会：
        //   block_frames_=0 ⇒ prefetch 读到 0 ⇒ 判 EOF ⇒ fill 永远返回 0 ⇒ play_pcm 立刻"曲终"。
        //   实测现象：ASIOStart 成功、played 恒为 0 帧，状态栏只剩"步骤"信息。
        src->set_block_frames(8192);
        src->prefetch();
        pb->gain.configure(g.gain_db);
        pb->src = std::move(src);
        pb->current_index = g.sel;
        g.transport.set_total_frames(pb->src->frame_count());
    pb->switch_ms.store(now_ms_steady());
    // 起播参数进日志：出了问题先看这一行（设备/模式/位深/SRC/端口）
    {
        std::wstring m = L"起播：第 " + std::to_wstring(index + 1) + L" 首｜";
        m += pb->use_asio ? L"ASIO" : L"WASAPI 独占";
        // 设备名要防越界：切曲复用路径上不一定有有效的下拉选中项
        {
            const int sel = static_cast<int>(SendMessageW(g.combo, CB_GETCURSEL, 0, 0));
            if (sel >= 0 && sel < static_cast<int>(g.devices.size())) {
                m += L"｜设备 " + g.devices[static_cast<std::size_t>(sel)].label;
            }
        }
        m += L"｜位深档 " + std::to_wstring(g.bits_mode);
        m += L"｜SRC 档 " + std::to_wstring(g.src_tier);
        if (pb->use_asio) {
            m += L"｜端口起始通道 " + std::to_wstring(pb->first_output_channel);
        }
        m += L"｜源 " + std::to_wstring(pb->src_rate) + L" Hz/" +
             std::to_wstring(pb->src_bits) + L" 位";
        log_line(m);
    }
        pb->worker = std::thread(worker_asio, pb.get());
        g.pb = std::move(pb);
        return true;
    }

    auto pb = std::make_unique<Playback>();
    // ★ SRC：**先定目标率，再开设备** ★（用户口径 2026-10-23：界面上选 8×/auto 必须真的生效）
    //   以前界面只把档位存进 cfg，引擎里根本没有 SRC 级 ⇒ 选了没反应。
    //   DSD 不升频（1 位流不能重采样）⇒ 明确自报后直通。
    unsigned src_target = 0;
    if (src->is_dsd()) {
        if (g.src_tier > 0) { pb->src_note = L"DSD 不支持"; }
    } else if (g.src_tier > 0 && di >= 0 && di < static_cast<int>(g.devices.size())) {
        const SrcChoice sc = choose_src_for(g.devices[static_cast<std::size_t>(di)], src->rate());
        if (sc.on) { src_target = sc.rate; }
        pb->src_note = sc.note;
    }
    pb->sink = std::make_unique<hrp::player::WasapiSink>(dev, 100, static_cast<unsigned>(g.bits_mode), src->bits());
        if (src->is_dsd()) { pb->sink->set_dop(true); }   // DoP 载体必须 ≥24 位（审核 C7）
    pb->eng = std::make_unique<hrp::player::Engine>(*src, *pb->sink);
    if (src_target != 0) { pb->eng->set_src_target(src_target); }
    // ★ debug 级：先记"请求了什么"（2026-11-04 用户要求）★
    //   协商失败时日志里只有一句"设备准备失败"，看不出是位深还是采样率的问题；
    //   这一行给出请求本身（位深档/SRC 目标/源格式），与后面的失败原因对照即可定位。
    log_line(L"WASAPI 协商请求：位深档 " + std::to_wstring(g.bits_mode) + L"｜源 " +
             std::to_wstring(src->rate()) + L" Hz/" + std::to_wstring(src->bits()) +
             L" 位｜SRC 目标 " + std::to_wstring(src_target) + L" Hz");
    if (!pb->eng->prepare(0, &err)) {
        {
            std::wstring m = L"WASAPI 协商失败：" + utf8_to_wide(err);
            const std::string& nt = pb->sink->note();
            if (!nt.empty()) { m += L"｜库说明：" + utf8_to_wide(nt); }
            log_line(m);
        }
        *why = L"设备准备失败：" + utf8_to_wide(err);
        return false;
    }
    // 成功也记一条：实际协商到的容器/有效位/率 —— 这是"到底用了什么格式"的唯一记录
    {
        const hrp::io::OutputConfig& neg = pb->sink->output().negotiated();
        log_line(L"WASAPI 协商成功：容器 " + std::to_wstring(neg.bits) + L" 位｜有效 " +
                 std::to_wstring(neg.valid_bits == 0 ? neg.bits : neg.valid_bits) + L" 位｜" +
                 std::to_wstring(neg.sample_rate) + L" Hz｜" +
                 std::to_wstring(neg.channels) + L" ch");
    }
    pb->eng->set_gain(g.gain_db);
    if (!pb->eng->play(&err)) {
        *why = L"无法播放：" + utf8_to_wide(err);
        return false;
    }
    // ★ 设备率，不是源率 ★（2026-10-23 用户实测：WASAPI 开 SRC 后计时按倍率加速）
    //   位置 `pos` 来自 `Engine::transport().position_frames()`，那是**输出**帧数；
    //   以前这里存源率 ⇒ 352.8k 的输出帧 ÷ 44.1k，时间就走了 8 倍速。
    pb->rate.store(pb->sink->output().negotiated().sample_rate);
    pb->src_bits = src->bits();
    pb->src_rate = src->rate();
    {
        const hrp::io::OutputConfig& neg = pb->sink->output().negotiated();
        pb->out_bits = neg.bits;
        // ★ 有效位必须一起自报 ★（用户 2026-10-23 实测：位深=旁通、行 2 却显示 "24 -> 32"）
        //   32 是**容器**宽度，数据仍是 24 位有效（左对齐、低位补零，逐位不变）。只报容器会让人以为"升位了"。
        pb->out_valid_bits = (neg.valid_bits == 0) ? neg.bits : neg.valid_bits;
        pb->out_rate = neg.sample_rate;
    }
    pb->total_seconds = src->rate() == 0 ? 0.0
                                         : static_cast<double>(src->frame_count()) / static_cast<double>(src->rate());
    // ★ DSD 走 DoP（WASAPI 24 位载体）：暂停/预填必须是**合法 DoP 空帧** ★
    //   捕获裸指针是安全的：两者同属一个 Playback，且 sink 先于 src 析构（见结构体声明顺序）。
    if (src->is_dsd()) {
        hrp::player::Source* raw_src = src.get();
        pb->sink->set_idle([raw_src](hrp::dsp::ChannelBuffer& buf, std::size_t n) {
            return raw_src->idle_frames(buf, n);
        });
    }
    pb->src = std::move(src);
    pb->current_index = g.sel;
    pb->sink->set_cancel(&pb->stop);          // 取消标志指向**这个对象**的成员
    pb->switch_ms.store(now_ms_steady());
    // 起播参数进日志：出了问题先看这一行（设备/模式/位深/SRC/端口）
    {
        std::wstring m = L"起播：第 " + std::to_wstring(index + 1) + L" 首｜";
        m += pb->use_asio ? L"ASIO" : L"WASAPI 独占";
        // 设备名要防越界：切曲复用路径上不一定有有效的下拉选中项
        {
            const int sel = static_cast<int>(SendMessageW(g.combo, CB_GETCURSEL, 0, 0));
            if (sel >= 0 && sel < static_cast<int>(g.devices.size())) {
                m += L"｜设备 " + g.devices[static_cast<std::size_t>(sel)].label;
            }
        }
        m += L"｜位深档 " + std::to_wstring(g.bits_mode);
        m += L"｜SRC 档 " + std::to_wstring(g.src_tier);
        if (pb->use_asio) {
            m += L"｜端口起始通道 " + std::to_wstring(pb->first_output_channel);
        }
        m += L"｜源 " + std::to_wstring(pb->src_rate) + L" Hz/" +
             std::to_wstring(pb->src_bits) + L" 位";
        log_line(m);
    }
    pb->worker = std::thread(worker_loop, pb.get());
    g.transport = pb->eng->transport();
    g.pb = std::move(pb);
    return true;
}

// 停止：整对象移交后台线程释放。界面立刻"停止"，播放键等 `released` 变真才解锁。
void stop_playback() {
    if (!g.pb) { return; }
    auto flag = g.released;
    flag->store(false);
    auto* raw = g.pb.release();
    raw->stop.store(true);
    raw->pause.store(false);
    std::thread([raw, flag]() {
        // ★ 必须在这个线程里初始化 COM ★
        //   实测（2026-10-22）：不初始化就释放 IAudioClient，会留下没真正关掉的端点 ——
        //   表现是"停止一分钟后双击别的曲目 → 端点被别的程序占用"。
        const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        // 只碰 raw 与 flag（捕获的副本）：线程里**不读任何全局**
        // ★ 分步记日志（2026-11-06）★ 用户报"ASIO 切曲会崩"，日志最后一行直接指出崩在哪一步。
        log_line_utf8("停止/释放：等 worker 退出（mode=" +
                      std::string(raw->use_asio ? "ASIO" : (raw->native_dsd ? "DSD" : "WASAPI")) + "）");
        if (raw->worker.joinable()) { raw->worker.join(); }
        log_line_utf8("停止/释放：worker 已退出");
        if (raw->eng) {
            log_line_utf8("停止/释放：调用 eng->stop()（约 4 秒，驱动边界）");
            raw->eng->stop();
            log_line_utf8("停止/释放：eng->stop() 返回");
        }
        log_line_utf8("停止/释放：即将 delete Playback");
        delete raw;
        log_line_utf8("停止/释放：delete 完成");
        if (SUCCEEDED(hr)) { ::CoUninitialize(); }
        flag->store(true);
    }).detach();
    g.releasing = true;
    g.transport.set_loaded(false);
    g.transport.stop();
}

// ---------- 状态持久化（退出保存、启动恢复）----------
// 位置：**exe 同目录** `sp-gui-state.txt`（便携、无需权限；%APPDATA% 反而要多一层错误处理）。
// ★ 不保存暂停状态 ★ —— UiState 里没有该字段（见 src/core/include/hrp/state_store.hpp）。
std::string state_path() {
    wchar_t buf[MAX_PATH] = {};
    const DWORD n = ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf, n);
    const std::size_t slash = p.find_last_of(L'\\');
    if (slash != std::wstring::npos) { p = p.substr(0, slash + 1); }
    return hrp::core::wide_to_utf8((p + L"sp-gui.cfg").c_str());
}

void state_save() {
    hrp::player::UiState s;
    const int di = static_cast<int>(SendMessageW(g.combo, CB_GETCURSEL, 0, 0));
    if (di >= 0 && di < static_cast<int>(g.devices.size())) {
        s.device_label = hrp::core::wide_to_utf8(g.devices[static_cast<std::size_t>(di)].label.c_str());
        s.device_id = hrp::core::wide_to_utf8(g.devices[static_cast<std::size_t>(di)].id.c_str());
    }
    s.gain_db = g.gain_db;
    s.src_tier = g.src_tier;
    s.bits_mode = g.bits_mode;
    s.last_index = g.sel;
    if (g.sel >= 0 && g.sel < static_cast<int>(g.tracks.size())) {
        s.last_path = hrp::core::wide_to_utf8(g.tracks[static_cast<std::size_t>(g.sel)].path.c_str());
    }
    for (const Track& tr : g.tracks) { s.tracks.push_back(hrp::core::wide_to_utf8(tr.path.c_str())); }
    std::ofstream out(state_path(), std::ios::binary | std::ios::trunc);
    if (out) { out << hrp::player::state_serialize(s); }
}

void state_load() {
    std::ifstream in(state_path(), std::ios::binary);
    if (!in) {
        // 兼容旧名（升级用户）——读得到就照常恢复，下次保存自然写成 .cfg
        std::string old_path = state_path();
        const std::size_t dot = old_path.find_last_of('.');
        if (dot != std::string::npos) { old_path = old_path.substr(0, dot) + "-state.txt"; }
        in.open(old_path, std::ios::binary);
        if (!in) { return; }
    }
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const hrp::player::UiState s = hrp::player::state_parse(text);
    // 播放列表
    for (const std::string& p : s.tracks) { add_track(utf8_to_wide(p)); }
    sort_tracks_by_number();   // 按曲目号数值排（无前导零时字典序会错）
                refresh_list();
    // 声卡（按 label 匹配；找不到就保持默认并说明）
    if (!s.device_label.empty()) {
        for (std::size_t i = 0; i < g.devices.size(); ++i) {
            if (hrp::core::wide_to_utf8(g.devices[i].label.c_str()) == s.device_label) {
                SendMessageW(g.combo, CB_SETCURSEL, static_cast<WPARAM>(i), 0);
                // ★ 恢复配置选中的是 ASIO ⇒ 触发端口探测（2026-10-29）★
                //   程序设 CB_SETCURSEL **不会**发 CBN_SELCHANGE，所以必须显式调一次；
                //   否则恢复出来的 ASIO 设备会一直显示"（仅 ASIO）"、端口下拉不可用。
                on_device_changed();
                break;
            }
        }
    }
    // 音量 / SRC
    g.gain_db = s.gain_db;
    g.src_tier = s.src_tier;
    g.bits_mode = s.bits_mode;
    if (s.src_tier >= 0 && s.src_tier < 6) {
        SendMessageW(g.src, CB_SETCURSEL, static_cast<WPARAM>(s.src_tier), 0);
    }
    {
        // 0=旁通 / 1=auto / 16 / 24 / 32 ⇒ 下拉索引 0..4
        // 注意：旧 cfg 里的 bits_mode=0 原意是 auto，现在读作**旁通**（用户口径 2026-10-23 改了默认）
        const int k = (s.bits_mode == 1)    ? 1
                      : (s.bits_mode == 16) ? 2
                      : (s.bits_mode == 24) ? 3
  : (s.bits_mode == 32) ? 4
  : (s.bits_mode == 10024) ? 5
                                            : 0;
        if (g.bits != nullptr) { SendMessageW(g.bits, CB_SETCURSEL, static_cast<WPARAM>(k), 0); }
    }
    // 最后曲目（选中；**不恢复暂停/播放**）
    // ★ 优先按**路径**找回（2026-11-12）★ 列表现在会按曲目号排序，
    //   而 `last_index` 记的是上次的**位置**；两次顺序一变（新增文件、排序变化）位置就指错。
    //   路径是稳定标识，找不到时再退回位置。
    {
        int hit = -1;
        if (!s.last_path.empty()) {
            const std::wstring want = utf8_to_wide(s.last_path);
            for (std::size_t i = 0; i < g.tracks.size(); ++i) {
                if (g.tracks[i].path == want) { hit = static_cast<int>(i); break; }
            }
        }
        if (hit < 0 && s.last_index >= 0 && s.last_index < static_cast<int>(g.tracks.size())) {
            hit = s.last_index;
        }
        if (hit >= 0) {
            g.sel = hit;
            ListView_SetItemState(g.list, hit, LVIS_SELECTED | LVIS_FOCUSED,
                                  LVIS_SELECTED | LVIS_FOCUSED);
            g.transport.set_loaded(true);
        }
    }
    update_info_panels();
    InvalidateRect(g.vol, nullptr, TRUE);
}

// ---------- 音量：**竖推子 + 数值框**（用户口径三选一之"推子"；旋钮版本换掉本段即可） ----------
// 交互：滚轮 ±0.5 dB；按住推子拖动（0.1 dB 精度）；数值框只显示（不做键盘输入）。
// DSD：整块变灰且**不接受任何输入**（1 位流没有软件音量）。
constexpr double kGainMin = -60.0;
constexpr double kGainMax = 6.0;

struct VolGeom {
    RECT groove;   // 推子槽（细长条）
    RECT fader;    // 可点/可拖的区域（比槽宽，方便点中）
    RECT box;      // 数值框（**推子下面**，用户口径 2026-10-23）
    RECT scale;    // 共用刻度区（推子与电平表**之间**）
    RECT meter;    // 电平表区（刻度右边，与推子**等高、同刻度**）
};

VolGeom vol_geom(HWND h) {
    RECT rc{};
    GetClientRect(h, &rc);
    VolGeom geo{};
    const int pad = 8;
    const int title_h = 16;      // "音量"标题
    const int box_h = 22;        // 数值框高
    const int box_gap = 4;

    // ★ 布局（用户口径 2026-10-23）★
    //   左 = 推子，中 = **共用刻度**，右 = 电平表（三者同高、同一套 dB→y 映射）；
    //   数值框挪到**推子下面**；原来底部那行"滚轮 ±0.5 dB"提示删掉，把高度让给推子/电平表。
    geo.fader.left = rc.left + pad;
    geo.fader.right = geo.fader.left + 40;
    geo.fader.top = rc.top + title_h + 2;
    geo.fader.bottom = rc.bottom - pad - box_h - box_gap;
    if (geo.fader.bottom - geo.fader.top < 40) { geo.fader.bottom = geo.fader.top + 40; }

    const int cx = (geo.fader.left + geo.fader.right) / 2;
    geo.groove.left = cx - 5;
    geo.groove.right = cx + 5;
    geo.groove.top = geo.fader.top + 6;
    geo.groove.bottom = geo.fader.bottom - 6;
    if (geo.groove.bottom <= geo.groove.top) { geo.groove.bottom = geo.groove.top + 1; }

    // 共用刻度：夹在推子与电平表之间，两侧共用同一组刻线
    geo.scale.left = geo.fader.right + 2;
    geo.scale.right = geo.scale.left + 22;
    geo.scale.top = geo.groove.top;
    geo.scale.bottom = geo.groove.bottom;

    // 电平表：与推子**等高、等刻度**（同一 y_from_gain 映射 ⇒ 0 dBFS 正好落在推子的 0 dB 刻线上）
    geo.meter.left = geo.scale.right + 2;
    geo.meter.right = rc.right - pad;
    geo.meter.top = geo.groove.top;
    geo.meter.bottom = geo.groove.bottom;

    // 数值框：推子正下方
    geo.box.left = rc.left + pad;
    geo.box.right = geo.box.left + 62;
    if (geo.box.right > geo.meter.right) { geo.box.right = geo.meter.right; }
    geo.box.top = geo.fader.bottom + box_gap;
    geo.box.bottom = geo.box.top + box_h;
    return geo;
}

double gain_from_y(const VolGeom& gv, int y) {
    const int top = gv.groove.top;
    const int bot = gv.groove.bottom;
    if (bot <= top) { return 0.0; }
    double tt = static_cast<double>(bot - y) / static_cast<double>(bot - top);
    if (tt < 0.0) { tt = 0.0; }
    if (tt > 1.0) { tt = 1.0; }
    return kGainMin + tt * (kGainMax - kGainMin);
}

int y_from_gain(const VolGeom& gv, double db) {
    const double tt = (db - kGainMin) / (kGainMax - kGainMin);
    return gv.groove.bottom - static_cast<int>(tt * static_cast<double>(gv.groove.bottom - gv.groove.top));
}

// 界面上要显示的"当前电平"（dBFS）。DSD 一律不测：DoP 字与 DSD 字节不是音频样值。
double ui_peak_db(unsigned ch) {
    if (!g.pb || g.dsd_now) { return -200.0; }
    float db = -200.0F;
    if (g.pb->use_asio) {
        db = g.pb->meter.peak_db(ch);          // ASIO PCM：在 fill 里测的
    } else if (g.pb->eng) {
        db = g.pb->eng->level().peak_db(ch);   // WASAPI：Engine 里测的（增益之后）
    }
    return static_cast<double>(db);
}

// 峰值保持（用户口径 2026-10-26：峰值要**悬停**一段再落，原来 20 dB/s 等于没悬停）
//   · 出新峰值 ⇒ 顶上去，并**保持 1.2 秒不动**（悬停）；
//   · 悬停结束后按 12 dB/s 回落；步进用真实 dt，所以与刷新率无关。
constexpr double kHoldSeconds = 1.2;
constexpr double kHoldFallDbPerSec = 12.0;
double g_meter_hold_db[2] = {-200.0, -200.0};
DWORD g_meter_hold_until[2] = {0, 0};
DWORD g_meter_last_tick = 0;
void update_meter_hold() {
    const DWORD now = GetTickCount();
    const double dt = (g_meter_last_tick == 0) ? 0.0 : static_cast<double>(now - g_meter_last_tick) / 1000.0;
    g_meter_last_tick = now;
    for (unsigned ch = 0; ch < 2; ++ch) {
        const double db = ui_peak_db(ch);
        if (db > g_meter_hold_db[ch]) {
            g_meter_hold_db[ch] = db;             // 新峰值：顶上去并重新起算悬停
            g_meter_hold_until[ch] = now + static_cast<DWORD>(kHoldSeconds * 1000.0);
            continue;
        }
        if (now < g_meter_hold_until[ch]) { continue; }   // 悬停中：不动
        double held = g_meter_hold_db[ch] - kHoldFallDbPerSec * dt;
        if (held < -200.0) { held = -200.0; }
        g_meter_hold_db[ch] = held;
    }
}
void apply_gain(double db, bool fine) {
    if (g.dsd_now) { return; }                      // DSD：拒绝
    double v = fine ? std::round(db * 10.0) / 10.0 : std::round(db * 2.0) / 2.0;
    if (v > kGainMax) { v = kGainMax; }
    if (v < kGainMin) { v = kGainMin; }
    if (std::fabs(v) < 0.05) { v = 0.0; }           // 靠近 0 就吸附到 0（真旁通）
    g.gain_db = v;
    if (v == 0.0) {
        set_status(L"音量 0 dB（旁通）");
    } else {
        set_status(L"音量 " + num_w(v, 1) + L" dB");
    }
    InvalidateRect(g.vol, nullptr, TRUE);
    update_info_panels();
    set_status_vol();
}

LRESULT CALLBACK vol_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    static bool dragging = false;
    switch (msg) {
        case WM_MOUSEWHEEL: {
            if (g.dsd_now) { return 0; }
            const int delta = GET_WHEEL_DELTA_WPARAM(wp);
            apply_gain(g.gain_db + (delta > 0 ? 0.5 : -0.5), false);
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            // ★ 用户口径：双击推子把音量回 0（0 dB = 真旁通）★
            if (g.dsd_now) { return 0; }
            apply_gain(0.0, false);
            return 0;
        }
        case WM_LBUTTONDOWN: {
            if (g.dsd_now) { return 0; }
            const VolGeom vg = vol_geom(h);
            const int x = GET_X_LPARAM(lp);
            const int y = GET_Y_LPARAM(lp);
            POINT pt{x, y};
            if (PtInRect(&vg.fader, pt) != 0 || PtInRect(&vg.box, pt) != 0) {
                dragging = true;
                SetCapture(h);
                apply_gain(gain_from_y(vg, y), true);
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!dragging || g.dsd_now) { return 0; }
            const VolGeom vg = vol_geom(h);
            apply_gain(gain_from_y(vg, GET_Y_LPARAM(lp)), true);
            return 0;
        }
        case WM_LBUTTONUP: {
            if (dragging) { dragging = false; ReleaseCapture(); }
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(h, &ps);
            RECT rc{};
            GetClientRect(h, &rc);
            const bool dim = g.dsd_now;
            const VolGeom vg = vol_geom(h);
            update_meter_hold();   // 峰值保持按时间衰减（界面 100 ms 重画一次）

            // ★ 底跟面板一致 ★ 以前写死 250/243，和窗口的 COLOR_WINDOW 不同 ⇒ 一眼看出色差
            //   2026-10-22 起非播放列表区域统一 kPanelBg（240），这里直接用它，不要再写魔法数
            FillRect(dc, &rc, panel_brush());

            SetBkMode(dc, TRANSPARENT);
            // 标题
            SetTextColor(dc, dim ? RGB(160, 160, 160) : RGB(60, 60, 60));
            HFONT oldf = static_cast<HFONT>(SelectObject(dc, g.font));
            RECT tr{rc.left + 10, rc.top + 4, rc.right - 6, rc.top + 22};
            DrawTextW(dc, L"音量", -1, &tr, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

            // 槽
            HBRUSH groove = CreateSolidBrush(dim ? RGB(222, 222, 222) : RGB(226, 226, 226));
            FillRect(dc, &vg.groove, groove);
            DeleteObject(groove);

            // 刻度（0 / -6 / -12 / -24 / -48）——只画短横线 + 只给 0 画长线
            const int marks[5] = {0, -6, -12, -24, -48};
            HPEN pen = CreatePen(PS_SOLID, 1, dim ? RGB(205, 205, 205) : RGB(170, 170, 170));
            HGDIOBJ oldp = SelectObject(dc, pen);
            for (const int mdb : marks) {
                const int y = y_from_gain(vg, static_cast<double>(mdb));
                MoveToEx(dc, vg.scale.left, y, nullptr);
                LineTo(dc, vg.scale.left + (mdb == 0 ? 26 : 12), y);
            }
            SelectObject(dc, oldp);
            DeleteObject(pen);

            // 0 dB 基准线（旁通位置）：横贯槽 + 稍长，便于对准
            {
                const int zy = y_from_gain(vg, 0.0);
                HPEN zp = CreatePen(PS_SOLID, 1, dim ? RGB(200, 200, 200) : RGB(120, 120, 120));
                HGDIOBJ oldzp = SelectObject(dc, zp);
                MoveToEx(dc, vg.groove.left - 3, zy, nullptr);
                LineTo(dc, vg.meter.right, zy);   // 一直画到电平表右缘：它同时是电平表的满刻度线
                SelectObject(dc, oldzp);
                DeleteObject(zp);
            }

            if (!dim) {
                // 已填充部分（从底到当前值）
                const int y = y_from_gain(vg, g.gain_db);
                RECT filled = vg.groove;
                filled.top = y;
                HBRUSH fb = CreateSolidBrush(RGB(70, 130, 200));
                FillRect(dc, &filled, fb);
                DeleteObject(fb);
                // 手柄
                const int hh = 12;
                RECT kd{vg.fader.left, y - hh / 2, vg.fader.right, y + hh / 2};
                HBRUSH kb = CreateSolidBrush(RGB(245, 245, 245));
                FillRect(dc, &kd, kb);
                DeleteObject(kb);
                FrameRect(dc, &kd, static_cast<HBRUSH>(GetStockObject(GRAY_BRUSH)));
            }

            // 数值框
            HBRUSH bb = CreateSolidBrush(dim ? RGB(238, 238, 238) : RGB(255, 255, 255));
            FillRect(dc, &vg.box, bb);
            DeleteObject(bb);
            FrameRect(dc, &vg.box, dim ? static_cast<HBRUSH>(GetStockObject(LTGRAY_BRUSH))
                                       : static_cast<HBRUSH>(GetStockObject(GRAY_BRUSH)));
            SetTextColor(dc, dim ? RGB(150, 150, 150) : RGB(20, 20, 20));
            HFONT oldb = static_cast<HFONT>(SelectObject(dc, g.font_big));
            std::wstring val = dim ? L"—" : num_w(g.gain_db, 1);
            RECT vr = vg.box;
            vr.right -= 30;
            DrawTextW(dc, val.c_str(), -1, &vr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            RECT ur = vg.box;
            ur.left = ur.right - 28;
            SetTextColor(dc, dim ? RGB(170, 170, 170) : RGB(90, 90, 90));
            DrawTextW(dc, L"dB", -1, &ur, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dc, oldb);

            // ★ 电平表（用户口径 2026-10-23：与推子等高、共用刻度线）★
            //   映射与推子用**同一个 y_from_gain** ⇒ 0 dBFS 正好落在推子的 0 dB 刻线上，
            //   两边共用中间那组刻线。DSD 不测（DoP 字/DSD 字节不是音频样值）⇒ 空槽 + "DSD"。
            {
                const int bars = 2;
                const int bw = 9;
                const int bgap = 8;
                const int total = bars * bw + (bars - 1) * bgap;
                int x0 = vg.meter.left + ((vg.meter.right - vg.meter.left) - total) / 2;
                if (x0 < vg.meter.left) { x0 = vg.meter.left; }
                HBRUSH trough = CreateSolidBrush(dim ? RGB(232, 232, 232) : RGB(226, 226, 226));
                HBRUSH bar = CreateSolidBrush(RGB(70, 130, 200));
                HBRUSH hold_brush = CreateSolidBrush(dim ? RGB(190, 190, 190) : RGB(40, 40, 40));
                for (int ch = 0; ch < bars; ++ch) {
                    RECT slot{x0 + ch * (bw + bgap), vg.meter.top, x0 + ch * (bw + bgap) + bw,
                              vg.meter.bottom};
                    FillRect(dc, &slot, trough);
                    if (dim) { continue; }
                    const double db = ui_peak_db(static_cast<unsigned>(ch));
                    if (db > -60.0) {
                        RECT filled = slot;
                        filled.top = y_from_gain(vg, db);
                        if (filled.top < slot.top) { filled.top = slot.top; }
                        FillRect(dc, &filled, bar);
                    }
                    const double hold = g_meter_hold_db[ch];
                    if (hold > -60.0) {
                        const int hy = y_from_gain(vg, hold);
                        RECT hl{slot.left, hy - 1, slot.right, hy + 1};
                        if (hl.top < slot.top) { hl.top = slot.top; }
                        if (hl.bottom > slot.bottom) { hl.bottom = slot.bottom; }
                        FillRect(dc, &hl, hold_brush);
                    }
                }
                DeleteObject(hold_brush);
                DeleteObject(bar);
                DeleteObject(trough);
                if (dim) {
                    SetTextColor(dc, RGB(150, 150, 150));
                    RECT mr = vg.meter;
                    mr.left = x0;
                    mr.right = x0 + total;
                    DrawTextW(dc, L"DSD", -1, &mr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                }
            }
            SelectObject(dc, oldf);
            EndPaint(h, &ps);
            return 0;
        }
        default: break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// ---------- 布局 ----------
void layout(HWND hwnd) {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int W = rc.right - rc.left;
    const int H = rc.bottom - rc.top;
    const int m = 8;
    // ★ 第 1 行的"控件带"高度跟着下拉框的真实高度走 ★
    //   实测（2026-10-22，GetComboBoxInfo）：按钮 30 px、下拉框闭合框 20 px（rcItem T3 B17）。
    //   下拉框高度是**字体推出来的**，不是我们给的（CreateWindow 传 200 也没用）——
    //   所以在放大字体/高 DPI 的机器上它会变高，甚至超过 30 px。
    //   取 max(30, 下拉框高) 保证"永远不比下拉框矮"，再按各自高度居中，两种方向都不会错位。
    auto combo_closed_height = [](HWND h) -> int {
        COMBOBOXINFO ci{};
        ci.cbSize = sizeof(ci);
        if (::GetComboBoxInfo(h, &ci) == FALSE) { return 20; }
        const int hh = ci.rcItem.top + ci.rcItem.bottom;   // 闭合框上下边框对称
        return (hh > 0) ? hh : 20;
    };
    const int chan_h = combo_closed_height(g.src);   // 三个下拉框同字体 ⇒ 同高
    const int row1_inner = (chan_h > 30) ? chan_h : 30;
    const int row1_h = row1_inner + 2 * kPanelPad;   // 格子 = 控件带 + 上下留白
    const int row2_h = 158;
    const int row4_h = 22;

    // 子控件放进格子时四周缩进：1 px 给线框，其余是留白（见 kPanelPad 注释）
    auto inner = [](const RECT& c) {
        RECT r{c.left + kPanelPad, c.top + kPanelPad, c.right - kPanelPad, c.bottom - kPanelPad};
        return r;
    };

    // ---- 第 1 行格子：播放控制 + 设备下拉 + 刷新 + 位深 + SRC ----
    g_regions.toolbar = RECT{m, m, W - m, m + row1_h};
    const RECT tb = inner(g_regions.toolbar);

    // ★ 纵向居中（用户口径 2026-10-22）★
    //   实测（2026-10-22，GetComboBoxInfo）：按钮 30 px、下拉框闭合框 20 px，
    //   原来两者 top 对齐 ⇒ 下拉框中心比按钮中心高 5 px ≈ 30 的 17%，
    //   正是用户说的"下拉框比按钮和文字高了百分之十几"。现在按各自真实高度算偏移。
    auto center_y = [&](int ctrl_h) {
        return tb.top + (tb.bottom - tb.top - ctrl_h) / 2;
    };

    int x = tb.left + 4;
    const int bw = 34;
    auto place_btn = [&](HWND h) {
        MoveWindow(h, x, tb.top, bw, row1_inner, TRUE);
        x += bw + 4;
    };
    place_btn(g.btn_prev);
    place_btn(g.btn_play);
    place_btn(g.btn_pause);
    place_btn(g.btn_stop);
    place_btn(g.btn_next);
    // 最右：SRC（短）—— 用户口径：这一条缩短放右边
    const int src_w = 104;
    const int src_label_w = 36;
    const int src_x = tb.right - src_w;
    const int combo_y = center_y(chan_h);
    MoveWindow(g.label_src, src_x - src_label_w - 2, tb.top, src_label_w, row1_inner, TRUE);
    MoveWindow(g.src, src_x, combo_y, src_w, 200, TRUE);
    // 位深下拉（紧靠 SRC 左侧；用户口径：和 SRC 排在一起）
    const int bits_w = 76;
    const int bits_label_w = 38;
    const int bits_x = src_x - src_label_w - 2 - 8 - bits_w;
    MoveWindow(g.label_bits, bits_x - bits_label_w - 2, tb.top, bits_label_w, row1_inner, TRUE);
    MoveWindow(g.bits, bits_x, combo_y, bits_w, 200, TRUE);

    // 刷新按钮（在 SRC 左边）
    const int rescan_x = bits_x - bits_label_w - 2 - 8 - 58;
    MoveWindow(g.btn_rescan, rescan_x, tb.top, 58, row1_inner, TRUE);
    // ★ 设备下拉**缩短**，右半边留给端口下拉（2026-10-29 用户要求）★
    //   以前设备下拉吃掉中间全部宽度；现在按"设备 + 端口"两栏分，
    //   端口下拉只在 ASIO 时可用，非 ASIO 时显示"（仅 ASIO）"并禁用。
    const int label_w = 52;
    MoveWindow(g.label_out, x + 4, tb.top, label_w, row1_inner, TRUE);
    x += label_w + 6;
    const int combo_right = rescan_x - 8;
    // 两栏：设备 58%、空隙 8 px、端口 42%（端口名比设备名短，够用）
    const int port_w = ((combo_right - x) * 42) / 100;
    const int port_x = combo_right - port_w;
    const int combo_w = port_x - x - 8;
    MoveWindow(g.combo, x, combo_y, combo_w > 120 ? combo_w : 120,
               static_cast<int>(chan_h + 10 * 18), TRUE);
    // 端口下拉（同一行的右半边）
    MoveWindow(g.combo_port, port_x, combo_y, port_w > 90 ? port_w : 90,
               static_cast<int>(chan_h + 10 * 18), TRUE);

    // ---- 第 2 行：**曲目信息最大**、播放信息固定宽、音量窄（用户口径 2026-10-21）----
    const int y2 = m + row1_h + 6;
    const int gap = 10;
    const int vol_w = 172;
    // ★ 播放信息面板的宽度按**最长的一行**定（2026-10-22 实测，不是估的）★
    //   用 GDI 量 "输出   WASAPI 独占（DSD 走 DoP，176.4k 载体）"（Microsoft YaHei UI 12pt）
    //   = **387.9 px**；原来固定 340 ⇒ 这一行一直折行，"载体）"单独跑到下一行、后面各行错位。
    //   现在给 416（扣除内边距后约 402 px），最长行留 ~14 px 余量。
    const int play_w = 416;
    int track_w = W - 2 * m - vol_w - play_w - 2 * gap;
    if (track_w < 220) { track_w = 220; }
    g_regions.track = RECT{m, y2, m + track_w, y2 + row2_h};
    g_regions.play = RECT{m + track_w + gap, y2, m + track_w + gap + play_w, y2 + row2_h};
    g_regions.vol = RECT{m + track_w + gap + play_w + gap, y2,
                         m + track_w + gap + play_w + gap + vol_w, y2 + row2_h};
    const RECT rt = inner(g_regions.track);
    const RECT rp = inner(g_regions.play);
    const RECT rv = inner(g_regions.vol);
    // 两个信息面板是纯文字：再多让 4 px，否则第一行字贴在线框上看着像没画完
    const int tp = 4;
    MoveWindow(g.info_track, rt.left + tp, rt.top + tp, rt.right - rt.left - 2 * tp,
               rt.bottom - rt.top - 2 * tp, TRUE);
    MoveWindow(g.info_play, rp.left + tp, rp.top + tp, rp.right - rp.left - 2 * tp,
               rp.bottom - rp.top - 2 * tp, TRUE);
    MoveWindow(g.vol, rv.left, rv.top, rv.right - rv.left, rv.bottom - rv.top, TRUE);

    // ---- 第 3 行：Playlist 标签（左）+ 清空按钮（右）+ 播放列表 ----
    const int y3 = y2 + row2_h + 4;
    MoveWindow(g.label_play, m + 2, y3, 120, 18, TRUE);
    // 清空按钮贴在标签行右端（用户口径 2026-10-23：找个地方放个扫把）
    {
        const int cw = 78;
        const int ch = 20;
        const int btn_gap = 4;      // 不叫 gap：外层有个 gap = 10，-Wshadow 会报
        MoveWindow(g.btn_clear, W - m - cw, y3 - 1, cw, ch, TRUE);
        MoveWindow(g.btn_open, W - m - cw - btn_gap - cw, y3 - 1, cw, ch, TRUE);   // 打开文件夹在它左边
    }
    const int y3b = y3 + 20;
    const int h3 = H - y3b - row4_h - m - 2;
    MoveWindow(g.list, m, y3b, W - 2 * m, h3 > 40 ? h3 : 40, TRUE);

    // ---- 第 4 行：**整条状态栏**（用户口径：取消右下角音量格）----
    g_regions.status = RECT{m, H - row4_h - m / 2 - 1, W - m, H - m / 2 - 1};
    const RECT rs = inner(g_regions.status);
    MoveWindow(g.status, rs.left, rs.top, rs.right - rs.left, rs.bottom - rs.top, TRUE);
    if (g.status_vol != nullptr) { ShowWindow(g.status_vol, SW_HIDE); }
}

// ---------- 列表列宽随窗口调整 ----------
void size_columns() {
    RECT rc{};
    GetClientRect(g.list, &rc);
    const int total = rc.right - rc.left;
    const int w[6] = {54, 64, 70, total * 30 / 100, total * 34 / 100, 0};
    int used = 0;
    for (int i = 0; i < 5; ++i) {
        ListView_SetColumnWidth(g.list, i, w[i]);
        used += w[i];
    }
    const int last = total - used - 4;
    ListView_SetColumnWidth(g.list, 5, last > 80 ? last : 80);

    // ★ 列宽变了 ⇒ "专辑"列的省略位置也变了 ★
    //   只刷那一列（不重建列表），否则分盘专辑的 _cd1/_cd2 会一直按旧宽度被截断 ——
    //   而"看得出是第几张碟"正是这次拼接的意义。
    static int last_colw = -1;
    const int colw = static_cast<int>(SendMessageW(g.list, LVM_GETCOLUMNWIDTH, 3, 0));
    if (colw == last_colw) { return; }
    last_colw = colw;
    for (std::size_t i = 0; i < g.tracks.size(); ++i) {
        const std::wstring text = album_cell_text(g.tracks[i].album);
        ListView_SetItemText(g.list, static_cast<int>(i), 3, const_cast<wchar_t*>(text.c_str()));
    }
}

LRESULT CALLBACK main_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        // ★ 浅灰底 + 区域细线框（用户口径 2026-10-22）★
        //   为什么在 WM_ERASEBKGND 里整窗刷灰：面板、按钮、标签本来就都是 240 灰（见 kPanelBg 注释），
        //   唯一"白"的是窗口底；只要把窗口底也刷成 240，剩下的工作就只是画 1 px 框。
        //   返回 1 = 已经擦干净，系统别再刷一次（少一次闪烁）。
        case WM_ERASEBKGND: {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(reinterpret_cast<HDC>(wp), &rc, panel_brush());
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            // 背景也在这里刷一遍：WM_ERASEBKGND 只在"真的擦背景"时来，PrintWindow / WM_PRINTCLIENT
            // 这类路径不会来 —— 只靠擦背景会出现"某个路径下窗口一片白"的偶发现象。
            RECT client{};
            GetClientRect(hwnd, &client);
            FillRect(dc, &client, panel_brush());
            // 只画"格子边框"：子控件已经缩进 kPanelPad，最外那 1 px 缝就是线框的位置。
            // 播放列表**不画**（它自带 WS_EX_CLIENTEDGE 的凹陷边，且保持白底 —— 用户口径里它是例外）。
            const RECT* cells[5] = {&g_regions.toolbar, &g_regions.track, &g_regions.play,
                                    &g_regions.vol, &g_regions.status};
            for (const RECT* c : cells) {
                if (c->right <= c->left || c->bottom <= c->top) { continue; }
                RECT r = *c;
                FrameRect(dc, &r, panel_line_brush());
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        // 标签/信息/状态栏都是 STATIC：让它们的底跟面板一致，并且文字背景透明（否则字周围一圈白）
        case WM_CTLCOLORSTATIC: {
            HDC dc = reinterpret_cast<HDC>(wp);
            SetBkColor(dc, kPanelBg);
            SetBkMode(dc, TRANSPARENT);
            return reinterpret_cast<LRESULT>(panel_brush());
        }
        case WM_CREATE: {
            g.hwnd = hwnd;
            // 启动即写一行：让用户能确认"日志在工作"（否则出问题时先说"没有日志文件"）
            log_line(L"==== sp-gui 启动 ====");
            g.font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
            g.font_big = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                     OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                     DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
            g.font_mono = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                      FIXED_PITCH | FF_MODERN, L"Consolas");

            g.btn_prev = CreateWindowW(L"BUTTON", L"◀◀", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10,
                                       hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BTN_PREV)), nullptr,
                                       nullptr);
            // ★ ▶ / ❚❚ 用 BS_AUTOCHECKBOX | BS_PUSHLIKE 换来"按下"的外观，但有个副作用：
            //   系统会在点击后**自己**勾上/取消勾选，所以**每条处理路径都必须调 refresh_transport_ui()
            //   把状态按 Transport 回正**。2026-10-23 实测事故：没选中曲目时点 ▶ 失败后直接 return，
            //   结果按钮停在"已按下"而实际没播；反过来"在播却不显示按下"也是同一类漏刷新。
            g.btn_play = CreateWindowW(L"BUTTON", L"▶",
                                       WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | BS_PUSHLIKE, 0, 0, 10, 10,
                                       hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BTN_PLAY)), nullptr,
                                       nullptr);
            g.btn_pause = CreateWindowW(L"BUTTON", L"❚❚",
                                        WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | BS_PUSHLIKE, 0, 0, 10, 10,
                                        hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BTN_PAUSE)),
                                        nullptr, nullptr);
            g.btn_stop = CreateWindowW(L"BUTTON", L"■", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10,
                                       hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BTN_STOP)), nullptr,
                                       nullptr);
            g.btn_next = CreateWindowW(L"BUTTON", L"▶▶", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10,
                                       hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BTN_NEXT)), nullptr,
                                       nullptr);
            // ★ 自锁按钮 C ★（用户口径 2026-10-26）：外观与 ▶ 一样用 BS_AUTOCHECKBOX | BS_PUSHLIKE，
            //   点一下按下 = 开无缝，再点一下弹起 = 关。比复选框好看，也不占两行。
            g.combo = CreateWindowW(L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 0,
                                    0, 10, 200, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_COMBO_DEV)),
                                    nullptr, nullptr);
            // ★ 端口下拉（2026-10-29）★ 与设备下拉同一行、右半边；非 ASIO 时禁用
            //   为什么用 COMBOBOX 而不是只显示文字：用户要"在下拉中可选"。
            g.combo_port = CreateWindowW(L"COMBOBOX", L"",
                                        WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                                        0, 0, 10, 200, hwnd,
                                        reinterpret_cast<HMENU>(
                                            static_cast<INT_PTR>(ID_COMBO_PORT)),
                                        nullptr, nullptr);
            EnableWindow(g.combo_port, FALSE);
            g.btn_rescan = CreateWindowW(L"BUTTON", L"刷新", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10,
                                         hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BTN_RESCAN)), nullptr,
                                         nullptr);
            // 清空播放列表（扫把）。emoji 在默认 GUI 字体里不一定有字形 —— 实拍确认过再定文案。
            g.btn_clear = CreateWindowW(L"BUTTON", L"🧹 清空", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10,
                                        hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BTN_CLEAR)), nullptr,
                                        nullptr);
            // 打开文件夹（整个文件夹按规则加入播放列表）—— 用户口径 2026-10-23：放在"清空"旁边
            g.btn_open = CreateWindowW(L"BUTTON", L"📂 打开", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10,
                                       hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BTN_OPEN)), nullptr,
                                       nullptr);

            g.info_track = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 0, 10, 10, hwnd,
                                         reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_INFO_TRACK)), nullptr,
                                         nullptr);
            g.info_play = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 0, 10, 10, hwnd,
                                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_INFO_PLAY)), nullptr,
                                        nullptr);

            // 音量：自绘窗口 + 滚轮
            WNDCLASSW vc{};
            vc.style = CS_DBLCLKS;      // ★ 没有它系统根本不发 WM_LBUTTONDBLCLK ⇒ 双击回零永远不触发
            vc.lpfnWndProc = vol_proc;
            vc.hInstance = GetModuleHandleW(nullptr);
            vc.lpszClassName = L"SpVolumeBox";
            // ★ 音量区光标保持普通箭头（2026-10-27 用户口径：整块变手形没必要）★
            vc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            RegisterClassW(&vc);
            g.vol = CreateWindowW(L"SpVolumeBox", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, hwnd,
                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_VOL)), nullptr, nullptr);

            g.list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                                     WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                                     0, 0, 10, 10, hwnd,
                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_LIST)), nullptr, nullptr);
            ListView_SetExtendedListViewStyle(g.list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER |
                                                          LVS_EX_GRIDLINES);
            const wchar_t* heads[6] = {L"#", L"曲目号", L"时长", L"专辑", L"歌曲", L"艺术家"};
            for (int i = 0; i < 6; ++i) {
                LVCOLUMNW col{};
                col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
                col.pszText = const_cast<wchar_t*>(heads[i]);
                col.iSubItem = i;
                col.cx = 80;
                SendMessageW(g.list, LVM_INSERTCOLUMNW, static_cast<WPARAM>(i),
                             reinterpret_cast<LPARAM>(&col));
            }

            g.label_out = CreateWindowW(L"STATIC", L"Output:", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
                                         0, 0, 10, 10, hwnd, nullptr, nullptr, nullptr);
            g.label_src = CreateWindowW(L"STATIC", L"SRC:", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
                                         0, 0, 10, 10, hwnd, nullptr, nullptr, nullptr);
            g.bits = CreateWindowW(L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 0, 0,
                                   10, 200, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_COMBO_BITS)),
                                   nullptr, nullptr);
            {
                // 用户口径 2026-10-23：**加"旁通"并作为默认**（按源位深请求容器）
                // ★ 位深档位（2026-11-04 用户口径：只保留 "24 in 32"，取消 "16 in 32"）★
                //   含义是**容器固定 32 位、有效位 16 / 24**（数据左对齐补零）。
                //   为什么要它：MOTU 只收 DWORD 对齐的容器 —— 24 位容器（nBlockAlign=6）
                //   会被驱动拒绝，而 24-in-32 在 KS 层是接受的 ⇒ 24 位素材只能这样送。
                const wchar_t* modes[6] = {L"旁通", L"auto", L"16", L"24", L"32", L"24 in 32"};
                for (const wchar_t* m : modes) { SendMessageW(g.bits, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(m)); }
                SendMessageW(g.bits, CB_SETCURSEL, 0, 0);      // 0 = 旁通
            }
            g.label_bits = CreateWindowW(L"STATIC", L"位深:", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
                                         0, 0, 10, 10, hwnd, nullptr, nullptr, nullptr);
            g.src = CreateWindowW(L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 0, 0,
                                  10, 200, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_COMBO_SRC)),
                                  nullptr, nullptr);
            {
                const wchar_t* tiers[6] = {L"旁通", L"2×", L"4×", L"8×", L"16×", L"auto"};
                for (const wchar_t* s : tiers) {
                    SendMessageW(g.src, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s));
                }
                SendMessageW(g.src, CB_SETCURSEL, 0, 0);
            }
            g.label_play = CreateWindowW(L"STATIC", L"Playlist", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
                                          0, 0, 10, 10, hwnd, nullptr, nullptr, nullptr);
            // 状态栏：原来带 SS_SUNKEN，现在区域格子自己有一圈细线框 ⇒ 去掉凹陷边，避免双层线
            g.status = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 0, 10, 10,
                                      hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_STATUS)), nullptr,
                                      nullptr);
            // 状态栏右半：音量（foobar 把它放在状态栏右侧）
            g.status_vol = CreateWindowW(L"STATIC", L"0.0 dB 旁通", WS_CHILD | WS_VISIBLE | SS_RIGHT, 0, 0, 10, 10,
                                          hwnd, nullptr, nullptr, nullptr);

            for (HWND h : {g.label_out, g.label_src, g.label_bits, g.label_play, g.status, g.status_vol}) {
                SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g.font), TRUE);
            }
            for (HWND h : {g.info_track, g.info_play}) {
                SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g.font_big), TRUE);
            }
            for (HWND h : {g.btn_prev, g.btn_play, g.btn_pause, g.btn_stop, g.btn_next, g.btn_rescan, g.btn_clear,
                           g.btn_open, g.combo, g.src, g.bits}) {
                SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g.font), TRUE);
            }

            // 播放控制：
            // 三个键都可用；❚❚/■ 在未播放时由 refresh_transport_ui 置灰。
            // 上一曲/下一曲可用（列表非空时才有意义；空列表由处理器直接返回）

            EnableWindow(g.btn_pause, FALSE);
            EnableWindow(g.btn_stop, FALSE);
            // ★ 空格键要能在任何焦点下生效 ★
            //   列表/按钮/下拉会抢焦点，主窗口收不到 WM_KEYDOWN；这里子类化列表，
            //   把空格转成"播放/暂停切换"（按钮本身按空格就是点击它，属自然行为，不再拦）。
            SetWindowSubclass(g.list, [](HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) -> LRESULT {
                if (m == WM_KEYDOWN && w == VK_SPACE) {
                    on_space_key(GetParent(h));
                    return 0;
                }
                return DefSubclassProc(h, m, w, l);
            }, 1, 0);
            DragAcceptFiles(hwnd, TRUE);
            rescan_devices();
            // 启动时若默认设备就是 ASIO，先把端口探测起来（异步，不卡首帧）
            on_device_changed();
            sort_tracks_by_number();   // 按曲目号数值排（无前导零时字典序会错）
                refresh_list();
            update_info_panels();
            layout(hwnd);
            size_columns();
            return 0;
        }
        case WM_SIZE: {
            layout(hwnd);
            size_columns();
            return 0;
        }
        case WM_TIMER: {
            if (wp != 1) { return 0; }
            // 电平表要动：定时器每轮重画音量面板（只重画那个子窗口，代价可忽略）
            InvalidateRect(g.vol, nullptr, FALSE);
            // ★ 看门狗（2026-10-26 查"WASAPI 切曲卡死"）★
            //   worker 卡在某个 Win32 调用里时，界面只看到"播放中但数字不动"。
            //   这里把 sink 的当前阶段（wait / getbuffer / release）和信息面板之外的状态写进文件，
            //   卡超过 2 秒就把阶段名字显示到状态栏 —— 卡在哪一步，一眼就能看出来。
            if (g.pb && g.pb->sink) {
                const auto& out = g.pb->sink->output();
                const unsigned long long since = out.stage_ms();
                const unsigned long long now_ms = static_cast<unsigned long long>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
                if (since != 0 && now_ms > since + 2000) {
                    static std::FILE* dog = std::fopen("sp-gui-watchdog.txt", "w");
                    if (dog != nullptr) {
                        std::fprintf(dog, "stuck in %s for %llu ms; wr=%llu pos=%llu done=%d\n",
                                     out.stage_name(), now_ms - since,
                                     static_cast<unsigned long long>(g.pb->written.load()),
                                     static_cast<unsigned long long>(g.pb->pos.load()),
                                     g.pb->done.load() ? 1 : 0);
                        std::fflush(dog);
                    }
                    set_status(L"卡在 " + utf8_to_wide(out.stage_name()) + L" 已 " +
                               std::to_wstring((now_ms - since) / 1000) + L" 秒");
                }
            }
                                    // 释放中：显示倒计时，完成后解锁播放键
            if (g.releasing) {
                if (g.released->load()) {
                    g.releasing = false;
                    EnableWindow(g.btn_play, TRUE);
                    const int want = g.pending_index;
                    g.pending_index = -1;
                    if (want >= 0) {
                        // 排队的切曲：设备已释放，现在真正起播
                        g.sel = want;
                        ListView_SetItemState(g.list, want, LVIS_SELECTED | LVIS_FOCUSED,
                                              LVIS_SELECTED | LVIS_FOCUSED);
                        g.transport.set_loaded(true);
                        log_line(L"设备释放完成：重新起播曲目 " + std::to_wstring(want + 1));
                        std::wstring why;
                        if (!start_track(want, &why)) {
                            KillTimer(hwnd, 1);
                            set_status(L"无法播放：" + why);
                            refresh_transport_buttons();   // 只回正按钮：refresh_transport_ui 会把错误文字覆盖成"停止"
                            return 0;
                        }
                        refresh_transport_ui();
                        // ★ 起播成功必须把周期改回 40 ms ★（2026-10-26 用户实测：
                        //   "切到下一曲后电平表刷新变慢" —— 根因就是这里漏了这一步：
                        //   切曲时为了刷释放倒计时把周期压到 250 ms，起播后没人改回来，
                        //   于是电平表只剩 4 fps；按停止再播放走的是另一条路，所以正常。）
                        timer_playing();
                        return 0;                  // 定时器继续（新曲目播放中）
                    }
                    KillTimer(hwnd, 1);
                    set_status(L"停止");
                    refresh_transport_ui();
                }
                return 0;
            }
            if (!g.pb) { KillTimer(hwnd, 1); return 0; }
            if (g.pb->done.load()) {
                // ★ 可能损坏（审核 C4）：dr_flac 对 CRC 坏帧是"跳过继续"，只会表现为变短。
                //   这里把它显式说出来，别让用户以为"这首歌就这么长"。
                const bool damaged = g.pb->damaged.load();
                // ★ 先把结果/错误记下来再收尾 ★ 否则被后续状态覆盖，什么都看不到
                std::wstring last;
                {
                    std::lock_guard<std::mutex> lk(g.pb->info_mu);
                    last = g.pb->info;
                }
                KillTimer(hwnd, 1);
                log_line(L"曲终：开始自动切下一曲（当前曲目 " + std::to_wstring(g.sel + 1) +
                         L"，mode=" + std::wstring(g.pb->use_asio ? L"ASIO" :
                                                   (g.pb->native_dsd ? L"DSD" : L"WASAPI")) + L"）");
                // ★ 曲终自动前进到下一曲（**到列表末尾就停，不回头**）★
                //   2026-10-23 用户实测：以前算的是 `(sel + 1) % n` —— 单曲列表等于**无限循环**，
                //   而且界面上"没计时"（位置压根没更新，见下面那段注释），根本看不出在放第几遍。
                //   口径改成：有下一首就自动播；已经是最后一首 ⇒ 停在曲终，不回头。
                const int n = static_cast<int>(g.tracks.size());
                const int next = (g.sel < 0) ? 0 : (g.sel + 1);
                if (n > 0 && next < n) {
                    std::wstring w2;
                    if (switch_track_inplace(next, &w2)) {
                        g.sel = next;
                        ListView_SetItemState(g.list, next, LVIS_SELECTED | LVIS_FOCUSED,
                                              LVIS_SELECTED | LVIS_FOCUSED);
                        update_info_panels();
                        refresh_transport_ui();
                        timer_playing();          // 就地切换成功 ⇒ 仍是播放中，周期必须是 40 ms
                        return 0;
                    }
                    // ★ 就地复用为什么失败必须记下来（2026-11-06）★
                    //   用户实测：WASAPI 自动切下一首要停 5 秒以上（= 走了"释放重开"），
                    //   而手动点"下一曲"正常 —— 光看状态栏看不出原因，这里落盘。
                    log_line(L"曲终自动切曲：就地复用失败 ⇒ " + w2 + L"；改走释放重开（约 4 秒 + 起播）");
                    g.pending_index = next;
                    stop_playback();
                    timer_waiting();
                    set_status(last.empty() ? std::wstring(L"曲终：正在切到下一曲…")
                                            : (L"曲终：" + last + L"｜正在切到下一曲…"));
                    return 0;
                }
                // 最后一首播完 ⇒ 停止（不循环）
                g.pending_index = -1;
                stop_playback();
                timer_waiting();
                set_status(damaged
                                ? (last.empty() ? std::wstring(L"曲终：源提前结束（可能损坏）")
                                               : (L"曲终：" + last + L"｜源提前结束（可能损坏）"))
                                : (last.empty() ? std::wstring(L"曲终：已停止")
                                        : (L"曲终：" + last + L"｜已停止")));
                return 0;
            }
            // ★ 零帧看门狗（2026-10-27）★ 起播后 **6 秒**还一帧没送出去 ⇒ 这条切曲路没通，
            //   退回"释放 + 重开"（最多重试一次，避免死循环），并明确说出来。
            //   背景：用户实测过 WASAPI + FLAC 切下一曲后停在"播放中 | 已送出 0 帧"。`r`n            //   6 秒是"比最慢的正常起播（ASIO/native DSD 初始化）还长"的余量；native DSD 直接豁免。
            if (!g.releasing && g.pb && g.pb->written.load() == 0 && !g.pb->pause.load()) {
                const unsigned long long t0 = g.pb->switch_ms.load();
                const unsigned long long now2 = now_ms_steady();
                // ★ 6000 → 10000（2026-11-04）★
                //   切采样率时要先"预热 + 等硬件锁 PLL"约 3 秒，再加 init/createBuffers，
                //   6 秒窗口太贴边 —— 用户实测过"播放没有数据（已重开设备仍为 0 帧）⇒ 停止"。
                //   正常起播仍在 1 秒内，放宽不会掩盖真问题（真卡住 10 秒也一样报）。
                if (t0 != 0 && now2 > t0 + 10000 && !g.pb->native_dsd) {
                    const int cur = g.pb->current_index;
                    const bool retried = (g.zero_retry_index == cur && g.zero_retry_count >= 1);
                    if (!retried && cur >= 0) {
                        {   // 留证据：万一在你的机器上触发，这个文件能说明当时的状态
                            static std::FILE* f = std::fopen("sp-gui-zeroframes.txt", "a");
                            if (f != nullptr) {
                                std::fprintf(f, "zero frames: idx=%d rate=%u use_asio=%d native_dsd=%d "
                                                "written=%llu dir=%s\\n",
                                             cur, g.pb->rate.load(), g.pb->use_asio ? 1 : 0,
                                             g.pb->native_dsd ? 1 : 0,
                                             static_cast<unsigned long long>(g.pb->written.load()),
                                             hrp::core::wide_to_utf8(g.tracks[static_cast<std::size_t>(cur)].path.c_str()).c_str());
                                std::fflush(f);
                            }
                        }
                        log_line(L"看门狗：起播 10 秒仍 0 帧 ⇒ 改为重开设备重试（第 1 次）");
                        if (g.pb->sink) {
                            const auto& stt = g.pb->sink->output().stats();
                            log_line_utf8("看门狗现场：wait 超时 " + std::to_string(stt.timeouts) +
                                          " 次｜被设备唤醒 " + std::to_string(stt.wakes) +
                                          " 次｜等待取消 " + std::to_string(stt.cancelled) +
                                          " 次｜提交失败 " + std::to_string(stt.submit_failures) + " 次");
                        }
                        set_status(L"切曲后没有数据（0 帧）⇒ 改为重开设备重试");
                        g.zero_retry_index = cur;
                        g.zero_retry_count = 1;
                        g.pending_index = cur;   // 记住要播哪一首
                        stop_playback();
                        timer_waiting();
                        return 0;
                    }
                    if (retried) {
                        // 已经重开过一次还是 0 帧 ⇒ 别再自动折腾，明确报错
                        KillTimer(hwnd, 1);
                        log_line(L"看门狗：重开设备后仍 0 帧 ⇒ 停止");
                set_status(L"播放没有数据（已重开设备仍为 0 帧）⇒ 停止");
                        stop_playback();
                        timer_waiting();
                        return 0;
                    }
                }
            }
            // ★ 位置（秒）必须**先**算 ★（2026-10-23 用户实测：ASIO 下"时间"永远 0:00）
            //   以前这段写在 native DSD / ASIO 两个 early-return **之后** ⇒ 那两条路永远走不到这里，
            //   `pos_seconds` 一直是 0，界面就"没计时"。这里先算，各分支只管写状态栏。
            // ★ 暂停时**冻结**计时（2026-12-07 用户实测）★
            //   现象："暂停时内部计时器没有停；暂停超过曲目剩余时间还会自动切下一曲"。
            //   根因（两条）：
            //     ① WASAPI 的 pos 来自**设备播放位置**，而暂停期间我们仍在往设备提交静音
            //        ⇒ 设备位置继续前进 ⇒ 界面时间跟着走；
            //     ② `Engine::tick` 暂停分支里静音提交失败会 `return false`，
            //        而 false 的语义是"曲终" ⇒ worker 置 done ⇒ 自动切下一曲。
            //        （② 已在 engine.cc 修：暂停期提交失败只记饥饿，不再当曲终。）
            //   这里修 ①：暂停时整块跳过，保留暂停那一刻的 pos_seconds。
            if (g.pb->pause.load()) {
                // 什么都不做 —— 位置冻结在按暂停的那一刻
            } else {
                double secs_now = 0.0;
                if (g.pb->native_dsd) {
                    const std::uint64_t bytes = g.pb->written.load();
                    const unsigned br = g.pb->rate.load();
                    secs_now = br == 0 ? 0.0 : static_cast<double>(bytes) / (static_cast<double>(br) / 8.0);
                } else if (g.pb->use_asio) {
                    // ★ ASIO 用"**已送出**的输出帧 ÷ 设备率" ★（2026-10-23 实测）
                    //   不能用 pos：开了 SRC 之后 pos 是"取了多少源帧"，这条路上它并不跟着走
                    //   （实测 written 已 66 万帧、界面仍 0:00）；written 就是真正写进驱动、
                    //   按设备率在播的帧数，有无 SRC 都成立。
                    const unsigned rt_now = g.pb->rate.load();
                    secs_now = rt_now == 0 ? 0.0
                                           : static_cast<double>(g.pb->written.load()) / static_cast<double>(rt_now);
                } else {
                    const unsigned rt_now = g.pb->rate.load();
                    secs_now = rt_now == 0 ? 0.0 : static_cast<double>(g.pb->pos.load()) / static_cast<double>(rt_now);
                }
                g.pb->pos_seconds.store(secs_now);
            }
            if (g.pb->native_dsd) {
                std::wstring extra;
                {
                    std::lock_guard<std::mutex> lk(g.pb->info_mu);
                    extra = g.pb->info;
                }
                const std::uint64_t bytes = g.pb->written.load();
                // 每通道字节 / (DSD 位率 / 8) = 秒
                const double secs = g.pb->rate.load() == 0
                                        ? 0.0
                                        : static_cast<double>(bytes) / (static_cast<double>(g.pb->rate.load()) / 8.0);
                std::wstring s = L"DSD native 播放中｜已送出 " + std::to_wstring(bytes) + L" 字节/通道（" +
                                 num_w(secs, 1) + L" 秒）";
                if (g.pb->pause.load()) { s += L"（已暂停）"; }
                if (!extra.empty()) { s += L"｜" + extra; }
                set_status(s);
                update_info_panels();
                return 0;
            }
            if (g.pb->use_asio) {
                std::wstring extra;
                {
                    std::lock_guard<std::mutex> lk(g.pb->info_mu);
                    extra = g.pb->info;
                }
                const std::uint64_t wr_a = g.pb->written.load();
                std::wstring s = L"ASIO 播放中｜已送出 " + std::to_wstring(wr_a) + L" 帧";
                if (g.pb->pause.load()) { s += L"（已暂停）"; }
                if (!extra.empty()) { s += L"｜" + extra; }
                set_status(s);
                update_info_panels();
                return 0;
            }
            // ★ 位置（秒）已经在前面算过并写进 pos_seconds ★
            //   这里**不要再算一遍**：重复的那一段会把"无缝播放按段折算"的值覆盖掉
            //   （2026-10-26 实测：切曲后时间显示 0:03 而不是段内的 0:01）。
            const std::uint64_t wr = g.pb->written.load();
            const unsigned rt = g.pb->rate.load();
            const double pos = rt == 0 ? 0.0 : static_cast<double>(g.pb->pos.load()) / static_cast<double>(rt);
            if (g.pb->pause.load()) {
                set_status(L"已暂停｜已送出 " + std::to_wstring(wr) +
                           L" 帧（" + num_w(pos, 1) + L" 秒）｜空闲 " +
                           std::to_wstring(g.pb->idle.load()) + L" 帧");
            } else {
                set_status(L"播放中｜已送出 " + std::to_wstring(wr) + L" 帧（" + num_w(pos, 1) + L" 秒）");
            }
            update_info_panels();
            return 0;
        }
        case WM_KEYDOWN: {
            if (wp == VK_RETURN) {
                if (g.sel < 0 || g.releasing) { return 0; }
                std::wstring why;
                if (g.pb && switch_track_inplace(g.sel, &why)) {
                    timer_playing();
                    refresh_transport_ui();
                } else if (g.pb) {
                    stop_playback();
                    g.pending_index = g.sel;
                    set_status(L"切曲：释放设备中…");
                    timer_waiting();
                    refresh_transport_ui();
                } else if (!start_track(g.sel, &why)) {
                    set_status(L"无法播放：" + why);
                } else {
                    g.transport.set_loaded(true);
                    timer_playing();
                    refresh_transport_ui();
                }
                return 0;
            }
            // ★ 空格：未播放 ⇒ 开始；播放中 ⇒ 暂停；暂停 ⇒ 恢复（用户口径 2026-10-21）★
            if (wp == VK_SPACE) {
                on_space_key(hwnd);
                return 0;
            }
            break;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == ID_BTN_RESCAN) {
                rescan_devices();
                return 0;
            }
            // ★ 打开文件夹（用户口径 2026-10-23：放在"清空"旁边）★
            //   扫描规则与拖放**完全同一份**（hrp::player::scan_media_paths：文件按名正序、
            //   文件夹按名正序、含最多 2 层子目录），所以这里只做"选目录 + 调同一个函数"。
            if (id == ID_BTN_OPEN) {
                BROWSEINFOW bi{};
                bi.hwndOwner = hwnd;
                bi.lpszTitle = L"选择要加入播放列表的文件夹";
                bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
                PIDLIST_ABSOLUTE pidl = ::SHBrowseForFolderW(&bi);
                if (pidl == nullptr) {
                    set_status(L"已取消");
                    return 0;
                }
                wchar_t picked[MAX_PATH] = {};
                const bool got_path = (::SHGetPathFromIDListW(pidl, picked) != FALSE);
                ::CoTaskMemFree(pidl);
                if (!got_path) {
                    set_status(L"拿不到路径");
                    return 0;
                }
                const std::string root = hrp::core::wide_to_utf8(picked);
                const std::size_t before = g.tracks.size();
                for (const std::string& p : hrp::player::scan_media_paths({root})) {
                    add_track(utf8_to_wide(p));
                }
                sort_tracks_by_number();   // 按曲目号数值排（无前导零时字典序会错）
                refresh_list();
                const std::size_t added = g.tracks.size() - before;
                if (added == 0) {
                    set_status(L"打开文件夹：" + std::wstring(picked) +
                               L" 里没有媒体文件");
                } else {
                    set_status(L"新增 " + std::to_wstring(added) + L" 首：" +
                               std::wstring(picked) + L"）");
                }
                return 0;
            }
            // ★ 清空播放列表（扫把）★ 用户口径 2026-10-23。
            //   语义：这就是"把列表清掉"，所以**正在播放也一并停掉** —— 否则 g.sel 指向已不存在的行，
            //   曲终自动前进、切曲、信息面板都会指着空气。停止沿用全局规则（异步释放，约 4 秒）。
            if (id == ID_BTN_CLEAR) {
                if (g.tracks.empty()) {
                    set_status(L"播放列表已经是空的");
                    return 0;
                }
                const std::size_t n = g.tracks.size();
                const bool was_playing = (g.pb != nullptr);
                if (was_playing) {
                    stop_playback();
                    if (g.releasing) { timer_waiting(); } else { KillTimer(hwnd, 1); }
                }
                g.tracks.clear();
                g.sel = -1;
                g.pending_index = -1;          // 排队中的切曲也作废（列表空了，它没有目标）
                g.now_playing.clear();
                sort_tracks_by_number();   // 按曲目号数值排（无前导零时字典序会错）
                refresh_list();
                update_info_panels();
                refresh_transport_ui();
                set_status(L"已清空播放列表（" + std::to_wstring(n) + L" 首）" +
                           (was_playing ? L"；释放设备中…" : L""));
                return 0;
            }
            if (id == ID_BTN_PLAY || id == ID_BTN_PAUSE) {
                if (g.releasing) {
                    set_status(L"释放设备中…");
                    refresh_transport_ui();
                    return 0;
                }
                if (!g.pb) {
                    // ★ 没有焦点也能播：从第 1 首开始（用户口径 2026-10-23）★
                    //   以前直接 start_track(g.sel=-1) ⇒ "无法播放：没有选中的曲目"；
                    //   而空格键那条路早就做了同样的兜底，两条路必须一致。
                    if (g.sel < 0 && !g.tracks.empty()) {
                        g.sel = 0;
                        ListView_SetItemState(g.list, 0, LVIS_SELECTED | LVIS_FOCUSED,
                                              LVIS_SELECTED | LVIS_FOCUSED);
                        update_info_panels();
                    }
                    std::wstring why;
                    if (!start_track(g.sel, &why)) {
                        set_status(L"无法播放：" + why);
                        refresh_transport_buttons();   // 只回正按钮：否则错误文字被覆盖成"停止"
                        return 0;
                    }
                    g.transport.set_loaded(true);
                    timer_playing();
                } else {
                    g.pb->pause.store(!g.pb->pause.load());
                }
                refresh_transport_ui();
                return 0;
            }
            if (id == ID_BTN_PREV || id == ID_BTN_NEXT) {
                if (g.tracks.empty()) { return 0; }
                if (g.releasing) {
                    set_status(L"释放设备中…");
                    refresh_transport_ui();
                    return 0;
                }
                const int n = static_cast<int>(g.tracks.size());
                int idx = (g.sel < 0) ? 0 : g.sel;
                idx = (id == ID_BTN_NEXT) ? (idx + 1) % n : (idx - 1 + n) % n;
                if (g.pb) {
                    // ★ 先试**无间隙切曲**（不释放设备）★ 能复用就立刻起播，古典多轨可连放
                    std::wstring w2;
                    if (switch_track_inplace(idx, &w2)) {
                        g.sel = idx;
                        ListView_SetItemState(g.list, idx, LVIS_SELECTED | LVIS_FOCUSED,
                                              LVIS_SELECTED | LVIS_FOCUSED);
                        update_info_panels();
                        refresh_transport_ui();
                        return 0;
                    }
                    // 不能复用（格式变了/DSD/ASIO）⇒ 老路：释放后排队起播
                    stop_playback();
                    g.pending_index = idx;
                    set_status(L"切曲：释放设备中…");
                    timer_waiting();
                } else {
                    g.sel = idx;
                    ListView_SetItemState(g.list, idx, LVIS_SELECTED | LVIS_FOCUSED,
                                          LVIS_SELECTED | LVIS_FOCUSED);
                    g.transport.set_loaded(true);
                    std::wstring why;
                    if (!start_track(idx, &why)) {
                        set_status(L"无法播放：" + why);
                        refresh_transport_buttons();   // 只回正按钮：refresh_transport_ui 会把错误文字覆盖成"停止"
                        return 0;
                    }
                    timer_playing();
                }
                update_info_panels();
                refresh_transport_ui();
                return 0;
            }
            if (id == ID_BTN_STOP) {
                if (g.pb) {
                    stop_playback();
                    set_status(L"释放设备中…");
                    if (!g.releasing) { KillTimer(hwnd, 1); }
                    else { timer_waiting(); }   // 倒计时刷新
                    refresh_transport_ui();
                }
                return 0;
            }
            if (id == ID_COMBO_BITS && HIWORD(wp) == CBN_SELCHANGE) {
                const int k = static_cast<int>(SendMessageW(g.bits, CB_GETCURSEL, 0, 0));
                // 索引 0..4 → 旁通 / auto / 16 / 24 / 32
                // 索引 0..5 → 旁通 / auto / 16 / 24 / 32 / 24-in-32
                // 10024 是"32 容器 + 24 有效"的编码（见 WasapiSink 的注释）
                g.bits_mode = (k == 1)   ? 1
                              : (k == 2) ? 16
                              : (k == 3) ? 24
                              : (k == 4) ? 32
                              : (k == 5) ? 10024
                                        : 0;
                if (g.bits_mode == 0) {
                    set_status(L"位深：旁通");
                } else if (g.bits_mode == 10024) {
                    set_status(L"位深：24 in 32（32 位容器 / 24 位有效）");
                } else if (g.bits_mode == 1) {
                    set_status(L"位深：auto");
                } else {
                    set_status(L"位深：" + std::to_wstring(g.bits_mode) +
                               L" 位");
                }
                return 0;
            }
            if (id == ID_COMBO_SRC && HIWORD(wp) == CBN_SELCHANGE) {
                g.src_tier = static_cast<int>(SendMessageW(g.src, CB_GETCURSEL, 0, 0));
                const wchar_t* names[6] = {L"旁通", L"2×", L"4×", L"8×", L"16×", L"auto"};
                if (g.src_tier >= 0 && g.src_tier < 6) {
                    set_status(std::wstring(L"SRC 档位已选：") + names[g.src_tier] +
                               L"");
                }
                return 0;
            }
            if (id == ID_COMBO_DEV && HIWORD(wp) == CBN_SELCHANGE) {
                const int k = static_cast<int>(SendMessageW(g.combo, CB_GETCURSEL, 0, 0));
                if (k >= 0 && k < static_cast<int>(g.devices.size())) {
                    set_status(L"已选输出：" + g.devices[static_cast<std::size_t>(k)].label);
                }
                on_device_changed();   // ASIO ⇒ 异步探测端口；非 ASIO ⇒ 禁用端口下拉
                return 0;
            }
            if (id == ID_COMBO_PORT && HIWORD(wp) == CBN_SELCHANGE) {
                const int k = static_cast<int>(SendMessageW(g.combo_port, CB_GETCURSEL, 0, 0));
                if (k >= 0 && k < static_cast<int>(g.port_labels.size())) {
                    set_status(L"输出端口：" + g.port_labels[static_cast<std::size_t>(k)]);
                    update_info_panels();
                }
                return 0;
            }
            return 0;   // 其余 WM_COMMAND（按钮等）走下面的分支
        }
        case (WM_APP + 41): {   // 端口探测完成（payload 由探测线程 new 出来，这里接管）
            apply_port_probe(reinterpret_cast<std::vector<hrp::io::asio::AsioPortGroup>*>(wp));
            return 0;
        }
        case WM_NOTIFY: {
            const auto* n = reinterpret_cast<const NMHDR*>(lp);
            // ★ 只认 NM_DBLCLK，**不要**再收 LVN_ITEMACTIVATE ★
            //   实测（2026-10-22，临时探针把通知码写进窗口标题）：一条 WM_LBUTTONDBLCLK
            //   会让列表控件连发**两条**通知 —— t=4 ms `code=-3`（NM_DBLCLK）、
            //   t=54 ms `code=-114`（LVN_ITEMACTIVATE）。原来两个都收 ⇒ 整个双击分支跑两遍：
            //   第一遍起播、第二遍发现 g.pb 已在播放 ⇒ 走"不能就地切"的释放分支
            //   ⇒ 每次双击 DSD 曲目都要先空等驱动 4 秒（用户看到"设备正在释放中…"）。
            //   键盘回车在 WM_KEYDOWN 里单独处理，所以丢掉 LVN_ITEMACTIVATE 不损失功能。
            if (n != nullptr && n->idFrom == ID_LIST && n->code == NM_DBLCLK) {
                // ★ 双击 = 播放该曲目（用户口径：不管是否在播放状态）★
                const auto* act = reinterpret_cast<const NMITEMACTIVATE*>(lp);
                if (act->iItem >= 0) {
                    g.sel = act->iItem;
                    ListView_SetItemState(g.list, act->iItem, LVIS_SELECTED | LVIS_FOCUSED,
                                          LVIS_SELECTED | LVIS_FOCUSED);
                    if (g.releasing) { set_status(L"释放设备中…"); return 0; }
                    // ★ 正在播放时切曲：先试**就地切换**（不释放设备）★
                    //   以前这里直接 stop_playback() 再 start_track() ——
                    //   stop 把设备交给了后台线程释放，start 却在同一毫秒去抢同一个独占端点
                    //   ⇒ 必然失败，而且可能把端点留在"半开"状态（退出重进仍被占用）。
                    std::wstring why;
                    if (g.pb && switch_track_inplace(act->iItem, &why)) {
                        g.sel = act->iItem;
                        ListView_SetItemState(g.list, act->iItem, LVIS_SELECTED | LVIS_FOCUSED,
                                              LVIS_SELECTED | LVIS_FOCUSED);
                        timer_playing();
                        refresh_transport_ui();
                    } else if (g.pb) {
                        // 不能就地切（格式变了 / DSD / ASIO）⇒ 释放后由定时器起播
                        stop_playback();
                        g.pending_index = act->iItem;
                        set_status(L"切曲：释放设备中…");
                        timer_waiting();
                        refresh_transport_ui();
                    } else if (!start_track(act->iItem, &why)) {
                        set_status(L"无法播放：" + why);
                    } else {
                        g.transport.set_loaded(true);
                        timer_playing();
                        refresh_transport_ui();
                    }
                    update_info_panels();
                }
                return 0;
            }
            if (n != nullptr && n->idFrom == ID_LIST && n->code == LVN_ITEMCHANGED) {
                const auto* nv = reinterpret_cast<const NMLISTVIEW*>(lp);
                if ((nv->uChanged & LVIF_STATE) != 0u && (nv->uNewState & LVIS_SELECTED) != 0u) {
                    g.sel = nv->iItem;
                    g.transport.set_loaded(g.sel >= 0);
                    update_info_panels();
                }
                return 0;
            }
            break;
        }
        case WM_DROPFILES: {
            // ★ 拖放：文件或文件夹 ⇒ 展开成支持的媒体文件 ⇒ 按规则排序后追加 ★
            //   顺序规则在 hrp::player::scan_media_paths（有单测）：文件按文件名正序；
            //   文件夹按文件夹名正序、其内文件再按文件名正序；不递归子目录。
            HDROP drop = reinterpret_cast<HDROP>(wp);
            const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::string> roots;
            for (UINT i = 0; i < count; ++i) {
                const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                std::wstring w(len, L'\0');
                DragQueryFileW(drop, i, w.data(), len + 1);
                w.resize(len);
                roots.push_back(hrp::core::wide_to_utf8(w.c_str()));
            }
            DragFinish(drop);
            const std::size_t before = g.tracks.size();
            for (const std::string& p : hrp::player::scan_media_paths(roots)) {
                add_track(utf8_to_wide(p));
            }
            sort_tracks_by_number();   // 按曲目号数值排（无前导零时字典序会错）
                refresh_list();
            const std::size_t added = g.tracks.size() - before;
            set_status(L"拖入 " + std::to_wstring(count) + L" 项 ⇒ 新增 " + std::to_wstring(added) +
                       L" 首");
            return 0;
        }
        case WM_DESTROY: {
            KillTimer(hwnd, 1);
            if (g.pb) { stop_playback(); }
            // ★ 等释放**真的**完成（最多 20 s）★
            //   不等就退出，进程结束时设备可能仍被驱动占着 —— 现象就是"退出再进仍报端点被占用"。
            //   实测：WASAPI 释放要 ≈4 s，留 5 倍余量。
            for (int i = 0; i < 200 && !g.released->load(); ++i) { ::Sleep(100); }
            state_save();      // ★ 退出保存（不含暂停状态）★
            PostQuitMessage(0);
            return 0;
        }
        default: break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdline, int show) {
    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    // ★ UI 线程也要初始化 COM（2026-10-23）★
    //   以前只有"释放设备"的那条后台线程初始化了 COM。现在界面上要用 shell 的
    //   "选择文件夹"对话框（BIF_NEWDIALOGSTYLE 要求调用线程有 COM），所以在 UI 线程起一个 STA。
    //   返回 RPC_E_CHANGED_MODE 说明已经初始化过（MTA），不必回滚，也不要 CoUninitialize。
    const HRESULT hr_com = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    WNDCLASSW wc{};
    wc.lpfnWndProc = main_proc;
    wc.hInstance = inst;
    wc.lpszClassName = L"SimplePlayerGui";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;   // 背景在 WM_ERASEBKGND 里自己刷（面板灰），别让系统再刷一次白底
    // ★ 标题栏左上角 / Alt+Tab 的图标 ★（2026-10-23 用户实测"左上角没图标"）
    //   以前只把图标编进了 exe 资源，**从没设到窗口上** —— 资源管理器靠 exe 资源的第一个图标
    //   显示任务栏图标（所以那边看着是好的），但窗口的标题栏图标来自窗口类/WM_SETICON，
    //   没设就只剩一个通用的空白位图。大小两个都要给：标题栏用小图标，Alt+Tab 用大图标。
    const int cx_small = GetSystemMetrics(SM_CXSMICON);
    const int cy_small = GetSystemMetrics(SM_CYSMICON);
    const int cx_big = GetSystemMetrics(SM_CXICON);
    const int cy_big = GetSystemMetrics(SM_CYICON);
    // WNDCLASSW 只有 hIcon（hIconSm 是 WNDCLASSEXW 的）⇒ 大图标给窗口类，
    // 小图标在创建窗口后用 WM_SETICON(ICON_SMALL) 设（标题栏左上角用的就是它）。
    const HICON icon_big = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, cx_big,
                                                         cy_big, LR_DEFAULTCOLOR));
    const HICON icon_small = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                                                           cx_small, cy_small, LR_DEFAULTCOLOR));
    wc.hIcon = icon_big;
    RegisterClassW(&wc);

    // ★ 标题栏显示版本号（2026-12-31 用户口径）：原来是写死的"（M5）"。
    //   发布包里用**发布文件夹名**（package.ps1 经 -DSP_RELEASE_TAG 传入，与实际输出的
    //   release\<文件夹名> 一致）；开发构建（未传）回退到 SP_VERSION_STR（vX.Y）。
    const std::string title_ver = (SP_RELEASE_TAG[0] != '\0') ? std::string(SP_RELEASE_TAG)
                                                              : std::string(SP_VERSION_STR);
    const std::wstring win_title = std::wstring(L"SimplePlayer ") + utf8_to_wide(title_ver);
    HWND hwnd = CreateWindowExW(0, L"SimplePlayerGui",
                                win_title.c_str(),
                                // ★ 必须带 WS_CLIPCHILDREN ★（2026-10-22 实测事故）
                                //   父窗口在 WM_PAINT 里刷背景时，若没有这个样式，GDI **不**把子控件所在
                                //   区域排除掉 ⇒ 背景把 STATIC 的文字盖掉，而 STATIC 只在被 invalidate
                                //   时重画，于是"状态栏文字消失、其它面板文字时有时无"。
                                //   加了这个样式后父窗口只画到子控件之外，闪烁也少。
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, 1180,
                                720, nullptr, nullptr, inst, nullptr);
    if (hwnd == nullptr) { return 1; }
    // 标题栏左上角用的是**小图标**（ICON_SMALL）；大图标给 Alt+Tab / 任务栏切换器
    if (icon_small != nullptr) { SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon_small)); }
    if (icon_big != nullptr) { SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon_big)); }

    // 命令行上的文件进播放列表（标签由 add_track 读）
    if (cmdline != nullptr && cmdline[0] != L'\0') {
        std::wstring all(cmdline);
        std::size_t i = 0;
        while (i < all.size()) {
            if (all[i] == L'"') {
                const std::size_t j = all.find(L'"', i + 1);
                if (j == std::wstring::npos) { break; }
                add_track(all.substr(i + 1, j - i - 1));
                i = j + 1;
            } else if (all[i] == L' ') {
                ++i;
            } else {
                const std::size_t j = all.find(L' ', i);
                add_track(all.substr(i, (j == std::wstring::npos ? all.size() : j) - i));
                i = (j == std::wstring::npos) ? all.size() : j;
            }
        }
        sort_tracks_by_number();   // 按曲目号数值排（无前导零时字典序会错）
                refresh_list();
        if (!g.tracks.empty()) {
            g.sel = 0;
            ListView_SetItemState(g.list, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            update_info_panels();
        }
    }

    // 载入上次状态（若命令行已给文件，则播放列表以命令行为准，只恢复设备/音量/SRC/选中）
    state_load();
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (SUCCEEDED(hr_com)) { ::CoUninitialize(); }
    return static_cast<int>(msg.wParam);
}
