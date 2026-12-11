// mic-aec for Windows: Win32 GUI around WinEngine.
#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>

#include "wasapi_engine.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

const wchar_t kClass[] = L"MicAecWindow";
const wchar_t kTitle[] = L"Echo-Cancelled Mic";
const wchar_t kRegKey[] = L"Software\\mic-aec";
const wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t kCableUrl[] = L"https://vb-audio.com/Cable/";

constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT WM_SHOW_ME = WM_APP + 2;

enum {
    ID_MIC = 100, ID_SPK, ID_OUT, ID_REFRESH, ID_CABLE_LINK, ID_AEC, ID_NS, ID_GAIN, ID_AGC, ID_HPF,
    ID_AUTOSTART, ID_TRAY, ID_START, ID_TIMER,
    ID_MENU_OPEN = 200, ID_MENU_AEC, ID_MENU_QUIT,
};

// ---------------------------------------------------------------- registry

DWORD reg_dword(const wchar_t* name, DWORD def) {
    DWORD v = def, size = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, kRegKey, name, RRF_RT_REG_DWORD, nullptr, &v, &size) != ERROR_SUCCESS) return def;
    return v;
}

void set_reg_dword(const wchar_t* name, DWORD v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, name, REG_DWORD, &v, sizeof(v));
}

std::wstring reg_str(const wchar_t* key, const wchar_t* name) {
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS) return {};
    std::wstring s(size / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ, nullptr, s.data(), &size) != ERROR_SUCCESS) return {};
    s.resize(wcslen(s.c_str()));
    return s;
}

void set_reg_str(const wchar_t* key, const wchar_t* name, const std::wstring& v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, key, name, REG_SZ, v.c_str(), DWORD((v.size() + 1) * sizeof(wchar_t)));
}

std::wstring exe_path() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return buf;
}

bool autostart_enabled() { return !reg_str(kRunKey, L"mic-aec").empty(); }

void set_autostart(bool on) {
    if (on) set_reg_str(kRunKey, L"mic-aec", L"\"" + exe_path() + L"\" --hidden");
    else RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, L"mic-aec");
}

// ---------------------------------------------------------------- window

struct App {
    HINSTANCE inst;
    HWND wnd = nullptr;
    HFONT font = nullptr;
    HICON icon = nullptr, icon_small = nullptr;
    double scale = 1;
    UINT taskbar_created = 0;
    bool tray_added = false;

    HWND mic, spk, out, cable_hint, cable_link, aec, ns, gain, gain_label, agc, hpf;
    HWND meter[3], meter_label[3], delay, reduce, status, autostart, to_tray, start;

    std::vector<AudioDevice> mic_devs, spk_devs, out_devs;  // parallel to combo items (mic/spk: item 0 = default)
    WinEngine engine;
    bool want_running = false;
    std::wstring error;
    int retry_ticks = 0;
};

App g;

int S(int v) { return static_cast<int>(std::lround(v * g.scale)); }

HWND make(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id = 0) {
    return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), g.wnd,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g.inst, nullptr);
}

HWND label(const wchar_t* text, int x, int y, int w, int h = 18) { return make(L"STATIC", text, SS_LEFT, x, y, w, h); }
HWND check(const wchar_t* text, int x, int y, int w, int id) {
    return make(L"BUTTON", text, BS_AUTOCHECKBOX | WS_TABSTOP, x, y, w, 20, id);
}
HWND combo(int x, int y, int w, int id) {
    return make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, x, y, w, 300, id);
}

bool checked(HWND h) { return SendMessageW(h, BM_GETCHECK, 0, 0) == BST_CHECKED; }
void set_checked(HWND h, bool on) { SendMessageW(h, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0); }
int cur(HWND h) { return static_cast<int>(SendMessageW(h, CB_GETCURSEL, 0, 0)); }

