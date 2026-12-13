// Languages (docs/18). The US program already has the game's translation system (newmsg.cpp): at start FUN_001c90b8(".\msglist.txt")
// reads lines  "English text", "translated text"  into two tables, sorted by the English text: keys at 0x5aca78, texts at 0x5ae9b8
// (2000 each), count at 0x4cc448, one guest buffer at 0x4cc44c. FUN_001c9608(text) finds a text by binary search (strcmp) and
// returns the translation, or the text itself. Some 560 places call it, so all of the game's text goes through it. The US disc has
// no msglist.txt (engtxt.pod holds only its build list), so nothing is translated there.
// The Europe disc (SLES_518.42) has the lists: fretxt.pod, spatxt.pod, itatxt.pod, each with one MSGLIST.TXT (Windows-1252).
// Option "Language" (hle.cpp) picks one; the table is filled here from that list, plus the texts this port added (OURS).
// The list is read once from the Europe disc image and kept as languages\<name>.txt beside the exe; later starts read that file,
// and the disc is no longer needed. The image: eu_iso= in roadkill.cfg, else any .iso beside the US one that holds SLES_518.42,
// else the player is asked for it.
#include "rt.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstring>
#include <algorithm>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
namespace fs = std::filesystem;

std::string window_exe_dir();
std::string test_disc_dir();
std::string window_iso_path();
int window_language();
void window_set_language(int l);
std::string window_eu_iso();
void window_set_eu_iso(const std::string &s);
bool window_pick_iso(std::string &path, const std::string &message, const char *title);
void F_0032ca58(R5900 *c);
void F_0032fad8(R5900 *c);
void O_001c90b8(R5900 *c);

static const char *POD[] = {nullptr, "FRETXT.POD", "SPATXT.POD", "ITATXT.POD"};
static const char *CACHE[] = {nullptr, "french.txt", "spanish.txt", "italian.txt"};
const char *lang_name(int l) {
    static const char *n[] = {"English",
                              "Fran\xe7"
                              "ais",
                              "Espa\xf1ol", "Italiano"};
    return n[l & 3];
}

