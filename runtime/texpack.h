// Replacement textures (texpack.cpp)
#pragma once
#include "ps2rt.h"
#include <vector>
struct ID3D11Device;
struct ID3D11Texture2D;
struct TexDone {
    u64 key;
    ID3D11Texture2D *tex;
    u32 bytes;
};
void texpack_init(ID3D11Device *dev);
void texpack_request(u64 key, const u32 *rgba, int w, int h);   // a game texture was made: is there a replacement?
bool texpack_take(std::vector<TexDone> &out);                   // replacements that finished loading
void texpack_stats(u64 &known, u64 &unknown);