std::wstring fmt(const wchar_t* f, ...) {
    wchar_t buf[512];
    va_list ap;
    va_start(ap, f);
    vswprintf(buf, 512, f, ap);
    va_end(ap);
    return buf;
}

std::wstring name_of(const std::vector<AudioDevice>& devs, const std::wstring& id) {
    for (auto& d : devs)
        if (d.id == id) return d.name;
    return {};
}

Settings current_settings() {
    Settings s;
    s.ns = cur(g.ns) - 1;
    s.agc = checked(g.agc);
    s.hpf = checked(g.hpf);
    s.mic_gain_db = static_cast<float>(SendMessageW(g.gain, TBM_GETPOS, 0, 0) - 20);
    return s;
}

std::wstring selected_id(HWND box, const std::vector<AudioDevice>& devs) {
    int i = cur(box);
    return i >= 0 && size_t(i) < devs.size() ? devs[i].id : std::wstring();
}

void save() {
    set_reg_str(kRegKey, L"mic", selected_id(g.mic, g.mic_devs));
    set_reg_str(kRegKey, L"ref", selected_id(g.spk, g.spk_devs));
    set_reg_str(kRegKey, L"out", selected_id(g.out, g.out_devs));
    set_reg_dword(L"bypass", !checked(g.aec));
    set_reg_dword(L"ns", static_cast<DWORD>(cur(g.ns)));
    set_reg_dword(L"agc", checked(g.agc));
    set_reg_dword(L"hpf", checked(g.hpf));
    set_reg_dword(L"gain", static_cast<DWORD>(SendMessageW(g.gain, TBM_GETPOS, 0, 0)));
    set_reg_dword(L"to_tray", checked(g.to_tray));
    set_reg_dword(L"running", g.want_running);
}

// Fills a device combo. With a default entry, devs[0] is a placeholder whose id is "".
void fill(HWND box, std::vector<AudioDevice>& devs, std::vector<AudioDevice> list, bool with_default, int flow,
          const std::wstring& wanted, bool prefer_cable) {
    SendMessageW(box, CB_RESETCONTENT, 0, 0);
    devs.clear();
    if (with_default) {
        std::wstring def = name_of(list, default_audio_device(flow));
        devs.push_back({L"", L""});
        SendMessageW(box, CB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(fmt(L"시스템 기본값 (%ls)", def.empty() ? L"없음" : def.c_str()).c_str()));
    }
    if (prefer_cable)
        std::stable_partition(list.begin(), list.end(), [](const AudioDevice& d) { return is_virtual_cable(d.name); });
    int sel = -1;
    for (auto& d : list) {
        if (d.id == wanted) sel = static_cast<int>(devs.size());
        devs.push_back(d);
        SendMessageW(box, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(d.name.c_str()));
    }
    if (sel < 0 && prefer_cable && !list.empty() && is_virtual_cable(list[0].name)) sel = 0;
    SendMessageW(box, CB_SETCURSEL, std::max(sel, 0), 0);
}

