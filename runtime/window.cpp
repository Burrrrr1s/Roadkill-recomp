// Output window: a Win32 window on its own thread. Shows the picture (Direct3D 11 in gs_hw.cpp; GDI StretchDIBits of the GS
// display buffer for the software renderer), takes keyboard and mouse input, and reads/writes the settings file roadkill.cfg.
#include "rt.h"
#include "gfx.h"
#include "gs_hw.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

static HWND g_hwnd;
static std::mutex g_mx;
static std::vector<u32> g_front;
static int g_w, g_h;
static std::atomic<int> g_res{-1}, g_resCount{0};

// Settings file: one name=number per line. Audio: 0 mono, 1 stereo, 2 5.1.
// Online (net.cpp): online=0 off, 1 host, 2 join; host=<address the client joins>.
static std::atomic<int> g_cfgRes{-1}, g_audio{1}, g_volume{100}, g_online{0}, g_mouseSpeed{12},
    g_language{0}; // mouse_speed: counts per frame for a full stick tilt
static std::mutex g_cfgMx;
static std::string g_hostAddr, g_name, g_isoPath,
    g_euIso; // name=<player name shown online>, iso=<disc image>, eu_iso=<Europe disc image, for its text>: may hold spaces
static void loadCfg() {
    static std::once_flag once;
    std::call_once(once, [] {
        char line[300];
        if (FILE *f = fopen("roadkill.cfg", "r")) {
            while (fgets(line, sizeof line, f)) {
                int v;
                char s[256];
                if (sscanf(line, "resolution=%d", &v) == 1)
                    g_cfgRes = v;
                if (sscanf(line, "volume=%d", &v) == 1)
                    g_volume = std::max(0, std::min(100, v));
                if (sscanf(line, "audio=%d", &v) == 1 && v >= 0 && v <= 2)
                    g_audio = v;
                if (sscanf(line, "online=%d", &v) == 1 && v >= 0 && v <= 2)
                    g_online = v;
                if (sscanf(line, "mouse_speed=%d", &v) == 1 && v >= 1 && v <= 200)
                    g_mouseSpeed = v;
                if (sscanf(line, "language=%d", &v) == 1 && v >= 0 && v <= 3)
                    g_language = v;
                if (sscanf(line, "host=%255s", s) == 1)
                    g_hostAddr = s;
                if (!strncmp(line, "name=", 5)) {
                    g_name = line + 5;
                    while (!g_name.empty() && (g_name.back() == '\n' || g_name.back() == '\r'))
                        g_name.pop_back();
                }
                if (!strncmp(line, "eu_iso=", 7)) {
                    g_euIso = line + 7;
                    while (!g_euIso.empty() && (g_euIso.back() == '\n' || g_euIso.back() == '\r'))
                        g_euIso.pop_back();
                }
                if (!strncmp(line, "iso=", 4)) {
                    g_isoPath = line + 4;
                    while (!g_isoPath.empty() && (g_isoPath.back() == '\n' || g_isoPath.back() == '\r'))
                        g_isoPath.pop_back();
                }
            }
            fclose(f);
        }
        if (const char *e = getenv("RK_AUDIO"))
            g_audio = std::max(0, std::min(2, atoi(e)));
    });
}
static void saveCfg() {
    loadCfg();
    if (g_resCount > 0)
        g_cfgRes = g_res.load();
    std::lock_guard<std::mutex> lk(g_cfgMx);
    if (FILE *f = fopen("roadkill.cfg", "w")) {
        fprintf(f, "resolution=%d\naudio=%d\nvolume=%d\nonline=%d\nmouse_speed=%d\nlanguage=%d\n", g_cfgRes.load(),
                g_audio.load(), g_volume.load(), g_online.load(), g_mouseSpeed.load(), g_language.load());
        if (!g_hostAddr.empty())
            fprintf(f, "host=%s\n", g_hostAddr.c_str());
        if (!g_name.empty())
            fprintf(f, "name=%s\n", g_name.c_str());
        if (!g_isoPath.empty())
            fprintf(f, "iso=%s\n", g_isoPath.c_str());
        if (!g_euIso.empty())
            fprintf(f, "eu_iso=%s\n", g_euIso.c_str());
        fclose(f);
    }
}
int window_online() {
    loadCfg();
    return g_online;
}
float window_mouse_full() {
    loadCfg();
    return (float)g_mouseSpeed;
}
std::string window_exe_dir() {
    char p[MAX_PATH] = "";
    GetModuleFileNameA(nullptr, p, sizeof p);
    std::string d = p;
    return d.substr(0, d.find_last_of("\\/"));
}
// The disc image (main.cpp): iso= in roadkill.cfg; asked for with a file dialog when missing.
std::string window_iso_path() {
    loadCfg();
    std::lock_guard<std::mutex> lk(g_cfgMx);
    return g_isoPath;
}
void window_set_iso_path(const std::string &s) {
    loadCfg();
    {
        std::lock_guard<std::mutex> lk(g_cfgMx);
        g_isoPath = s;
    }
    saveCfg();
}
// Language (lang.cpp): 0 English, 1 French, 2 Spanish, 3 Italian.
int window_language() {
    loadCfg();
    return g_language;
}
void window_set_language(int l) {
    loadCfg();
    g_language = l;
    saveCfg();
}
std::string window_eu_iso() {
    loadCfg();
    std::lock_guard<std::mutex> lk(g_cfgMx);
    return g_euIso;
}
void window_set_eu_iso(const std::string &s) {
    loadCfg();
    {
        std::lock_guard<std::mutex> lk(g_cfgMx);
        g_euIso = s;
    }
    saveCfg();
}
bool window_pick_iso(std::string &path, const std::string &message, const char *title) {
    HWND owner = g_hwnd && IsWindowVisible(g_hwnd) ? g_hwnd : nullptr; // in the game (lang.cpp): above its window
    if (!message.empty())
        MessageBoxA(owner, message.c_str(), "Roadkill recomp", MB_OK | MB_ICONINFORMATION);
    char buf[MAX_PATH] = "";
    OPENFILENAMEA o = {};
    o.lStructSize = sizeof o;
    o.lpstrFilter = "PS2 disc images (*.iso)\0*.iso\0All files (*.*)\0*.*\0";
    o.hwndOwner = owner;
    o.lpstrFile = buf;
    o.nMaxFile = sizeof buf;
    o.lpstrTitle = title ? title : "Where is your Roadkill (USA) disc image?";
    o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR |
              OFN_HIDEREADONLY; // NOCHANGEDIR: roadkill.cfg is in the working folder
    if (!GetOpenFileNameA(&o))
        return false;
    path = buf;
    return true;
}
void window_set_online(int m) {
    loadCfg();
    g_online = m;
    saveCfg();
}
std::string window_host_addr() {
    loadCfg();
    std::lock_guard<std::mutex> lk(g_cfgMx);
    return g_hostAddr;
}
void window_set_host_addr(const std::string &s) {
    loadCfg();
    {
        std::lock_guard<std::mutex> lk(g_cfgMx);
        g_hostAddr = s;
    }
    saveCfg();
}
std::string window_player_name() {
    loadCfg();
    std::lock_guard<std::mutex> lk(g_cfgMx);
    return g_name;
}
void window_set_player_name(const std::string &s) {
    loadCfg();
    {
        std::lock_guard<std::mutex> lk(g_cfgMx);
        g_name = s;
    }
    saveCfg();
}
// Text entry: while on, typed characters are queued here (Enter '\r', Esc 27, Backspace '\b') and the game sees no controls (pad.cpp).
static std::atomic<bool> g_textEntry{false};
static std::mutex g_textMx;
static std::string g_typed;
void window_text_entry(bool on) {
    g_textEntry = on;
    std::lock_guard<std::mutex> lk(g_textMx);
    g_typed.clear();
}
bool window_text_entry_on() {
    return g_textEntry;
}
std::string window_take_typed() {
    std::lock_guard<std::mutex> lk(g_textMx);
    std::string s;
    s.swap(g_typed);
    return s;
}
// 0..100
int window_volume() {
    loadCfg();
    return g_volume;
}
void window_volume_step(int d) {
    loadCfg();
    g_volume = std::max(0, std::min(100, g_volume + d * 5));
    saveCfg();
}
int window_audio_mode() {
    loadCfg();
    return g_audio;
}
void window_audio_step(int d) {
    loadCfg();
    g_audio = (g_audio + d + 3) % 3;
    saveCfg();
}
static void toggleFullscreen(HWND h) {
    static WINDOWPLACEMENT wp = {};
    static bool full = false;
    full = !full;
    if (full) {
        wp.length = sizeof wp;
        GetWindowPlacement(h, &wp);
        MONITORINFO mi = {};
        mi.cbSize = sizeof mi;
        GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongA(h, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
        ShowCursor(FALSE);
    } else {
        SetWindowLongA(h, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPlacement(h, &wp);
        SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        ShowCursor(TRUE);
    }
}
void *window_handle() {
    while (!__atomic_load_n(&g_hwnd, __ATOMIC_ACQUIRE))
        Sleep(1);
    return g_hwnd;
}
int window_res_mode(int count, int dflt) { // current resolution, an index below count
    if (g_res < 0) {
        loadCfg();
        int v = g_cfgRes;
        if (const char *e = getenv("RK_RES"))
            v = atoi(e);
        g_res = v >= 0 && v < count ? v : dflt;
        g_resCount = count;
    }
    return g_res;
}
void window_res_step(int d) { // from the options menu
    if (g_resCount > 0) {
        g_res = (g_res + d + g_resCount) % g_resCount;
        saveCfg();
    }
}
int window_res_current() {
    return g_resCount > 0 ? g_res.load() : -1;
}
void window_set_res_name(const char *name) {
    char t[128];
    snprintf(t, sizeof t, "Roadkill recomp - %s   (F8: resolution, F11: full screen)", name);
    SetWindowTextA((HWND)window_handle(), t);
}

// Mouse (pad.cpp: movement is player 1's left stick, buttons are R1 / R2 / L3). Movement comes as raw input, so it keeps working at
// the screen's edge. A click in the window captures the mouse: the cursor is hidden and kept inside the window until the window
// loses focus (Alt+Tab, Windows key). Test runs never capture.
static std::atomic<int> g_mouseDx{0}, g_mouseDy{0};
static bool g_captured = false;
void window_mouse_take(int &dx, int &dy) {
    dx = g_mouseDx.exchange(0);
    dy = g_mouseDy.exchange(0);
}
static void capture(HWND h, bool on) {
    if (on == g_captured) {
        if (on) {
            RECT r;
            GetClientRect(h, &r);
            MapWindowPoints(h, nullptr, (POINT *)&r, 2);
            ClipCursor(&r);
        }
        return;
    }
    g_captured = on;
    if (on) {
        RECT r;
        GetClientRect(h, &r);
        MapWindowPoints(h, nullptr, (POINT *)&r, 2);
        ClipCursor(&r);
        while (ShowCursor(FALSE) >= 0) {
        }
    } else {
        ClipCursor(nullptr);
        while (ShowCursor(TRUE) < 0) {
        }
    }
}
static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
        case WM_INPUT: {
            RAWINPUT ri;
            UINT n = sizeof ri;
            if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &ri, &n, sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
                ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) &&
                GetForegroundWindow() == h) {
                g_mouseDx += ri.data.mouse.lLastX;
                g_mouseDy += ri.data.mouse.lLastY;
            }
            break;
        }
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:
            if (!getenv("RK_INPUT"))
                capture(h, true);
            break;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE)
                capture(h, false);
            break;
        case WM_KILLFOCUS:
            capture(h, false);
            break;
        case WM_MOVE:
            if (g_captured)
                capture(h, true);
            break;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            RECT rc;
            GetClientRect(h, &rc);
            std::lock_guard<std::mutex> lk(g_mx);
            if (g_w && g_h) { // software renderer only
                BITMAPINFO bi = {};
                bi.bmiHeader.biSize = sizeof bi.bmiHeader;
                bi.bmiHeader.biWidth = g_w;
                bi.bmiHeader.biHeight = -g_h;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                SetStretchBltMode(dc, HALFTONE);
                // the picture is always 16:9; black fills whatever is left over (e.g. maximized)
                int w = rc.right, hh = rc.bottom, pw = std::min(w, hh * 16 / 9), ph = std::min(hh, w * 9 / 16),
                    px = (w - pw) / 2, py = (hh - ph) / 2;
                PatBlt(dc, 0, 0, w, py, BLACKNESS);
                PatBlt(dc, 0, py + ph, w, hh - py - ph, BLACKNESS);
                PatBlt(dc, 0, py, px, ph, BLACKNESS);
                PatBlt(dc, px + pw, py, w - px - pw, ph, BLACKNESS);
                StretchDIBits(dc, px, py, pw, ph, 0, 0, g_w, g_h, g_front.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
            }
            EndPaint(h, &ps);
            return 0;
        }
        case WM_KEYDOWN:
            if (wp == VK_F11) {
                toggleFullscreen(h);
                return 0;
            }
            if (wp == VK_F8 && g_resCount > 0 && !(lp & (1 << 30))) {
                g_res = (g_res + 1) % g_resCount;
                saveCfg();
                return 0;
            }
            break;
        case WM_SYSKEYDOWN:
            if (wp == VK_RETURN) {
                toggleFullscreen(h);
                return 0;
            }
            break;
        case WM_CHAR:
            if (g_textEntry) {
                std::lock_guard<std::mutex> lk(g_textMx);
                if (g_typed.size() < 64)
                    g_typed += (char)wp;
                return 0;
            }
            break;
        case WM_ERASEBKGND:
            return 1;
        case WM_SIZE:
            InvalidateRect(h, nullptr, FALSE);
            if (g_captured)
                capture(h, true);
            return 0;
        case WM_SIZING: { // dragging an edge keeps 16:9
            RECT &r = *(RECT *)lp, b = {0, 0, 0, 0};
            AdjustWindowRect(&b, WS_OVERLAPPEDWINDOW, FALSE);
            int bw = b.right - b.left, bh = b.bottom - b.top;
            if (wp == WMSZ_TOP || wp == WMSZ_BOTTOM)
                r.right = r.left + (r.bottom - r.top - bh) * 16 / 9 + bw;
            else {
                int hh = (r.right - r.left - bw) * 9 / 16 + bh;
                if (wp == WMSZ_TOPLEFT || wp == WMSZ_TOPRIGHT)
                    r.top = r.bottom - hh;
                else
                    r.bottom = r.top + hh;
            }
            return TRUE;
        }
        case WM_CLOSE:
            rt_log("[window] closed\n");
            ExitProcess(0);
    }
    return DefWindowProcA(h, m, wp, lp);
}

