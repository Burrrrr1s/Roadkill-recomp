// ISO 9660 reader over the user's disc image (2048-byte sectors).
#include "rt.h"
#include <cctype>
#include <vector>
#include <mutex>

static FILE *g_iso;
static u32 g_rootLsn, g_rootSize;

static std::mutex g_isoMx; // the game and the texture extraction (texextract.cpp) read at once
bool iso_read(u32 lsn, u32 sectors, u8 *dst) {
    std::lock_guard<std::mutex> lk(g_isoMx);
    if (!g_iso)
        return false;
    if (_fseeki64(g_iso, (long long)lsn * 2048, SEEK_SET))
        return false;
    return fread(dst, 2048, sectors, g_iso) == sectors;
}
bool iso_open(const std::string &path) {
    if (g_iso) {
        fclose(g_iso);
        g_iso = nullptr;
    }
    g_iso = fopen(path.c_str(), "rb");
    if (!g_iso)
        return false;
    u8 pvd[2048];
    if (!iso_read(16, 1, pvd) || memcmp(pvd + 1, "CD001", 5) != 0) {
        fclose(g_iso);
        g_iso = nullptr;
        return false;
    }
    memcpy(&g_rootLsn, pvd + 156 + 2, 4);
    memcpy(&g_rootSize, pvd + 156 + 10, 4);
    return true;
}
static std::string upper(std::string s) {
    for (auto &ch : s)
        ch = (char)toupper((unsigned char)ch);
    return s;
}

// name like "\DATA.POD;1", "cdrom0:\VIDEO\INTRO.PSS;1", "/video/intro.pss"
bool iso_find(const std::string &nameIn, u32 &lsn, u32 &size) {
    std::string name = nameIn;
    auto colon = name.find(':');
    if (colon != std::string::npos)
        name = name.substr(colon + 1);
    for (auto &ch : name)
        if (ch == '/')
            ch = '\\';
    std::vector<std::string> parts;
    std::string cur;
    for (char ch : name) {
        if (ch == '\\') {
            if (!cur.empty())
                parts.push_back(cur);
            cur.clear();
        } else
            cur += ch;
    }
    if (!cur.empty())
        parts.push_back(cur);
    u32 dirLsn = g_rootLsn, dirSize = g_rootSize;
    for (size_t p = 0; p < parts.size(); p++) {
        std::string want = upper(parts[p]);
        auto semi = want.find(';');
        if (semi != std::string::npos)
            want = want.substr(0, semi);
        std::vector<u8> d(((dirSize + 2047) / 2048) * 2048);
        if (!iso_read(dirLsn, (u32)(d.size() / 2048), d.data()))
            return false;
        bool found = false;
        for (u32 o = 0; o < dirSize;) {
            u8 len = d[o];
            if (len == 0) {
                o = (o / 2048 + 1) * 2048;
                continue;
            }
            u8 nl = d[o + 32];
            std::string n((const char *)&d[o + 33], nl);
            auto s2 = n.find(';');
            if (s2 != std::string::npos)
                n = n.substr(0, s2);
            if (!n.empty() && n.back() == '.')
                n.pop_back();
            if (upper(n) == want) {
                memcpy(&lsn, &d[o + 2], 4);
                memcpy(&size, &d[o + 10], 4);
                bool isDir = d[o + 25] & 2;
                if (p + 1 < parts.size()) {
                    if (!isDir)
                        return false;
                    dirLsn = lsn;
                    dirSize = size;
                }
                found = true;
                break;
            }
            o += len;
        }
        if (!found)
            return false;
    }
    return true;
}
