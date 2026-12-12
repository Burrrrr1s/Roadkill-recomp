// PS5 controllers (DualSense / DualSense Edge), read directly over HID: XInput does not see them. USB and Bluetooth, up to 4 at once.
#include "rt.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include "dualsense.h"

struct Pad { // one connected controller; fields other than want are guarded by g_mx
    bool used = false, on = false, bt = false;
    DualSense state;
    std::string path;
    HANDLE out = INVALID_HANDLE_VALUE;
    u32 outLen = 0;
    std::atomic<u32> want{0}; // rumble: small | big << 8
};
static std::mutex g_mx;
static Pad g_pad[DUALSENSE_MAX];

static u32 crc32(u32 crc, const u8 *p, u32 n) {
    for (crc = ~crc; n--;) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (crc & 1 ? 0xedb88320u : 0);
    }
    return ~crc;
}
static void sendRumble(Pad &d, u32 want) { // g_mx held
    if (d.out == INVALID_HANDLE_VALUE)
        return;
    u8 r[128] = {};
    u32 n = d.outLen;
    if (n > sizeof r)
        return;
    u8 *b = r + 1;
    r[0] = 0x02;
    if (d.bt) {
        static u8 seq = 0;
        r[0] = 0x31;
        r[1] = (u8)(seq++ << 4);
        r[2] = 0x10;
        b = r + 3;
    }
    b[0] = 0x03;
    b[2] = (u8)want;
    b[3] = (u8)(want >> 8); // motors only; lights are left alone
    if (d.bt) {
        u8 seed = 0xa2;
        u32 cr = crc32(crc32(0, &seed, 1), r, 74);
        memcpy(r + 74, &cr, 4);
    }
    DWORD done;
    WriteFile(d.out, r, n, &done, nullptr);
}
static bool parse(const u8 *r, u32 n, bool bt, DualSense &s) {
    const u8 *p = r + 1;
    bool simple = false;
    if (r[0] == 0x31 && bt)
        p = r + 2;
    else if (r[0] == 0x01)
        simple = bt; // Bluetooth before it switches to full reports
    else
        return false;
    if (n < 12)
        return false;
    s.lx = p[0];
    s.ly = p[1];
    s.rx = p[2];
    s.ry = p[3];
    s.l2 = p[simple ? 7 : 4];
    s.r2 = p[simple ? 8 : 5];
    const u8 *b = p + (simple ? 4 : 7);
    s.hat = b[0] & 15;
    s.face = b[0] >> 4;
    s.more = b[1];
    s.touch = b[2] & 2;
    return true;
}

static void reader(int i, HANDLE h, u32 inLen) {
    Pad &d = g_pad[i];
    rt_log("[pad] PS5 controller %d connected (%s)\n", i, d.bt ? "Bluetooth" : "USB");
    // switches Bluetooth to full reports
    if (d.bt) {
        u8 f[64] = {0x05};
        HidD_GetFeature(h, f, 41);
    }
    u8 r[256] = {};
    u32 sent = 0;
    bool first = true;
    DWORD n;
    while (ReadFile(h, r, inLen, &n, nullptr)) {
        DualSense s;
        if (parse(r, n, d.bt, s)) {
            if (first) {
                first = false;
                rt_log("[pad] PS5 %d first report: sticks %02x %02x %02x %02x triggers %02x %02x buttons %x %x %02x\n",
                       i, s.lx, s.ly, s.rx, s.ry, s.l2, s.r2, s.hat, s.face, s.more);
            }
            std::lock_guard<std::mutex> lk(g_mx);
            d.state = s;
            d.on = true;
        }
        u32 want = d.want;
        if (want != sent) {
            sent = want;
            std::lock_guard<std::mutex> lk(g_mx);
            sendRumble(d, want);
        }
    }
    rt_log("[pad] PS5 controller %d disconnected\n", i);
    CloseHandle(h);
    std::lock_guard<std::mutex> lk(g_mx);
    if (d.out != INVALID_HANDLE_VALUE)
        CloseHandle(d.out);
    d.out = INVALID_HANDLE_VALUE;
    d.on = false;
    d.used = false;
    d.path.clear();
    d.state = DualSense();
}