void refresh_devices() {
    std::wstring mic = g.mic_devs.empty() ? reg_str(kRegKey, L"mic") : selected_id(g.mic, g.mic_devs);
    std::wstring spk = g.spk_devs.empty() ? reg_str(kRegKey, L"ref") : selected_id(g.spk, g.spk_devs);
    std::wstring out = g.out_devs.empty() ? reg_str(kRegKey, L"out") : selected_id(g.out, g.out_devs);

    auto captures = list_audio_devices(1);
    auto renders = list_audio_devices(0);
    // The virtual cable's recording end must never be our input: that would loop.
    std::vector<AudioDevice> real_mics, real_spks;
    for (auto& d : captures)
        if (!is_virtual_cable(d.name)) real_mics.push_back(d);
    for (auto& d : renders)
        if (!is_virtual_cable(d.name)) real_spks.push_back(d);

    fill(g.mic, g.mic_devs, real_mics, true, 1, mic, false);
    fill(g.spk, g.spk_devs, real_spks, true, 0, spk, false);
    fill(g.out, g.out_devs, renders, false, 0, out, true);

    bool has_cable = std::any_of(renders.begin(), renders.end(), [](auto& d) { return is_virtual_cable(d.name); });
    std::wstring out_name = name_of(g.out_devs, selected_id(g.out, g.out_devs));
    if (!has_cable) {
        SetWindowTextW(g.cable_hint, L"가상 오디오 케이블이 없습니다. VB-CABLE을 설치한 뒤 새로고침하세요.");
        ShowWindow(g.cable_link, SW_SHOW);
    } else {
        SetWindowTextW(g.cable_hint, is_virtual_cable(out_name)
                                         ? L"앱(디스코드 등)의 마이크를 \"CABLE Output\"으로 선택하세요."
                                         : L"출력은 가상 케이블(CABLE Input)로 선택하세요.");
        ShowWindow(g.cable_link, SW_HIDE);
    }
}

void update_tray();

void update_controls() {
    bool run = g.engine.running();
    SetWindowTextW(g.start, run ? L"중지" : L"시작");
    if (!run) {
        for (int i = 0; i < 3; i++) {
            SendMessageW(g.meter[i], PBM_SETPOS, 0, 0);
            SetWindowTextW(g.meter_label[i], L"—");
        }
        SetWindowTextW(g.delay, L"지연: —");
        SetWindowTextW(g.reduce, L"에코 감소: —");
        SetWindowTextW(g.status, g.error.empty() ? L"중지됨" : (L"오류: " + g.error).c_str());
    }
    update_tray();
}

void start_engine() {
    WinEngine::Devices dev;
    dev.mic = selected_id(g.mic, g.mic_devs);
    dev.ref = selected_id(g.spk, g.spk_devs);
    dev.out = selected_id(g.out, g.out_devs);
    if (dev.mic.empty()) {
        dev.mic = default_audio_device(1);
        if (is_virtual_cable(name_of(list_audio_devices(1), dev.mic))) {
            g.error = L"Windows 기본 마이크가 가상 케이블입니다. 실제 마이크를 직접 선택하세요.";
            update_controls();
            return;
        }
    }
    if (dev.ref.empty()) dev.ref = default_audio_device(0);
    g.error.clear();
    if (!g.engine.start(dev, current_settings(), &g.error)) {
        update_controls();
        return;
    }
    g.engine.set_bypass(!checked(g.aec));
    update_controls();
}

void stop_engine() {
    g.engine.stop();
    update_controls();
}

void tick() {
    if (!g.engine.running()) {
        std::wstring err;
        if (g.engine.failed(&err)) {  // audio thread died: device unplugged, ...
            g.engine.stop();
            g.error = err;
            update_controls();
        }
        // Keep retrying every 3 s while the user wants it running.
        if (g.want_running && ++g.retry_ticks >= 30) {
            g.retry_ticks = 0;
            refresh_devices();
            start_engine();
        }
        return;
    }
    g.retry_ticks = 0;
    auto& c = g.engine.core();
    auto& st = g.engine.stats();
    float db[3] = {c.mic_db, c.ref_db, c.out_db};
    for (int i = 0; i < 3; i++) {
        float v = std::clamp(db[i], -60.f, 0.f);
        SendMessageW(g.meter[i], PBM_SETPOS, static_cast<WPARAM>(std::lround((v + 60) * 10)), 0);
        SetWindowTextW(g.meter_label[i], db[i] <= -119 ? L"—" : fmt(L"%.1f dB", db[i]).c_str());
    }
    int d = c.delay_ms;
    SetWindowTextW(g.delay, d > 0 ? fmt(L"스피커→마이크 지연: %d ms", d).c_str() : L"스피커→마이크 지연: 찾는 중…");
    if (!checked(g.aec)) SetWindowTextW(g.reduce, L"에코 감소: 꺼짐 (원본 그대로 출력)");
    else if (db[1] < -60) SetWindowTextW(g.reduce, L"에코 감소: 스피커가 조용함");
    else SetWindowTextW(g.reduce, fmt(L"에코 감소: %.1f dB  (말하는 중이면 0에 가까운 게 정상)", db[0] - db[2]).c_str());
    SetWindowTextW(g.status, fmt(L"실행 중\r\n클럭 보정  ref 부족 %u · 재동기 %u · out 부족 %u · 버림 %u",
                                 st.ref_underruns.load(), st.ref_resyncs.load(), st.out_underruns.load(),
                                 st.out_drops.load()).c_str());
}

