// Roadkill PC runtime entry: load the ELF image into guest RAM and run the recompiled entry point.
// Usage: roadkill.exe [--iso path] [--elf path] [--host dir]   (the program is read from the disc unless --elf is given)
#include "rt.h"
#include "gfx.h"
#include <vector>
#include <cstdlib>
#include <thread>
#include <filesystem>
#include <chrono>

extern const u32 g_elf_entry;

static std::vector<u8> readFile(const std::string &p) {
    FILE *f = fopen(p.c_str(), "rb");
    if (!f)
        return {};
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<u8> v(n);
    size_t r = fread(v.data(), 1, n, f);
    fclose(f);
    v.resize(r);
    return v;
}

// The disc image: --iso, else iso= in roadkill.cfg, else asked for once with a file dialog (any name). It must be Roadkill (USA)
// (holds SLUS_206.87, the program the port was built from) or Roadkill (Europe) (holds SLES_518.42, which eupatch.cpp turns into
// SLUS_206.87; every other file the game reads is on that disc too). Scripted tests (RK_INPUT) never ask: they fall back to the
// development copies.
std::string window_exe_dir();
std::string window_iso_path();
void window_set_iso_path(const std::string &s);
bool window_pick_iso(std::string &path, const std::string &message, const char *title = nullptr);
static const char *const PROGRAM = "SLUS_206.87", *const PROGRAM_EU = "SLES_518.42";
bool eu_patch_available();
bool eu_patch_apply(const std::vector<u8> &sles, std::vector<u8> &out); // eupatch.cpp
static std::vector<u8> readDiscFile(const char *name) {
    u32 lsn, size;
    std::vector<u8> v;
    if (!iso_find(name, lsn, size))
        return v;
    v.resize((size + 2047) / 2048 * 2048);
    if (iso_read(lsn, (u32)(v.size() / 2048), v.data()))
        v.resize(size);
    else
        v.clear();
    return v;
}
// USA disc, or the Europe disc release the patch was made for (checked by making the program once)
static bool isoGood(const std::string &p) {
    u32 lsn, size;
    if (p.empty() || !iso_open(p))
        return false;
    if (iso_find(PROGRAM, lsn, size))
        return true;
    std::vector<u8> eu = eu_patch_available() ? readDiscFile(PROGRAM_EU) : std::vector<u8>(), out;
    return !eu.empty() && eu_patch_apply(eu, out);
}
static std::string g_disc; // the disc image in use
const std::string &disc_image() {
    return g_disc;
}

// Test runs (RK_INPUT) never show the file dialog: they look for disc images in RK_DISC_DIR, or in a "disc" folder next to
// the source folder (build\test\roadkill.exe -> ..\..\..\disc).
std::string test_disc_dir() {
    if (const char *d = getenv("RK_DISC_DIR"))
        return d;
    return (std::filesystem::path(window_exe_dir()) / ".." / ".." / ".." / "disc").lexically_normal().string();
}
int main(int argc, char **argv) {
    std::string elf, iso;
    g_hostDir =
        window_exe_dir() + "/host"; // host0: files and the old memory card, beside the exe (saves: savefile.cpp)
    for (int k = 1; k + 1 < argc; k += 2) {
        std::string a = argv[k];
        if (a == "--elf")
            elf = argv[k + 1];
        else if (a == "--iso")
            iso = argv[k + 1];
        else if (a == "--host")
            g_hostDir = argv[k + 1];
    }
    const bool test = getenv("RK_INPUT") != nullptr;
    if (iso.empty()) {
        std::string saved = window_iso_path();
        if (isoGood(saved))
            iso = saved;
        else if (test) {
            std::error_code ec; // any image in the test disc folder that holds the program
            for (auto &e : std::filesystem::directory_iterator(test_disc_dir(), ec))
                if (isoGood(e.path().string())) {
                    iso = e.path().string();
                    break;
                }
        } else {
            std::string msg = saved.empty() ? "Roadkill needs your Roadkill PlayStation 2 disc image, USA or Europe "
                                              "(.iso).\n\nChoose it on the next screen. You will only be asked once."
                                            : "The Roadkill disc image can't be found any more:\n\n" + saved +
                                                  "\n\nPlease choose it again.";
            for (;;) {
                std::string p;
                if (!window_pick_iso(p, msg))
                    return 1; // cancelled
                if (isoGood(p)) {
                    iso = p;
                    window_set_iso_path(p);
                    break;
                }
                msg = "That file isn't a Roadkill (USA or Europe) PlayStation 2 disc image, or it is a release this "
                      "version can't use:\n\n" +
                      p + "\n\nPlease choose the .iso of the game.";
            }
        }
    }
    g_log = fopen("roadkill.log", "w");
    g_ram = (u8 *)calloc(RAM_SIZE, 1);
    g_spr = (u8 *)calloc(0x4000, 1);
    hw_init();
    gs_init();

    if (!isoGood(iso))
        rt_log("[load] WARNING: cannot open ISO %s\n", iso.c_str());
    // textures\ beside the exe
    else {
        g_disc = iso;
        rt_log("[load] disc image %s\n", iso.c_str());
        void texextract_start();
        texextract_start();
    }
    std::vector<u8> e;
    if (!elf.empty())
        e = readFile(elf);
    else { // the game program, straight from the disc (Europe disc: made from its own program)
        e = readDiscFile(PROGRAM);
        elf = std::string(PROGRAM) + " on the disc";
        if (e.empty()) {
            std::vector<u8> eu = readDiscFile(PROGRAM_EU);
            if (!eu.empty() && !eu_patch_apply(eu, e))
                e.clear();
            elf = std::string(PROGRAM) + " made from " + PROGRAM_EU;
        }
    }
    if (e.size() < 0x34) {
        rt_log("cannot read ELF %s\n", elf.c_str());
        return 1;
    }
    u32 phoff;
    u16 phnum;
    memcpy(&phoff, &e[0x1c], 4);
    memcpy(&phnum, &e[0x2c], 2);
    for (int k = 0; k < phnum; k++) {
        u32 b = phoff + k * 32, type, off, vaddr, filesz, memsz;
        memcpy(&type, &e[b], 4);
        memcpy(&off, &e[b + 4], 4);
        memcpy(&vaddr, &e[b + 8], 4);
        memcpy(&filesz, &e[b + 16], 4);
        memcpy(&memsz, &e[b + 20], 4);
        if (type != 1 || vaddr + memsz > RAM_SIZE)
            continue;
        memcpy(g_ram + vaddr, &e[off], filesz);
        rt_log("[load] segment %08x filesz=%x memsz=%x\n", vaddr, filesz, memsz);
    }

    R5900 *c = &g_ctx;
    memset(c, 0, sizeof *c);
    c->vf[0].f[3] = 1.0f;
    c->cop0[12] = 0x70030c13;
    c->cop0[15] = 0x2e20;
    c->fcr31 = 0x01000001;
    std::thread([] { // watchdog: report where the guest is
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            rt_log("[watchdog] in %s  ra=%s  sp=%08x\n", rt_funcname(g_ctx.pc).c_str(),
                   rt_funcname(g_ctx.r[31].w[0]).c_str(), g_ctx.r[29].w[0]);
        }
    })
        .detach();
    rt_log("[run] entry %08x\n", g_elf_entry);
    rt_call_indirect(c, g_elf_entry, 0);
    rt_log("[run] entry point returned (v0=%d)\n", c->r[2].sw[0]);
    if (g_log)
        fclose(g_log);
    return 0;
}