// ------------------------------------------------------------------ the texts this port added (UTF-8 here, Windows-1252 in the game)
// Menu rows hold 63 characters; the lines at the bottom of the screen 75.
struct Tr {
    const char *en, *fr, *es, *it;
};
static const Tr OURS[] = {
    {"Game Volume", "Volume du jeu", "Volumen del juego", "Volume del gioco"},
    {"Resolution", "Résolution", "Resolución", "Risoluzione"},
    {"Audio", "Audio", "Audio", "Audio"},
    {"Language", "Langue", "Idioma", "Lingua"},
    {"Online Name", "Nom en ligne", "Nombre en línea", "Nome online"},
    {"Original", "Originale", "Original", "Originale"},
    {"Mono", "Mono", "Mono", "Mono"},
    {"Stereo", "Stéréo", "Estéreo", "Stereo"},
    {"Quit Game", "Quitter le jeu", "Salir del juego", "Esci dal gioco"},
    {"Press again to go to the title (unsaved progress is lost)",
     "Appuyez à nouveau : retour au titre (progression perdue)",
     "Pulsa otra vez: volver al título (se pierde lo no guardado)",
     "Premi di nuovo: torna al titolo (progressi non salvati persi)"},
    {"Press again to quit (unsaved progress is lost)", "Appuyez à nouveau pour quitter (progression perdue)",
     "Pulsa otra vez para salir (se pierde lo no guardado)", "Premi di nuovo per uscire (progressi non salvati persi)"},
    {"Change", "Modifier", "Cambiar", "Cambia"},
    {"Save Game (not during a mission)", "Sauvegarder (pas pendant une mission)",
     "Guardar partida (no durante una misión)", "Salva partita (non durante una missione)"},
    {"Are you sure you want\nto replace this save?", "Remplacer cette sauvegarde ?",
     "¿Seguro que quieres\nsustituir esta partida?", "Vuoi davvero\nsostituire questo salvataggio?"},
    {"Save/Load", "Parties", "Partidas", "Partite"}, // a pause tab: short, or it runs into its neighbours
    {"Online", "En ligne", "En línea", "Online"},
    {"Your name for online games:", "Votre nom pour jouer en ligne :", "Tu nombre para jugar en línea:",
     "Il tuo nome per il gioco online:"},
    {"Type a name, or Up/Down and Left/Right on the controller",
     "Tapez un nom, ou Haut/Bas et Gauche/Droite à la manette",
     "Escribe un nombre, o Arriba/Abajo e Izquierda/Derecha en el mando",
     "Scrivi un nome, o Su/Giù e Sinistra/Destra sul controller"},
    {"Enter/X: OK    Esc/Circle: back    (change it later in Options)",
     "Entrée/X : OK    Echap/Rond : retour    (modifiable dans Options)",
     "Intro/X: OK    Esc/Círculo: atrás    (cámbialo luego en Opciones)",
     "Invio/X: OK    Esc/Cerchio: indietro    (modificalo in Opzioni)"},
    {"Join a game", "Rejoindre une partie", "Unirse a una partida", "Unisciti a una partita"},
    {"Enter the host's code:", "Entrez le code de l'hôte :", "Introduce el código del anfitrión:",
     "Inserisci il codice dell'host:"},
    {"Type the 8 digits, or Up/Down and Left/Right on the controller",
     "Tapez les 8 chiffres, ou Haut/Bas et Gauche/Droite à la manette",
     "Escribe los 8 dígitos, o Arriba/Abajo e Izquierda/Derecha en el mando",
     "Scrivi le 8 cifre, o Su/Giù e Sinistra/Destra sul controller"},
    {"Enter/X: join    Esc/Triangle: back", "Entrée/X : rejoindre    Echap/Triangle : retour",
     "Intro/X: unirse    Esc/Triángulo: atrás", "Invio/X: unisciti    Esc/Triangolo: indietro"},
    {"Online (same network)", "En ligne (même réseau)", "En línea (misma red)", "Online (stessa rete)"},
    {"Split-Screen", "Ecran partagé", "Pantalla dividida", "Schermo diviso"},
    {"Host a game", "Héberger une partie", "Crear una partida", "Ospita una partita"},
    {"Host: get a code for the other players.  Join: type their code.",
     "Héberger : un code pour les autres joueurs.  Rejoindre : tapez son code.",
     "Crear: obtén un código para los demás.  Unirse: escribe su código.",
     "Ospita: ricevi un codice da dare.  Unisciti: scrivi il codice."},
    {"All PCs must be on the same home network (up to 4).",
     "Tous les PC doivent être sur le même réseau local (4 max).",
     "Todos los PC deben estar en la misma red local (4 máx.).",
     "Tutti i PC devono essere sulla stessa rete locale (max 4)."},
    {"Joined: %s", "Ont rejoint : %s", "Unidos: %s", "Entrati: %s"},
    {"that game is full (4 players)", "cette partie est complète (4 joueurs)", "esa partida está llena (4 jugadores)",
     "quella partita è piena (4 giocatori)"},
    {"Online: the host is choosing the arena", "En ligne : l'hôte choisit l'arène",
     "En línea: el anfitrión elige la arena", "Online: l'host sta scegliendo l'arena"},
    {"Online player", "Joueur en ligne", "Jugador en línea", "Giocatore online"},
    {"Name: %s   (change it in Options)", "Nom : %s   (modifiable dans Options)", "Nombre: %s   (cámbialo en Opciones)",
     "Nome: %s   (modificalo in Opzioni)"},
    {"Online: Host   Your code: %s", "En ligne : hôte   Votre code : %s", "En línea: anfitrión   Tu código: %s",
     "Online: host   Il tuo codice: %s"},
    {"Online: Join", "En ligne : rejoindre", "En línea: unirse", "Online: unisciti"},
    {"Online: Join   Code: %s", "En ligne : rejoindre   Code : %s", "En línea: unirse   Código: %s",
     "Online: unisciti   Codice: %s"},
    {"Problem: %s", "Problème : %s", "Problema: %s", "Problema: %s"},
    {"network not available", "réseau indisponible", "red no disponible", "rete non disponibile"},
    {"port %s is in use", "le port %s est déjà utilisé", "el puerto %s está en uso", "la porta %s è in uso"},
    {"cannot find %s", "introuvable : %s", "no se encuentra %s", "impossibile trovare %s"},
    {"%s joined as player %s", "%s a rejoint la partie (joueur %s)", "%s se unió como jugador %s",
     "%s è entrato come giocatore %s"},
    {"%s is ready", "%s est prêt", "%s está listo", "%s è pronto"},
    {"Online player connected, choosing a car", "Joueur en ligne connecté, choix du véhicule",
     "Jugador en línea conectado, eligiendo vehículo", "Giocatore online connesso, sceglie il veicolo"},
    {"Waiting for a player: give them the code", "En attente d'un joueur : donnez-lui le code",
     "Esperando a un jugador: dale el código", "In attesa di un giocatore: dagli il codice"},
    {"No game with this code on this network yet. Still looking...",
     "Aucune partie avec ce code sur ce réseau. Recherche en cours...",
     "Aún no hay partida con este código en esta red. Buscando...",
     "Nessuna partita con questo codice su questa rete. Ricerca..."},
    {"Looking for the game on this network...", "Recherche de la partie sur ce réseau...",
     "Buscando la partida en esta red...", "Ricerca della partita su questa rete..."},
    {"Connected: press START and choose a car", "Connecté : appuyez sur START et choisissez un véhicule",
     "Conectado: pulsa START y elige un vehículo", "Connesso: premi START e scegli un veicolo"},
    {"Connecting...", "Connexion...", "Conectando...", "Connessione..."},
    {"Code: %s", "Code : %s", "Código: %s", "Codice: %s"},
    {"Player %s", "Joueur %s", "Jugador %s", "Giocatore %s"},
};