// ---------------------------------------------------------------- tray

void add_tray() {
    NOTIFYICONDATAW n{};
    n.cbSize = sizeof(n);
    n.hWnd = g.wnd;
    n.uID = 1;
    n.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    n.uCallbackMessage = WM_TRAY;
    n.hIcon = g.icon_small;
    wcscpy_s(n.szTip, kTitle);
    g.tray_added = Shell_NotifyIconW(NIM_ADD, &n);
}

void update_tray() {
    if (!g.tray_added) return;
    NOTIFYICONDATAW n{};
    n.cbSize = sizeof(n);
    n.hWnd = g.wnd;
    n.uID = 1;
    n.uFlags = NIF_TIP;
    const wchar_t* tip = !g.engine.running() ? L"Echo-Cancelled Mic: 중지됨"
                         : checked(g.aec)    ? L"Echo-Cancelled Mic: 에코 제거 켜짐"
                                             : L"Echo-Cancelled Mic: 에코 제거 꺼짐";
    wcscpy_s(n.szTip, tip);
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

void remove_tray() {
    if (!g.tray_added) return;
    NOTIFYICONDATAW n{};
    n.cbSize = sizeof(n);
    n.hWnd = g.wnd;
    n.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &n);
    g.tray_added = false;
}

void show_window() {
    ShowWindow(g.wnd, SW_SHOW);
    ShowWindow(g.wnd, SW_RESTORE);
    SetForegroundWindow(g.wnd);
}

void tray_menu() {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, ID_MENU_OPEN, L"열기");
    AppendMenuW(m, MF_STRING | (checked(g.aec) ? MF_CHECKED : 0), ID_MENU_AEC, L"에코 제거");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_MENU_QUIT, L"종료");
    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(g.wnd);
    TrackPopupMenu(m, TPM_RIGHTBUTTON, p.x, p.y, 0, g.wnd, nullptr);
    DestroyMenu(m);
}

// ---------------------------------------------------------------- layout

