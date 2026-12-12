// One view per PC (online step 2): in a multiplayer match this PC shows only its own player, full screen, instead of split screen.
// The game still runs every player; only drawing changes.
//   FUN_001ea398(player) -> screen region: 0 full, 1/2 top/bottom half, 3-6 quarters. Used by the HUD (FUN_001e9fa0) and, through
//                           FUN_001eb9f0 -> FUN_002a4138, by each player's camera viewport.
//   FUN_0018dda8(game, n) -> draws player n's view, HUD included (called for every player by FUN_0018dc40). Drawing only (weather,
//                           display lists, particles, projectiles, overlay, 3D engine); no game logic was found in it.
// RK_VIEW=n (1-4): show player n only. Not set: normal split screen.
#include "rt.h"

int g_localPlayer = [] {
    const char *e = getenv("RK_VIEW");
    int n = e ? atoi(e) : 0;
    return n >= 1 && n <= 4 ? n - 1 : -1;
}();

// Only while the match frame is drawn (FUN_0018dc40): the join and car-select screens use the same region function for their panels.
void O_001ea398(R5900 *c);
void O_0018dda8(R5900 *c);
void O_0018dc40(R5900 *c);
static bool g_inMatchDraw = false;

extern int g_vblankCount;
static int g_lastMatchDraw = -1000;
// the match frame was drawn in the last few VBLANKs
bool net_match_active() {
    return g_vblankCount - g_lastMatchDraw < 10;
}

// draw the match frame
void F_0018dc40(R5900 *c) {
    g_inMatchDraw = true;
    g_lastMatchDraw = g_vblankCount;
    O_0018dc40(c);
    g_inMatchDraw = false;
}
// Only this PC's player gets "full screen"; the others keep their split-screen regions (they are not drawn).
// The HUD is drawn apart from the views: core/hud FUN_001d87d0(hud, n) draws player n's multiplayer HUD (health and nitrous bars,
// weapons, kills) and FUN_001d5110(hud, n) its extras, for every player. With every player on region 0 all HUDs landed on the same
// spot and the last one (player 2's full health bar) covered this PC's own. Now only this PC's player's HUD is drawn.
void F_001ea398(R5900 *c) { // screen region of a player (arg: the CPlayer, 0x46fe68 + n*0x1994)
    if (g_localPlayer < 0 || !g_inMatchDraw || arg(c, 0) != 0x46fe68u + (u32)g_localPlayer * 0x1994u) {
        O_001ea398(c);
        return;
    }
    ret(c, 0); // full screen (only the local player is drawn)
}
void O_001d87d0(R5900 *c);
void O_001d5110(R5900 *c);
void F_001d87d0(R5900 *c) {
    if (g_localPlayer >= 0 && g_inMatchDraw && (int)arg(c, 1) != g_localPlayer)
        return;
    O_001d87d0(c);
}
void F_001d5110(R5900 *c) {
    if (g_localPlayer >= 0 && g_inMatchDraw && (int)arg(c, 1) != g_localPlayer)
        return;
    O_001d5110(c);
}
void F_0018dda8(R5900 *c) { // draw player n's view
    if (g_localPlayer >= 0 && g_inMatchDraw && (int)arg(c, 1) != g_localPlayer)
        return;
    static bool said = false;
    if (g_localPlayer >= 0 && !said) {
        said = true;
        rt_log("[view] showing player %d only, full screen\n", g_localPlayer + 1);
    }
    O_0018dda8(c);
}
