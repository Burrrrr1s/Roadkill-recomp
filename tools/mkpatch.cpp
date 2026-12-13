// mkpatch: the difference between two builds of the game program, so the port can make the Roadkill (USA) program it was
// built from (SLUS_206.87) out of the Roadkill (Europe) disc's program (SLES_518.42), for players who only have that disc.
//   mkpatch <from: SLES_518.42> <to: SLUS_206.87> <out: gen/eupatch.cpp>
// The method is bsdiff's (Colin Percival): the new file is walked in stretches that roughly match somewhere in the old one; each
// stretch is stored as byte differences from the old bytes (mostly zeros between two builds of the same code, so they compress
// well), then the bytes with no match are stored as they are. Matches are found through an index of 8-byte sequences instead of
// a suffix array. The three parts (control triples, differences, new bytes) are compressed with zlib.
// Without the "from" file it writes an empty patch: the port then needs the USA disc, as before.
// Output: a C++ file with the patch as a byte array (runtime/eupatch.cpp applies it). It holds bytes of the game's program, so like
// the rest of gen/ it is never uploaded.
#include <zlib.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

typedef uint8_t u8;
typedef uint32_t u32;
typedef int32_t s32;

static std::vector<u8> readFile(const char *p) {
    std::vector<u8> v;
    FILE *f = fopen(p, "rb");
    if (!f)
        return v;
    fseek(f, 0, SEEK_END);
    v.resize(ftell(f));
    fseek(f, 0, SEEK_SET);
    if (!v.empty() && fread(v.data(), 1, v.size(), f) != v.size())
        v.clear();
    fclose(f);
    return v;
}

static std::vector<u8> deflateAll(const std::vector<u8> &in) {
    uLongf n = compressBound((uLong)in.size());
    std::vector<u8> out(n);
    if (compress2(out.data(), &n, in.data(), (uLong)in.size(), 9) != Z_OK) {
        fprintf(stderr, "mkpatch: compression failed\n");
        exit(1);
    }
    out.resize(n);
    return out;
}

static void put32(std::vector<u8> &v, u32 x) {
    for (int k = 0; k < 4; k++)
        v.push_back((u8)(x >> (k * 8)));
}

