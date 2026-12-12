#pragma once
#include "ps2rt.h"
enum { DUALSENSE_MAX = 4 };
struct DualSense {
    u8 lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80, l2 = 0, r2 = 0, hat = 8, face = 0, more = 0, touch = 0;
};
bool dualsense_read(int i, DualSense &s);        // controller i (0..3); false = not connected
void dualsense_rumble(int i, u8 small, u8 big);