void window_start() {
    SetProcessDPIAware();
    std::thread([] {
        WNDCLASSA wc = {};
        wc.lpfnWndProc = wndProc;
        wc.hInstance = GetModuleHandleA(nullptr);
        wc.lpszClassName = "RoadkillGS";
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconA(wc.hInstance, MAKEINTRESOURCEA(1)); // the skull (res/roadkill.ico)
        RegisterClassA(&wc);
        int ww = std::max(1280, GetSystemMetrics(SM_CXSCREEN) * 2 / 3 / 16 * 16); // two thirds of the screen, 16:9
        ww = std::min(ww, GetSystemMetrics(SM_CYSCREEN) * 8 / 10 * 16 / 9);
        RECT r = {0, 0, ww, ww * 9 / 16};
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        // Scripted test runs (RK_INPUT) must not take the foreground from someone playing: no activation, behind other windows,
        // low priority, and titled so they can be told apart.
        const bool test = getenv("RK_INPUT") != nullptr;
        g_hwnd = CreateWindowExA(test ? WS_EX_NOACTIVATE : 0, "RoadkillGS",
                                 test ? "Roadkill recomp (test run)" : "Roadkill recomp",
                                 WS_OVERLAPPEDWINDOW | (test ? 0 : WS_VISIBLE), CW_USEDEFAULT, CW_USEDEFAULT,
                                 r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        if (test) {
            ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
            SetWindowPos(g_hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
        }
        RAWINPUTDEVICE rid = {1, 2, 0, g_hwnd}; // the mouse, while this window is in front
        RegisterRawInputDevices(&rid, 1, sizeof rid);
        MSG msg;
        while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
    }).detach();
}

bool window_want_shot() { // test runs only (RK_SHOTS=<every n frames>): frames saved for inspection
    static const bool on = getenv("RK_SHOTS") != nullptr;
    if (!on)
        return false;
    static int shots = 0, frame = 0;
    static const int every = getenv("RK_SHOTS") ? std::max(1, atoi(getenv("RK_SHOTS"))) : 300,
                     maxShots = getenv("RK_SHOTS") ? 90 : 10;
    static const int from = getenv("RK_SHOTS_FROM") ? atoi(getenv("RK_SHOTS_FROM")) : 0; // first VBLANK to save at
    extern int g_vblankCount;
    if (g_vblankCount < from || ++frame % every || shots >= maxShots)
        return false;
    shots++;
    return true;
}
void window_save_shot(const u32 *rgba, int w, int h) {
    static int shots = 0;
    extern int g_vblankCount; // the name carries the VBLANK too, to match scripted input
    char fn[64];
    snprintf(fn, sizeof fn, "frame_%02d_v%05d.bmp", shots++, g_vblankCount);
    if (FILE *f = fopen(fn, "wb")) {
        BITMAPFILEHEADER fh = {};
        BITMAPINFOHEADER ih = {};
        ih.biSize = sizeof ih;
        ih.biWidth = w;
        ih.biHeight = -h;
        ih.biPlanes = 1;
        ih.biBitCount = 32;
        fh.bfType = 0x4d42;
        fh.bfOffBits = sizeof fh + sizeof ih;
        fh.bfSize = fh.bfOffBits + w * h * 4;
        fwrite(&fh, sizeof fh, 1, f);
        fwrite(&ih, sizeof ih, 1, f);
        fwrite(rgba, 4, (size_t)w * h, f);
        fclose(f);
    }
}
void window_present(const u32 *rgba, int w, int h) {
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_front.assign(rgba, rgba + (size_t)w * h);
        g_w = w;
        g_h = h;
    }
    if (g_hwnd)
        InvalidateRect(g_hwnd, nullptr, FALSE);
    if (window_want_shot())
        window_save_shot(rgba, w, h);
}