void create_controls() {
    // Devices
    make(L"BUTTON", L"장치", BS_GROUPBOX, 10, 8, 480, 150);
    label(L"마이크", 22, 35, 105);
    g.mic = combo(130, 31, 265, ID_MIC);
    make(L"BUTTON", L"새로고침", BS_PUSHBUTTON | WS_TABSTOP, 400, 30, 80, 25, ID_REFRESH);
    label(L"스피커", 22, 65, 105);
    g.spk = combo(130, 61, 350, ID_SPK);
    label(L"출력 (가상 케이블)", 22, 95, 105);
    g.out = combo(130, 91, 350, ID_OUT);
    g.cable_hint = label(L"", 22, 125, 360, 28);
    g.cable_link = make(L"BUTTON", L"VB-CABLE 받기", BS_PUSHBUTTON | WS_TABSTOP, 385, 122, 95, 25, ID_CABLE_LINK);

    // Processing
    make(L"BUTTON", L"처리", BS_GROUPBOX, 10, 166, 480, 140);
    g.aec = check(L"에코 제거 (스피커 소리 빼기)", 22, 188, 400, ID_AEC);
    label(L"잡음 제거", 22, 219, 105);
    g.ns = combo(130, 215, 160, ID_NS);
    for (auto* s : {L"끄기", L"약하게", L"보통", L"강하게", L"매우 강하게"})
        SendMessageW(g.ns, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s));
    label(L"마이크 게인", 22, 249, 105);
    g.gain = make(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS | WS_TABSTOP, 125, 244, 290, 28, ID_GAIN);
    SendMessageW(g.gain, TBM_SETRANGE, TRUE, MAKELPARAM(0, 40));
    SendMessageW(g.gain, TBM_SETPAGESIZE, 0, 3);
    g.gain_label = label(L"", 420, 249, 60);
    g.agc = check(L"자동 음량 조절 (AGC)", 22, 278, 200, ID_AGC);
    g.hpf = check(L"저음 잡음 필터 (하이패스)", 240, 278, 240, ID_HPF);

    // Status
    make(L"BUTTON", L"상태", BS_GROUPBOX, 10, 314, 480, 186);
    const wchar_t* names[3] = {L"마이크 입력", L"스피커 출력", L"처리 결과"};
    for (int i = 0; i < 3; i++) {
        label(names[i], 22, 338 + i * 24, 105);
        g.meter[i] = make(PROGRESS_CLASSW, L"", PBS_SMOOTH, 130, 338 + i * 24, 280, 16);
        SendMessageW(g.meter[i], PBM_SETRANGE32, 0, 600);
        g.meter_label[i] = label(L"—", 418, 338 + i * 24, 65);
    }
    g.delay = label(L"", 22, 414, 460);
    g.reduce = label(L"", 22, 434, 460);
    g.status = label(L"", 22, 456, 460, 38);

    // Bottom
    g.autostart = check(L"로그인할 때 자동 실행", 12, 512, 170, ID_AUTOSTART);
    g.to_tray = check(L"창을 닫으면 트레이로", 190, 512, 170, ID_TRAY);
    g.start = make(L"BUTTON", L"시작", BS_PUSHBUTTON | WS_TABSTOP, 400, 508, 90, 28, ID_START);

    EnumChildWindows(g.wnd, [](HWND h, LPARAM f) -> BOOL {
        SendMessageW(h, WM_SETFONT, static_cast<WPARAM>(f), TRUE);
        return TRUE;
    }, reinterpret_cast<LPARAM>(g.font));
}

void update_gain_label() {
    int v = static_cast<int>(SendMessageW(g.gain, TBM_GETPOS, 0, 0)) - 20;
    SetWindowTextW(g.gain_label, fmt(L"%ls%d dB", v > 0 ? L"+" : L"", v).c_str());
}

void load_settings() {
    set_checked(g.aec, !reg_dword(L"bypass", 0));
    SendMessageW(g.ns, CB_SETCURSEL, std::min<DWORD>(reg_dword(L"ns", 0), 4), 0);
    set_checked(g.agc, reg_dword(L"agc", 0));
    set_checked(g.hpf, reg_dword(L"hpf", 1));
    SendMessageW(g.gain, TBM_SETPOS, TRUE, std::min<DWORD>(reg_dword(L"gain", 20), 40));
    set_checked(g.to_tray, reg_dword(L"to_tray", 1));
    set_checked(g.autostart, autostart_enabled());
    g.want_running = reg_dword(L"running", 1);
    update_gain_label();
}

LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g.taskbar_created && g.taskbar_created) {  // Explorer restarted
        g.tray_added = false;
        add_tray();
        update_tray();
        return 0;
    }
    switch (msg) {
    case WM_CREATE:
        g.wnd = h;
        create_controls();
        load_settings();
        refresh_devices();
        add_tray();
        if (g.want_running) start_engine();
        update_controls();
        SetTimer(h, ID_TIMER, 100, nullptr);
        return 0;

    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        switch (id) {
        case ID_MIC: case ID_SPK: case ID_OUT:
            if (code == CBN_SELCHANGE) {
                refresh_devices();  // updates the cable hint
                save();
                if (g.engine.running()) start_engine();
            }
            break;
        case ID_NS:
            if (code == CBN_SELCHANGE) {
                g.engine.set_settings(current_settings());
                save();
            }
            break;
        case ID_REFRESH:
            refresh_devices();
            break;
        case ID_CABLE_LINK:
            ShellExecuteW(h, L"open", kCableUrl, nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case ID_AEC:
            g.engine.set_bypass(!checked(g.aec));
            save();
            update_tray();
            break;
        case ID_AGC: case ID_HPF:
            g.engine.set_settings(current_settings());
            save();
            break;
        case ID_AUTOSTART:
            set_autostart(checked(g.autostart));
            break;
        case ID_TRAY:
            save();
            break;
        case ID_START:
            g.want_running = !g.engine.running();
            if (g.want_running) start_engine();
            else {
                g.error.clear();
                stop_engine();
            }
            save();
            break;
        case ID_MENU_OPEN:
            show_window();
            break;
        case ID_MENU_AEC:
            set_checked(g.aec, !checked(g.aec));
            SendMessageW(h, WM_COMMAND, MAKEWPARAM(ID_AEC, BN_CLICKED), 0);
            break;
        case ID_MENU_QUIT:
            DestroyWindow(h);
            break;
        }
        return 0;
    }

    case WM_HSCROLL:
        if (reinterpret_cast<HWND>(lp) == g.gain) {
            update_gain_label();
            if (LOWORD(wp) == TB_ENDTRACK || LOWORD(wp) == TB_THUMBPOSITION || LOWORD(wp) == TB_THUMBTRACK) {
                g.engine.set_settings(current_settings());
                save();
            }
        }
        return 0;

    case WM_TIMER:
        tick();
        return 0;

    case WM_TRAY:
        if (LOWORD(lp) == WM_LBUTTONUP) {
            if (IsWindowVisible(h)) ShowWindow(h, SW_HIDE);
            else show_window();
        } else if (LOWORD(lp) == WM_RBUTTONUP) {
            tray_menu();
        }
        return 0;

    case WM_SHOW_ME:
        show_window();
        return 0;

    case WM_CLOSE:
        if (checked(g.to_tray) && g.tray_added) ShowWindow(h, SW_HIDE);
        else DestroyWindow(h);
        return 0;

    case WM_DESTROY:
        KillTimer(h, ID_TIMER);
        remove_tray();
        g.engine.stop();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdline, int show) {
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"mic-aec-single-instance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(kClass, nullptr)) PostMessageW(other, WM_SHOW_ME, 0, 0);
        return 0;
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_BAR_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    g.inst = inst;
    HDC dc = GetDC(nullptr);
    g.scale = GetDeviceCaps(dc, LOGPIXELSY) / 96.0;
    ReleaseDC(nullptr, dc);

    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    g.font = CreateFontIndirectW(&ncm.lfMessageFont);

    g.icon = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
                                           GetSystemMetrics(SM_CYICON), 0));
    g.icon_small = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                                 GetSystemMetrics(SM_CYSMICON), 0));
    if (!g.icon) g.icon = LoadIconW(nullptr, IDI_APPLICATION);
    if (!g.icon_small) g.icon_small = g.icon;
    g.taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.lpszClassName = kClass;
    wc.hIcon = g.icon;
    wc.hIconSm = g.icon_small;
    RegisterClassExW(&wc);

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r{0, 0, S(500), S(546)};
    AdjustWindowRect(&r, style, FALSE);
    HWND wnd = CreateWindowExW(0, kClass, kTitle, style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left,
                               r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    bool hidden = wcsstr(cmdline, L"--hidden") && g.tray_added;
    if (!hidden) ShowWindow(wnd, show);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(wnd, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    CoUninitialize();
    ReleaseMutex(mutex);
    return 0;
}
