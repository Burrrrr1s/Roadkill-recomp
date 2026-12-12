// Saves: one ordinary file instead of a memory card. The game's own save code (core/storage.cpp) keeps six slots in one
// 52328-byte buffer; these functions are the layer it used to reach the card (ps2core/ps2mu.cpp).
#include "rt.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>
namespace fs = std::filesystem;
#define HLE(addr) void F_##addr(R5900 *c)
#define A(n) arg(c, n)
static const u32 SIZE = 0xcc68;
extern bool g_saving;
std::string window_exe_dir(); // window.cpp: each copy of the game keeps its own saves, beside its exe

static const fs::path &saveFile() { // empty: saving is off (RK_MEMCARD=off, for tests)
    static fs::path f;
    static bool init = false;
    if (init)
        return f;
    init = true;
    const char *e = getenv("RK_MEMCARD");
    if (e && !strcmp(e, "off"))
        return f;
    fs::path card = e && *e ? fs::path(e) : fs::path(g_hostDir) / "memcard0";
    f = e && *e ? card / "roadkill.sav" : fs::path(window_exe_dir()) / "saves" / "roadkill.sav";
    std::error_code ec;
    fs::create_directories(f.parent_path(), ec);
    fs::path old = card / "BASLUS-20687" / "BASLUS-20687"; // saves made when the port had a memory card
    if (!fs::exists(f, ec) && fs::exists(old, ec) && fs::file_size(old, ec) == SIZE) {
        fs::copy_file(old, f, ec);
        rt_log("[save] copied the memory card saves: %s\n", ec ? ec.message().c_str() : "ok");
    }
    rt_log("[save] file: %s\n", f.string().c_str());
    return f;
}
static bool exists() {
    std::error_code ec;
    return !saveFile().empty() && fs::exists(saveFile(), ec);
}
static s64 writeAll(u32 src) {
    if (saveFile().empty())
        return -2;
    std::vector<u8> d(SIZE);
    for (u32 k = 0; k < SIZE; k++)
        d[k] = rd8(src + k);
    fs::path tmp = saveFile(), bak = saveFile();
    tmp += ".new";
    bak += ".bak";
    FILE *o = fopen(tmp.string().c_str(), "wb");
    if (!o) {
        rt_log("[save] cannot write %s\n", tmp.string().c_str());
        return -3;
    }
    bool ok = fwrite(d.data(), 1, SIZE, o) == SIZE;
    ok = fclose(o) == 0 && ok;
    std::error_code ec;
    if (ok && exists())
        fs::copy_file(saveFile(), bak, fs::copy_options::overwrite_existing, ec); // the previous version
    if (ok) {
        ec.clear();
        fs::rename(tmp, saveFile(), ec);
    }
    rt_log("[save] write: %s\n", ok && !ec ? "ok" : "FAILED");
    return ok && !ec ? 1 : -3;
}
// list the cards: always one
HLE(00300eb8) {
    wr32(0x4ce46c, 1);
    wr32(0x4911c8, 0);
    wr32(0x4911cc, ~0u);
    wr32(0x4911d0, 1);
}
// free bytes
HLE(00301060) {
    ret(c, 0x800000);
}
// number of save files
HLE(00301170) {
    ret(c, g_saving || exists() ? 1 : 0);
}
// is the running operation done?
HLE(00301498) {
    ret(c, 1);
}
// format
HLE(003013a0) {
    ret(c, 1);
}
// name of the card
HLE(00302ea0) {
    const char *s = "Save Files";
    u32 a = A(1);
    do
        wr8(a++, (u8)*s);
    while (*s++);
}
HLE(00302fd0) { // read: card, name, buffer, offset, size
    FILE *i = exists() ? fopen(saveFile().string().c_str(), "rb") : nullptr;
    std::vector<u8> d(SIZE + 1);
    size_t n = i ? fread(d.data(), 1, SIZE + 1, i) : 0;
    if (i)
        fclose(i);
    if (n != SIZE) {
        rt_log("[save] cannot read the file (%u bytes)\n", (u32)n);
        ret(c, -7);
        return;
    }
    u32 dst = A(2);
    for (u32 k = 0; k < SIZE; k++)
        wr8(dst + k, d[k]);
    ret(c, 1);
}
// write: card, name, buffer, offset, size
HLE(00303130) {
    ret(c, writeAll(A(2)));
}
// create: card, name, icon, buffer
HLE(003030b0) {
    ret(c, writeAll(A(3)));
}
