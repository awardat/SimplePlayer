// SimplePlayer GUI —— M5 的壳（第 1 片：布局 + 设备列表 + 音量控件 + 播放列表 + 状态栏）
//
// ★ 纪律（AGENTS §1）★：GUI **只是壳** —— 不得含任何音频/DSP 逻辑。
//   本文件只做：Windows 控件、布局、把用户动作变成"命令"（下一片接到引擎）。
//   DSD 变灰、音量步进这些是**界面规则**，不是 DSP；真正的增益在 hrp::dsp::GainStage 里。
//
// 依赖：user32 / gdi32 / comctl32（全是系统 DLL），**没有第三方库**。
//
// 第 1 片的范围（明确不做的）：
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
#include <commctrl.h>

#include <cmath>
#include <cwchar>
#include <cwctype>
#include <string>
#include <vector>

#include <hrp/asio_info.hpp>
#include <hrp/utf8_path.hpp>
#include <hrp/wasapi_pcm.hpp>

namespace {

using hrp::core::utf8_to_wide;

constexpr int ID_COMBO_DEV = 1001;
constexpr int ID_BTN_PREV = 1002;
constexpr int ID_BTN_PLAY = 1003;
constexpr int ID_BTN_STOP = 1004;
constexpr int ID_BTN_NEXT = 1005;
constexpr int ID_BTN_RESCAN = 1006;
constexpr int ID_VOL = 1007;
constexpr int ID_LIST = 1008;
constexpr int ID_INFO_TRACK = 1009;
constexpr int ID_INFO_PLAY = 1010;
constexpr int ID_STATUS = 1011;

// 一行的曲目（第 1 片由文件名推，下一片换成标签读取）
struct Track {
    std::wstring path;
    std::wstring playlist_no;   // 列表里的排序号
    std::wstring track_no;      // 标签里的曲目号（未知就给 "—"）
    std::wstring duration;      // 时长（未知给 "—"）
    std::wstring album;
    std::wstring title;
    std::wstring artist;
    bool is_dsd = false;        // .dsf ⇒ 音量要变灰
};

struct DeviceEntry {
    std::wstring label;      // 下拉里显示的文字
    std::wstring id;         // WASAPI 端点 id；ASIO 用注册表名
    bool asio = false;
};

struct App {
    HWND hwnd = nullptr;
    HWND combo = nullptr;
    HWND btn_prev = nullptr;
    HWND btn_play = nullptr;
    HWND btn_stop = nullptr;
    HWND btn_next = nullptr;
    HWND btn_rescan = nullptr;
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
    bool dsd_now = false;    // 当前曲目是 DSD ⇒ 音量变灰
    std::wstring status_text;
};

App g;

// ---------- 小工具 ----------
std::wstring num_w(double v, int decimals) {
    wchar_t buf[64] = {};
    std::swprintf(buf, 64, L"%.*f", decimals, v);
    return buf;
}

void set_status(const std::wstring& s) {
    g.status_text = s;
    if (g.status != nullptr) { SetWindowTextW(g.status, s.c_str()); }
}

void set_status_vol() {
    if (g.status_vol == nullptr) { return; }
    std::wstring s = num_w(g.gain_db, 1) + L" dB";
    if (g.gain_db == 0.0) { s += L" 旁通"; }
    if (g.dsd_now) { s = L"— dB（DSD）"; }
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

std::wstring parent_name(const std::wstring& path) {
    const std::size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) { return L"—"; }
    std::wstring dir = path.substr(0, slash);
    const std::size_t slash2 = dir.find_last_of(L"\\/");
    if (slash2 != std::wstring::npos) { dir = dir.substr(slash2 + 1); }
    return dir.empty() ? std::wstring(L"—") : dir;
}

bool ends_with_dsf(const std::wstring& path) {
    if (path.size() < 4) { return false; }
    std::wstring tail = path.substr(path.size() - 4);
    for (wchar_t& c : tail) { c = static_cast<wchar_t>(::towlower(c)); }
    return tail == L".dsf";
}

// 文件名开头的数字 ⇒ 曲目号（只是第 1 片的占位；标签读取在下一片）
std::wstring leading_number(const std::wstring& s) {
    std::size_t i = 0;
    while (i < s.size() && s[i] == L' ') { ++i; }
    std::wstring out;
    while (i < s.size() && s[i] >= L'0' && s[i] <= L'9') { out.push_back(s[i]); ++i; }
    return out.empty() ? std::wstring(L"—") : out;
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
    set_status(L"设备 " + std::to_wstring(g.devices.size()) + L" 个 | 播放未接通（第 1 片）");
}

// ---------- 播放列表 ----------
void add_track(const std::wstring& path) {
    Track t;
    t.path = path;
    t.playlist_no = std::to_wstring(g.tracks.size() + 1);
    const std::wstring name = stem(path);
    t.track_no = leading_number(name);
    t.duration = L"—";
    t.album = parent_name(path);
    t.title = name;
    t.artist = L"—";
    t.is_dsd = ends_with_dsf(path);
    g.tracks.push_back(t);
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
        const wchar_t* cells[5] = {t.track_no.c_str(), t.duration.c_str(), t.album.c_str(), t.title.c_str(),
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

// ---------- 行 2 的文字 ----------
void update_info_panels() {
    if (g.sel >= 0 && g.sel < static_cast<int>(g.tracks.size())) {
        const Track& t = g.tracks[static_cast<std::size_t>(g.sel)];
        std::wstring s;
        s += L"曲目   " + t.playlist_no + L" / " + std::to_wstring(g.tracks.size()) + L"\r\n";
        s += L"曲目号 " + t.track_no + L"\r\n";
        s += L"专辑   " + elide(t.album, 26) + L"\r\n";
        s += L"歌曲   " + elide(t.title, 26) + L"\r\n";
        s += L"艺术家 " + t.artist + L"\r\n";
        s += L"时长   " + t.duration;
        SetWindowTextW(g.info_track, s.c_str());

        std::wstring p;
        p += L"格式   " + std::wstring(t.is_dsd ? L"DSF（DSD 原样直送）" : L"PCM") + L"\r\n";
        p += L"输出   " + std::wstring(t.is_dsd ? L"ASIO（native DSD）" : L"WASAPI 独占") + L"\r\n";
        p += L"时间   00:00 / —:—\r\n";
        p += L"状态   未播放（第 1 片：引擎未接通）\r\n";
        p += L"音量   " + (t.is_dsd ? std::wstring(L"—（DSD 不支持软件音量）")
                                    : (num_w(g.gain_db, 1) + L" dB" + (g.gain_db == 0.0 ? L"（旁通）" : L"")));
        SetWindowTextW(g.info_play, p.c_str());
    } else {
        SetWindowTextW(g.info_track, L"（未选择曲目）");
        SetWindowTextW(g.info_play, L"（未选择曲目）");
    }
    g.dsd_now = (g.sel >= 0 && g.sel < static_cast<int>(g.tracks.size()) &&
                 g.tracks[static_cast<std::size_t>(g.sel)].is_dsd);
    InvalidateRect(g.vol, nullptr, TRUE);
    set_status_vol();
}

// ---------- 音量控件（滚轮 + 自绘） ----------
LRESULT CALLBACK vol_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wp);
            if (g.dsd_now) {                       // ★ 播放 DSD 时音量变灰、滚轮无效 ★
                set_status(L"DSD 是 1 位流：软件音量需要重调制，本项目不做 ⇒ 请在后端调音量");
                return 0;
            }
            const double step = (delta > 0 ? 0.5 : -0.5) * (static_cast<double>(delta) / WHEEL_DELTA);
            double v = g.gain_db + step;
            if (v > 6.0) { v = 6.0; }
            if (v < -60.0) { v = -60.0; }
            g.gain_db = v;
            if (g.gain_db == 0.0) {
                set_status(L"音量 0 dB = **旁通**（不进入增益级，样值逐位不变）");
            } else {
                set_status(L"音量 " + num_w(g.gain_db, 1) + L" dB（下一块生效；有效位损失 ≈ " +
                           num_w(std::fabs(g.gain_db) / 6.0206, 1) + L" 位）");
            }
            InvalidateRect(h, nullptr, TRUE);
            update_info_panels();
            set_status_vol();
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(h, &ps);
            RECT rc{};
            GetClientRect(h, &rc);
            const bool dim = g.dsd_now;
            // 底
            HBRUSH bg = CreateSolidBrush(dim ? RGB(240, 240, 240) : RGB(250, 250, 250));
            FillRect(dc, &rc, bg);
            DeleteObject(bg);
            // 中间那条"刻度"
            const int pad = 10;
            const int bar_h = 10;
            RECT bar{rc.left + pad, rc.top + (rc.bottom - rc.top) / 2, rc.right - pad,
                     rc.top + (rc.bottom - rc.top) / 2 + bar_h};
            HBRUSH empty = CreateSolidBrush(dim ? RGB(215, 215, 215) : RGB(225, 225, 225));
            FillRect(dc, &bar, empty);
            DeleteObject(empty);
            if (!dim) {
                // -60…+6 映射到宽度；0 dB 处画一条标记（旁通位置）
                const double frac = (g.gain_db + 60.0) / 66.0;
                RECT fillr = bar;
                fillr.right = bar.left + static_cast<LONG>(static_cast<double>(bar.right - bar.left) * frac);
                HBRUSH fg = CreateSolidBrush(RGB(70, 130, 200));
                FillRect(dc, &fillr, fg);
                DeleteObject(fg);
                const double zero_frac = 60.0 / 66.0;
                const int zx = bar.left + static_cast<int>(static_cast<double>(bar.right - bar.left) * zero_frac);
                RECT zl{zx, bar.top - 4, zx + 1, bar.bottom + 4};
                HBRUSH zb = CreateSolidBrush(RGB(40, 40, 40));
                FillRect(dc, &zl, zb);
                DeleteObject(zb);
            }
            // 文字
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, dim ? RGB(150, 150, 150) : RGB(20, 20, 20));
            HFONT old = static_cast<HFONT>(SelectObject(dc, g.font));
            std::wstring text;
            if (dim) {
                text = L"音量 —（DSD 不支持软件音量）";
            } else {
                text = L"音量  " + num_w(g.gain_db, 1) + L" dB";
                if (g.gain_db == 0.0) { text += L"（旁通）"; }
            }
            RECT tr = rc;
            tr.left += pad;
            tr.top = bar.bottom + 6;
            DrawTextW(dc, text.c_str(), -1, &tr, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
            RECT hr = rc;
            hr.left += pad;
            hr.bottom = bar.top - 6;
            DrawTextW(dc, L"滚轮调节（0.5 dB/格）", -1, &hr, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dc, old);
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
    const int row1_h = 30;
    const int row2_h = 142;
    const int row4_h = 22;

    // 第 1 行：播放控制 + 设备下拉 + 刷新
    int x = m;
    const int bw = 34;
    auto place_btn = [&](HWND h) {
        MoveWindow(h, x, m, bw, row1_h, TRUE);
        x += bw + 4;
    };
    place_btn(g.btn_prev);
    place_btn(g.btn_play);
    place_btn(g.btn_stop);
    place_btn(g.btn_next);
    // "Output:" 标签 + 设备下拉 + 刷新按钮
    const int label_w = 52;
    MoveWindow(g.label_out, x + 4, m + 6, label_w, 20, TRUE);
    x += label_w + 6;
    const int combo_w = W - x - m - 64;
    MoveWindow(g.combo, x, m, combo_w > 120 ? combo_w : 120, 220, TRUE);
    MoveWindow(g.btn_rescan, W - m - 58, m, 58, row1_h, TRUE);

    // 第 2 行
    const int y2 = m + row1_h + 6;
    const int third = W / 3;
    MoveWindow(g.info_track, m, y2, third - 2 * m, row2_h, TRUE);
    MoveWindow(g.info_play, m + third, y2, third - 2 * m, row2_h, TRUE);
    MoveWindow(g.vol, m + 2 * third, y2, W - (m + 2 * third) - m, row2_h, TRUE);

    // 第 3 行：Playlist 标签 + 播放列表
    const int y3 = y2 + row2_h + 4;
    MoveWindow(g.label_play, m, y3, 120, 18, TRUE);
    const int y3b = y3 + 20;
    const int h3 = H - y3b - row4_h - m;
    MoveWindow(g.list, m, y3b, W - 2 * m, h3 > 40 ? h3 : 40, TRUE);

    // 第 4 行：状态栏（左：格式/时间；右：音量）
    const int vol_w = 110;
    MoveWindow(g.status, m, H - row4_h - m / 2, W - 2 * m - vol_w - 6, row4_h, TRUE);
    MoveWindow(g.status_vol, W - m - vol_w, H - row4_h - m / 2, vol_w, row4_h, TRUE);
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
}

LRESULT CALLBACK main_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            g.hwnd = hwnd;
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
            g.btn_play = CreateWindowW(L"BUTTON", L"▶", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 0, 0, 10, 10,
                                       hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BTN_PLAY)), nullptr,
                                       nullptr);
            g.btn_stop = CreateWindowW(L"BUTTON", L"■", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10,
                                       hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BTN_STOP)), nullptr,
                                       nullptr);
            g.btn_next = CreateWindowW(L"BUTTON", L"▶▶", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10,
                                       hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BTN_NEXT)), nullptr,
                                       nullptr);
            g.combo = CreateWindowW(L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 0,
                                    0, 10, 200, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_COMBO_DEV)),
                                    nullptr, nullptr);
            g.btn_rescan = CreateWindowW(L"BUTTON", L"刷新", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10,
                                         hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BTN_RESCAN)), nullptr,
                                         nullptr);

            g.info_track = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 0, 10, 10, hwnd,
                                         reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_INFO_TRACK)), nullptr,
                                         nullptr);
            g.info_play = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 0, 10, 10, hwnd,
                                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_INFO_PLAY)), nullptr,
                                        nullptr);

            // 音量：自绘窗口 + 滚轮
            WNDCLASSW vc{};
            vc.lpfnWndProc = vol_proc;
            vc.hInstance = GetModuleHandleW(nullptr);
            vc.lpszClassName = L"SpVolumeBox";
            vc.hCursor = LoadCursorW(nullptr, IDC_HAND);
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

            g.label_out = CreateWindowW(L"STATIC", L"Output:", WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 0, 10, 10,
                                         hwnd, nullptr, nullptr, nullptr);
            g.label_play = CreateWindowW(L"STATIC", L"Playlist", WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 0, 10, 10,
                                          hwnd, nullptr, nullptr, nullptr);
            g.status = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_SUNKEN, 0, 0, 10, 10,
                                      hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_STATUS)), nullptr,
                                      nullptr);
            // 状态栏右半：音量（foobar 把它放在状态栏右侧）
            g.status_vol = CreateWindowW(L"STATIC", L"0.0 dB 旁通", WS_CHILD | WS_VISIBLE | SS_RIGHT, 0, 0, 10, 10,
                                          hwnd, nullptr, nullptr, nullptr);

            for (HWND h : {g.label_out, g.label_play, g.status, g.status_vol}) {
                SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g.font), TRUE);
            }
            for (HWND h : {g.info_track, g.info_play}) {
                SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g.font_big), TRUE);
            }
            for (HWND h : {g.btn_prev, g.btn_play, g.btn_stop, g.btn_next, g.btn_rescan, g.combo}) {
                SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g.font), TRUE);
            }

            // 第 1 片：播放控制**未接通**（引擎未抽出），先把按钮置灰并说明
            for (HWND h : {g.btn_prev, g.btn_play, g.btn_stop, g.btn_next}) { EnableWindow(h, FALSE); }

            rescan_devices();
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
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == ID_BTN_RESCAN) {
                rescan_devices();
                return 0;
            }
            if (id == ID_COMBO_DEV && HIWORD(wp) == CBN_SELCHANGE) {
                const int k = static_cast<int>(SendMessageW(g.combo, CB_GETCURSEL, 0, 0));
                if (k >= 0 && k < static_cast<int>(g.devices.size())) {
                    set_status(L"已选输出：" + g.devices[static_cast<std::size_t>(k)].label);
                }
                return 0;
            }
            return 0;
        }
        case WM_NOTIFY: {
            const auto* n = reinterpret_cast<const NMHDR*>(lp);
            if (n != nullptr && n->idFrom == ID_LIST && n->code == LVN_ITEMCHANGED) {
                const auto* nv = reinterpret_cast<const NMLISTVIEW*>(lp);
                if ((nv->uChanged & LVIF_STATE) != 0u && (nv->uNewState & LVIS_SELECTED) != 0u) {
                    g.sel = nv->iItem;
                    update_info_panels();
                }
                return 0;
            }
            break;
        }
        case WM_DESTROY: {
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

    WNDCLASSW wc{};
    wc.lpfnWndProc = main_proc;
    wc.hInstance = inst;
    wc.lpszClassName = L"SimplePlayerGui";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(0, L"SimplePlayerGui",
                                L"SimplePlayer（M5 第 1 片：界面骨架；播放未接通）",
                                WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1180, 720, nullptr, nullptr,
                                inst, nullptr);
    if (hwnd == nullptr) { return 1; }

    // 命令行上的文件进播放列表（第 1 片只填文件名推出来的字段）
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
        refresh_list();
        if (!g.tracks.empty()) {
            g.sel = 0;
            ListView_SetItemState(g.list, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            update_info_panels();
        }
    }

    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}