// Every second: open PS5 controllers that are not open yet, each in a free slot with its own reader thread.
static void scanner() {
    for (;; Sleep(1000)) {
        GUID guid;
        HidD_GetHidGuid(&guid);
        HDEVINFO set = SetupDiGetClassDevsA(&guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (set == INVALID_HANDLE_VALUE)
            continue;
        SP_DEVICE_INTERFACE_DATA di = {};
        di.cbSize = sizeof di;
        for (DWORD k = 0; SetupDiEnumDeviceInterfaces(set, nullptr, &guid, k, &di); k++) {
            alignas(8) char buf[1024];
            auto *dd = (SP_DEVICE_INTERFACE_DETAIL_DATA_A *)buf;
            dd->cbSize = sizeof *dd;
            if (!SetupDiGetDeviceInterfaceDetailA(set, &di, dd, sizeof buf, nullptr, nullptr))
                continue;
            int slot = -1;
            {
                std::lock_guard<std::mutex> lk(g_mx);
                bool open = false;
                for (int i = 0; i < DUALSENSE_MAX; i++)
                    if (g_pad[i].used && g_pad[i].path == dd->DevicePath)
                        open = true;
                if (open)
                    continue;
                for (int i = 0; i < DUALSENSE_MAX && slot < 0; i++)
                    if (!g_pad[i].used)
                        slot = i;
                if (slot < 0)
                    break; // all slots in use
            }
            HANDLE q = CreateFileA(dd->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                                   nullptr); // query only
            if (q == INVALID_HANDLE_VALUE)
                continue;
            HIDD_ATTRIBUTES a = {};
            a.Size = sizeof a;
            PHIDP_PREPARSED_DATA pp;
            HIDP_CAPS caps = {};
            bool ok =
                HidD_GetAttributes(q, &a) && a.VendorID == 0x054c && (a.ProductID == 0x0ce6 || a.ProductID == 0x0df2);
            if (ok && (ok = HidD_GetPreparsedData(q, &pp))) {
                HidP_GetCaps(pp, &caps);
                HidD_FreePreparsedData(pp);
            }
            CloseHandle(q);
            if (!ok || caps.UsagePage != 1 || caps.Usage != 5 || caps.InputReportByteLength > 256)
                continue; // 1/5 = game pad
            HANDLE h = CreateFileA(dd->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                static bool said = false;
                if (!said) {
                    said = true;
                    rt_log("[pad] PS5 controller found but another program holds it (error %lu)\n", GetLastError());
                }
                continue;
            }
            {
                std::lock_guard<std::mutex> lk(g_mx);
                Pad &d = g_pad[slot];
                d.used = true;
                d.on = false;
                d.path = dd->DevicePath;
                d.bt = caps.InputReportByteLength > 64;
                d.outLen = caps.OutputReportByteLength;
                d.want = 0;
                d.out = CreateFileA(dd->DevicePath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
            }
            std::thread(reader, slot, h, (u32)caps.InputReportByteLength).detach();
        }
        SetupDiDestroyDeviceInfoList(set);
    }
}

bool dualsense_read(int i, DualSense &s) {
    static bool started = false;
    if (!started) {
        started = true;
        std::thread(scanner).detach();
        atexit([] {
            std::lock_guard<std::mutex> lk(g_mx);
            for (auto &d : g_pad)
                if (d.want)
                    sendRumble(d, 0);
        });
    }
    if (i < 0 || i >= DUALSENSE_MAX)
        return false;
    std::lock_guard<std::mutex> lk(g_mx);
    s = g_pad[i].state;
    return g_pad[i].on;
}
void dualsense_rumble(int i, u8 small, u8 big) {
    if (i >= 0 && i < DUALSENSE_MAX)
        g_pad[i].want = small | (u32)big << 8;
}
