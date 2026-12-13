// Players with only the Roadkill (Europe) disc: the port runs the Roadkill (USA) program (SLUS_206.87) it was built from, and the
// Europe disc holds every other file the game reads. The USA program is made from the Europe disc's own program (SLES_518.42) with
// a patch (gen/eupatch.cpp, made at build time by tools/mkpatch.cpp, bsdiff method, about 100 KB). Both files are checked by
// CRC-32, so a different disc version is refused instead of giving a broken program.
#include "rt.h"
#include <zlib.h>
#include <cstring>
#include <vector>

extern const unsigned eu_patch_size;
extern const unsigned char eu_patch[];

bool eu_patch_available() {
    return eu_patch_size > 44;
}

static u32 get32(const unsigned char *p) {
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

static bool inflateTo(const unsigned char *src, u32 zlen, u32 len, std::vector<u8> &out) {
    out.resize(len);
    uLongf n = len;
    return uncompress(out.data(), &n, src, zlen) == Z_OK && n == len;
}

// sles: the Europe program as read from the disc. Returns false (and logs why) if it is not the one the patch was made for.
bool eu_patch_apply(const std::vector<u8> &sles, std::vector<u8> &out) {
    if (!eu_patch_available() || memcmp(eu_patch, "RKP1", 4)) {
        rt_log("[load] this build has no Europe disc patch\n");
        return false;
    }
    const unsigned char *h = eu_patch + 4;
    const u32 srcSize = get32(h), srcCrc = get32(h + 4), dstSize = get32(h + 8), dstCrc = get32(h + 12);
    const u32 cLen = get32(h + 16), cZ = get32(h + 20), dLen = get32(h + 24), dZ = get32(h + 28), eLen = get32(h + 32),
              eZ = get32(h + 36);
    if (sles.size() != srcSize || crc32(0, sles.data(), (uInt)sles.size()) != srcCrc) {
        rt_log("[load] the Europe disc's program is not the expected version (size %zu)\n", sles.size());
        return false;
    }
    if (44 + cZ + dZ + eZ > eu_patch_size)
        return false;
    std::vector<u8> ctrl, diff, extra;
    const unsigned char *p = eu_patch + 44;
    if (!inflateTo(p, cZ, cLen, ctrl) || !inflateTo(p + cZ, dZ, dLen, diff) || !inflateTo(p + cZ + dZ, eZ, eLen, extra))
        return false;
    out.assign(dstSize, 0);
    s64 oldpos = 0, newpos = 0;
    size_t di = 0, ei = 0;
    for (size_t k = 0; k + 12 <= ctrl.size(); k += 12) {
        const s32 x = (s32)get32(&ctrl[k]), y = (s32)get32(&ctrl[k + 4]), z = (s32)get32(&ctrl[k + 8]);
        if (x < 0 || y < 0 || newpos + x + y > dstSize || di + x > diff.size() || ei + y > extra.size())
            return false;
        for (s32 i = 0; i < x; i++) { // matched stretch: old byte + difference
            const s64 o = oldpos + i;
            out[newpos + i] = (u8)(diff[di + i] + (o >= 0 && o < (s64)sles.size() ? sles[o] : 0));
        }
        newpos += x;
        oldpos += x;
        di += x;
        memcpy(&out[newpos], &extra[ei], y); // new bytes
        newpos += y;
        ei += y;
        oldpos += z;
    }
    if (newpos != dstSize || crc32(0, out.data(), (uInt)out.size()) != dstCrc) {
        rt_log("[load] the Europe disc patch gave a wrong result\n");
        return false;
    }
    rt_log("[load] made the USA program from the Europe disc's program\n");
    return true;
}