static std::string to1252(const char *s) { // UTF-8 -> the game's Windows-1252
    std::string o;
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        u32 cp = *p++;
        if (cp >= 0xc0) {
            int n = cp >= 0xf0 ? 3 : cp >= 0xe0 ? 2 : 1;
            cp &= 0x3f >> n;
            while (n-- && (*p & 0xc0) == 0x80)
                cp = cp << 6 | (*p++ & 0x3f);
        }
        o += cp < 0x100 ? (char)cp : cp == 0x2019 ? '\x92' : cp == 0x2026 ? '\x85' : '?';
    }
    return o;
}

// ------------------------------------------------------------------ the Europe disc
// A file in the root folder of a disc image. out null: only whether it is there.
static bool isoFile(const std::string &path, const char *name, std::vector<u8> *out) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f)
        return false;
    auto rd = [&](u64 off, size_t n, void *d) {
        return !_fseeki64(f, (long long)off, SEEK_SET) && fread(d, 1, n, f) == n;
    };
    u8 pvd[2048];
    bool ok = false;
    if (rd(16 * 2048, 2048, pvd) && !memcmp(pvd + 1, "CD001", 5)) {
        u32 rl, rs;
        memcpy(&rl, pvd + 158, 4);
        memcpy(&rs, pvd + 166, 4);
        std::vector<u8> d(rs);
        if (rs < (1u << 20) && rd((u64)rl * 2048, rs, d.data()))
            for (u32 o = 0; o + 33 < rs;) {
                if (!d[o]) {
                    o = (o / 2048 + 1) * 2048;
                    continue;
                }
                std::string n((const char *)&d[o + 33], std::min<size_t>(d[o + 32], rs - o - 33));
                if (n.find(';') != std::string::npos)
                    n.resize(n.find(';'));
                if (!n.empty() && n.back() == '.')
                    n.pop_back();
                if (!_stricmp(n.c_str(), name)) {
                    u32 l, s;
                    memcpy(&l, &d[o + 2], 4);
                    memcpy(&s, &d[o + 10], 4);
                    ok = !out || (s < (64u << 20) && (out->resize(s), rd((u64)l * 2048, s, out->data())));
                    break;
                }
                o += d[o];
            }
    }
    fclose(f);
    return ok;
}
static bool isEurope(const std::string &p) {
    return isoFile(p, "SLES_518.42", nullptr);
}
const std::string &disc_image(); // main.cpp: the disc the game runs from
static std::string findEurope() {
    if (isEurope(disc_image()))
        return disc_image(); // playing from the Europe disc itself
    std::string p = window_eu_iso();
    if (!p.empty() && isEurope(p))
        return p;
    std::vector<fs::path> dirs;
    std::string us = window_iso_path();
    if (!us.empty())
        dirs.push_back(fs::path(us).parent_path());
    dirs.push_back(fs::path(window_exe_dir()));
    if (getenv("RK_INPUT"))
        dirs.push_back(test_disc_dir()); // test runs: main.cpp
    for (auto &d : dirs) {
        std::error_code ec;
        for (auto &e : fs::directory_iterator(d, ec)) {
            std::string s = e.path().string(), x = e.path().extension().string();
            if (_stricmp(x.c_str(), ".iso") || !isEurope(s))
                continue;
            window_set_eu_iso(s);
            return s;
        }
    }
    return "";
}
static bool podFile(const std::vector<u8> &pod, const char *name,
                    std::string &out) { // one file of a POD3 archive (docs/04)
    auto U = [&](size_t p) {
        u32 v = 0;
        if (p + 4 <= pod.size())
            memcpy(&v, &pod[p], 4);
        return v;
    };
    if (pod.size() < 0x120 || memcmp(pod.data(), "POD3", 4))
        return false;
    u32 n = U(0x58), idx = U(0x108);
    for (u32 k = 0; k < n; k++) {
        u32 no = U(idx + k * 20), size = U(idx + k * 20 + 4), off = U(idx + k * 20 + 8);
        std::string nm;
        for (size_t p = idx + n * 20 + no; p < pod.size() && pod[p]; p++)
            nm += (char)pod[p];
        if (nm.size() >= strlen(name) && !_stricmp(nm.c_str() + nm.size() - strlen(name), name) &&
            (u64)off + size <= pod.size()) {
            out.assign((const char *)&pod[off], size);
            return true;
        }
    }
    return false;
}
static bool readFile(const fs::path &p, std::string &out) {
    FILE *f = _wfopen(p.c_str(), L"rb");
    if (!f)
        return false;
    char b[65536];
    size_t n;
    out.clear();
    while ((n = fread(b, 1, sizeof b, f)) > 0)
        out.append(b, n);
    fclose(f);
    return true;
}
static bool g_asked; // the player was asked for the Europe disc this session
static bool listText(int l, bool ask, std::string &text) {
    fs::path cache = fs::path(window_exe_dir()) / "languages" / CACHE[l];
    if (readFile(cache, text) && !text.empty())
        return true;
    std::string eu = findEurope();
    if (eu.empty() && ask && !g_asked && !getenv("RK_INPUT")) {
        g_asked = true;
        std::string p;
        if (window_pick_iso(p,
                            "French, Spanish and Italian text comes from the Europe disc of Roadkill (SLES-51842).\n\n"
                            "Choose your Roadkill (Europe) disc image next. It is needed only once.",
                            "Where is your Roadkill (Europe) disc image?")) {
            if (isEurope(p)) {
                window_set_eu_iso(p);
                eu = p;
            } else
                MessageBoxA(nullptr, "That file is not the Europe disc of Roadkill.", "Roadkill recomp",
                            MB_OK | MB_ICONWARNING);
        }
    }
    std::vector<u8> pod;
    if (eu.empty() || !isoFile(eu, POD[l], &pod) || !podFile(pod, "MSGLIST.TXT", text))
        return false;
    std::error_code ec;
    fs::create_directories(cache.parent_path(), ec);
    if (FILE *f = _wfopen(cache.c_str(), L"wb")) {
        fwrite(text.data(), 1, text.size(), f);
        fclose(f);
    }
    rt_log("[lang] %s text from %s\n", CACHE[l], eu.c_str());
    return true;
}
// lines  "key", "text"  as the game reads them: \n \t \' \\ inside, a quote ends the text
static void parse(const std::string &t, std::map<std::string, std::string> &out) {
    size_t p = 0;
    auto str = [&](std::string &s) {
        while (p < t.size() && (t[p] == ' ' || t[p] == '\t'))
            p++;
        if (p >= t.size() || t[p] != '"')
            return false;
        s.clear();
        for (p++; p < t.size() && t[p] != '"'; p++) {
            if ((unsigned char)t[p] < 0x20)
                return false;
            if (t[p] == '\\' && p + 1 < t.size()) {
                char e = t[++p];
                s += e == 'n' ? '\n' : e == 't' ? '\t' : e;
            } else
                s += t[p];
        }
        return p++ < t.size();
    };
    while (p < t.size()) {
        size_t eol = t.find('\n', p);
        if (eol == std::string::npos)
            eol = t.size();
        std::string k, v;
        if (str(k)) {
            while (p < eol && (t[p] == ' ' || t[p] == '\t'))
                p++;
            if (p < eol && t[p] == ',') {
                p++;
                if (str(v) && !k.empty())
                    out[k] = v;
            }
        }
        p = eol + 1;
    }
}