static void writeCpp(const char *path, const std::vector<u8> &patch) {
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "mkpatch: cannot write %s\n", path);
        exit(1);
    }
    fprintf(f, "// Made by tools/mkpatch.cpp from the game's programs: never upload (see .gitignore).\n");
    fprintf(f, "extern const unsigned eu_patch_size = %u;\n", (unsigned)patch.size());
    fprintf(f, "extern const unsigned char eu_patch[] = {");
    for (size_t i = 0; i < patch.size(); i++)
        fprintf(f, "%s%u,", i % 32 ? "" : "\n", patch[i]);
    fprintf(f, "%s0};\n", patch.empty() ? "" : "\n");
    fclose(f);
}

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: mkpatch <from> <to> <out.cpp>\n");
        return 1;
    }
    const std::vector<u8> old = readFile(argv[1]), neu = readFile(argv[2]);
    if (neu.empty()) {
        fprintf(stderr, "mkpatch: cannot read %s\n", argv[2]);
        return 1;
    }
    if (old.empty()) {
        printf("mkpatch: no %s: empty patch (the Europe disc alone will not be enough)\n", argv[1]);
        writeCpp(argv[3], {});
        return 0;
    }
    const s32 oldsize = (s32)old.size(), newsize = (s32)neu.size();

    // index: every 8-byte sequence of the old file, sorted by its value
    std::vector<std::pair<uint64_t, s32>> idx;
    idx.reserve(old.size());
    for (s32 i = 0; i + 8 <= oldsize; i++) {
        uint64_t k;
        memcpy(&k, &old[i], 8);
        idx.push_back({k, i});
    }
    std::sort(idx.begin(), idx.end());
    // the longest exact match of new[at..] in the old file (up to 64 candidates)
    auto search = [&](s32 at, s32 &pos) -> s32 {
        pos = 0;
        if (at + 8 > newsize)
            return 0;
        uint64_t k;
        memcpy(&k, &neu[at], 8);
        auto it = std::lower_bound(idx.begin(), idx.end(), std::make_pair(k, (s32)-1));
        s32 best = 0;
        for (int n = 0; it != idx.end() && it->first == k && n < 64; ++it, n++) {
            s32 p = it->second, l = 0;
            while (p + l < oldsize && at + l < newsize && old[p + l] == neu[at + l])
                l++;
            if (l > best) {
                best = l;
                pos = p;
            }
        }
        return best;
    };

    std::vector<s32> ctrl;
    std::vector<u8> db, eb;
    s32 scan = 0, len = 0, pos = 0, lastscan = 0, lastpos = 0, lastoffset = 0;
    while (scan < newsize) {
        s32 oldscore = 0, scsc;
        for (scsc = scan += len; scan < newsize; scan++) {
            len = search(scan, pos);
            for (; scsc < scan + len; scsc++)
                if (scsc + lastoffset >= 0 && scsc + lastoffset < oldsize && old[scsc + lastoffset] == neu[scsc])
                    oldscore++;
            if ((len == oldscore && len != 0) || len > oldscore + 8)
                break;
            if (scan + lastoffset >= 0 && scan + lastoffset < oldsize && old[scan + lastoffset] == neu[scan])
                oldscore--;
        }
        if (len != oldscore || scan == newsize) {
            s32 s = 0, Sf = 0, lenf = 0;
            for (s32 i = 0; lastscan + i < scan && lastpos + i < oldsize;) {
                if (old[lastpos + i] == neu[lastscan + i])
                    s++;
                i++;
                if (s * 2 - i > Sf * 2 - lenf) {
                    Sf = s;
                    lenf = i;
                }
            }
            s32 lenb = 0;
            if (scan < newsize) {
                s32 Sb = 0;
                s = 0;
                for (s32 i = 1; scan >= lastscan + i && pos >= i; i++) {
                    if (old[pos - i] == neu[scan - i])
                        s++;
                    if (s * 2 - i > Sb * 2 - lenb) {
                        Sb = s;
                        lenb = i;
                    }
                }
            }
            if (lastscan + lenf > scan - lenb) {
                s32 overlap = (lastscan + lenf) - (scan - lenb), Ss = 0, lens = 0;
                s = 0;
                for (s32 i = 0; i < overlap; i++) {
                    if (neu[lastscan + lenf - overlap + i] == old[lastpos + lenf - overlap + i])
                        s++;
                    if (neu[scan - lenb + i] == old[pos - lenb + i])
                        s--;
                    if (s > Ss) {
                        Ss = s;
                        lens = i + 1;
                    }
                }
                lenf += lens - overlap;
                lenb -= lens;
            }
            for (s32 i = 0; i < lenf; i++)
                db.push_back((u8)(neu[lastscan + i] - old[lastpos + i]));
            const s32 extra = (scan - lenb) - (lastscan + lenf);
            for (s32 i = 0; i < extra; i++)
                eb.push_back(neu[lastscan + lenf + i]);
            ctrl.push_back(lenf);
            ctrl.push_back(extra);
            ctrl.push_back((pos - lenb) - (lastpos + lenf));
            lastscan = scan - lenb;
            lastpos = pos - lenb;
            lastoffset = pos - scan;
        }
    }

    std::vector<u8> cb;
    for (s32 x : ctrl)
        put32(cb, (u32)x);
    const std::vector<u8> cz = deflateAll(cb), dz = deflateAll(db), ez = deflateAll(eb);
    std::vector<u8> patch = {'R', 'K', 'P', '1'};
    put32(patch, (u32)old.size());
    put32(patch, (u32)crc32(0, old.data(), (uInt)old.size()));
    put32(patch, (u32)neu.size());
    put32(patch, (u32)crc32(0, neu.data(), (uInt)neu.size()));
    put32(patch, (u32)cb.size());
    put32(patch, (u32)cz.size());
    put32(patch, (u32)db.size());
    put32(patch, (u32)dz.size());
    put32(patch, (u32)eb.size());
    put32(patch, (u32)ez.size());
    patch.insert(patch.end(), cz.begin(), cz.end());
    patch.insert(patch.end(), dz.begin(), dz.end());
    patch.insert(patch.end(), ez.begin(), ez.end());
    writeCpp(argv[3], patch);
    printf("mkpatch: %zu stretches, %zu matched bytes, %zu new bytes -> patch %zu bytes\n", ctrl.size() / 3, db.size(),
           eb.size(), patch.size());
    return 0;
}