// ------------------------------------------------------------------ the tables
static std::mutex g_mx;
static std::unordered_map<std::string, std::string> g_tr,
    g_back; // English -> shown, and shown -> English (for texts already on screen)
std::string tr(const std::string &en) {
    std::lock_guard<std::mutex> lk(g_mx);
    auto i = g_tr.find(en);
    return i == g_tr.end() ? en : i->second;
}
std::string trf(const char *fmt, const std::string &a, const std::string &b) { // a translated "...%s...%s..."
    std::string f = tr(fmt), o;
    int n = 0;
    for (size_t i = 0; i < f.size(); i++) {
        if (f[i] == '%' && i + 1 < f.size() && f[i + 1] == 's') {
            o += n++ ? b : a;
            i++;
        } else
            o += f[i];
    }
    return o;
}
// a text the game already put on screen (menu rows, tab names): to the language now in use
std::string lang_retranslate(const std::string &shown) {
    std::lock_guard<std::mutex> lk(g_mx);
    auto b = g_back.find(shown);
    const std::string &en = b == g_back.end() ? shown : b->second;
    auto i = g_tr.find(en);
    return i == g_tr.end() ? en : i->second;
}
static int g_lang = -1;
int lang_current() {
    return g_lang < 0 ? 0 : g_lang;
}
// Fill the game's tables for language l. False: its text could not be found (the game then has none: English).
static bool fill(R5900 *c, int l, bool ask) {
    std::map<std::string, std::string> m;
    bool ok = true;
    if (l > 0) {
        std::string text;
        ok = listText(l, ask, text);
        if (ok) {
            parse(text, m);
            for (auto &o : OURS)
                m[o.en] = to1252(l == 1 ? o.fr : l == 2 ? o.es : o.it);
        } else
            rt_log("[lang] no %s text (Europe disc not found)\n", CACHE[l]);
    }
    if (u32 old = rd32(0x4cc44c)) {
        c->r[4].sd[0] = (s32)old;
        F_0032fad8(c);
    }
    wr32(0x4cc44c, 0);
    wr32(0x4cc448, 0);
    {
        std::lock_guard<std::mutex> lk(g_mx);
        std::unordered_map<std::string, std::string> back;
        for (auto &[k, v] : g_tr)
            back[v] = k; // what is on screen now -> its English text
        for (auto &[k, v] : g_back)
            if (!back.count(k))
                back[k] = v;
        g_back.swap(back);
        g_tr.clear();
        for (auto &[k, v] : m)
            g_tr[k] = v;
    }
    g_lang = ok ? l : 0;
    if (m.empty())
        return ok;
    size_t bytes = 0, n = 0;
    for (auto &[k, v] : m) {
        if (++n > 2000)
            break;
        bytes += k.size() + v.size() + 2;
    }
    c->r[4].sd[0] = (s64)bytes;
    F_0032ca58(c); // the game's malloc, as FUN_001c90b8 (freed by FUN_001c95d0 on exit)
    u32 buf = c->r[2].w[0];
    if (!buf) {
        rt_log("[lang] no memory for %zu bytes\n", bytes);
        return false;
    }
    u32 at = buf;
    n = 0;
    for (auto &[k, v] : m) { // std::map order = strcmp order, as the game's search needs
        if (n == 2000)
            break;
        wr32(0x5aca78 + (u32)n * 4, at);
        for (char ch : k)
            wr8(at++, (u8)ch);
        wr8(at++, 0);
        wr32(0x5ae9b8 + (u32)n * 4, at);
        for (char ch : v)
            wr8(at++, (u8)ch);
        wr8(at++, 0);
        n++;
    }
    wr32(0x4cc44c, buf);
    wr32(0x4cc448, (u32)n);
    rt_log("[lang] %s: %zu texts\n", lang_name(l), n);
    return ok;
}
// The Language row: step to the next language. One whose text cannot be found is skipped (after asking for the disc once).
// Texts the game copied once at start, in the game object (rd32(0x4cb850)), FUN_001919a0: control names at +0x59a4 + i*0x20 from the
// English ones at +0x5504 (37, 31 characters), and the names of the controller layouts ("Default"...) at +0x5f70 + k*0x14c (+0x660c of them).
static void refreshCopies() {
    u32 g = rd32(0x4cb850);
    if (!g)
        return;
    auto put = [](u32 a, const std::string &s) {
        size_t i = 0;
        for (; i < s.size() && i < 31; i++)
            wr8(a + (u32)i, (u8)s[i]);
        wr8(a + (u32)i, 0);
    };
    for (u32 i = 0; i < 37; i++) {
        std::string en = guest_str(g + 0x5504 + i * 0x20, 32);
        if (!en.empty())
            put(g + 0x59a4 + i * 0x20, tr(en));
    }
    for (u32 k = 0, n = std::min(rd32(g + 0x660c), 8u); k < n; k++) {
        u32 a = g + 0x5f70 + k * 0x14c;
        put(a, lang_retranslate(guest_str(a, 32)));
    }
}
void lang_step(R5900 *c, int d) {
    int l = lang_current();
    for (int tries = 0; tries < 4; tries++) {
        l = (l + d + 4) % 4;
        if (fill(c, l, true))
            break;
    }
    refreshCopies();
    window_set_language(lang_current());
}
// Text of the message boxes (tutorial, missions) goes through font functions that take a character: FUN_00189b58 and
// FUN_0018b0d0 (draw one character), FUN_0018bdb8 and FUN_0018bdf0 (its width). Their callers pass a signed char, so every byte
// from 0x80 up (é, à, ô...) arrived as -128..-1: the first three ignore it as being above 0xff (no letter, no width), the
// last reads the glyph table before its start (no letter). The US font has
// those letters; here such a value is made 0..255 again (anything else passes unchanged).
static void charArg(R5900 *c) {
    s64 v = (s64)c->r[5].d[0];
    if (v < 0 && v >= -128)
        c->r[5].d[0] = (u64)v & 0xff;
}
void O_00189b58(R5900 *c);
void O_0018bdb8(R5900 *c);
void O_0018bdf0(R5900 *c);
void O_0018b0d0(R5900 *c);
void F_0018b0d0(R5900 *c) {
    charArg(c);
    O_0018b0d0(c);
}
void F_00189b58(R5900 *c) {
    charArg(c);
    O_00189b58(c);
}
void F_0018bdb8(R5900 *c) {
    charArg(c);
    O_0018bdb8(c);
}
void F_0018bdf0(R5900 *c) {
    charArg(c);
    O_0018bdf0(c);
} // Mission help texts contain placeholders for controls: "Press [Hand Brake] to use the handbrake." The script command
// (FUN_0017b048) replaces each one with the button (FUN_001ed008(player, name) returns its text, e.g. "touche L1" or an icon
// code) and keeps the result; the translation is looked up later, on that finished text, which is not in the list (its keys
// keep the placeholders). So each replacement is remembered here, and a lookup that finds nothing (FUN_001c9608 returns the text
// itself) is tried again with the placeholders put back. The translation then gets the same buttons, and is kept in game
// memory (malloc, once per text) so the returned pointer stays valid.
static std::map<std::string, std::string> g_controlText; // button text -> "[name]"
static std::map<std::string, u32> g_helpCopy; // finished translated text -> its copy in game memory
void O_001ed008(R5900 *c);
void F_001ed008(R5900 *c) {
    u32 name = (u32)c->r[5].d[0];
    O_001ed008(c);
    u32 text = c->r[2].w[0];
    if (text && name) {
        std::string t = guest_str(text, 256), n = guest_str(name, 256);
        if (!t.empty() && !n.empty())
            g_controlText[t] = "[" + n + "]";
    }
}
static bool replaceAll(std::string &s, const std::string &from, const std::string &to) {
    bool any = false;
    for (size_t p = 0; !from.empty() && (p = s.find(from, p)) != std::string::npos; p += to.size()) {
        s.replace(p, from.size(), to);
        any = true;
    }
    return any;
}
void O_001c9608(R5900 *c);
void F_001c9608(R5900 *c) {
    u32 key = (u32)c->r[4].d[0];
    O_001c9608(c);
    if (lang_current() == 0 || g_controlText.empty() || c->r[2].w[0] != key || !key)
        return;
    std::string text = guest_str(key, 1024), withNames = text;
    bool any = false;
    for (auto &[button, name] : g_controlText)
        any |= replaceAll(withNames, button, name);
    if (!any)
        return;
    std::string tr_;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto i = g_tr.find(withNames);
        if (i == g_tr.end())
            return;
        tr_ = i->second;
    }
    for (auto &[button, name] : g_controlText)
        replaceAll(tr_, name, button);
    auto copy = g_helpCopy.find(tr_);
    if (copy == g_helpCopy.end()) {
        c->r[4].sd[0] = (s64)(tr_.size() + 1);
        F_0032ca58(c);
        u32 buf = c->r[2].w[0];
        if (!buf) {
            c->r[2].sd[0] = (s32)key;
            return;
        }
        for (size_t i = 0; i <= tr_.size(); i++)
            wr8(buf + (u32)i, i < tr_.size() ? (u8)tr_[i] : 0);
        copy = g_helpCopy.emplace(tr_, buf).first;
    }
    c->r[2].sd[0] = (s32)copy->second;
}
void F_001c90b8(R5900 *c) { // at start: the game's own load (finds nothing on the US disc), then ours
    O_001c90b8(c);
    if (rd32(0x4cc448) == 0 && window_language() > 0)
        fill(c, window_language(), false);
    if (g_lang < 0)
        g_lang = 0;
}
