// "Mods" page in the game's own menus: Main Menu > Options > Mods, with on/off rows for every mod feature.
// Also used by the separate season mod (t7backport.asi), so either works alone. The first of the two to start hosts the
// page; it lists its own rows and the other DLL's (export T7MM_Rows). A row's set() applies and saves at once.
//
// Main menu (SwfMainMenuConsole, `self`): type +0x4b4 (7 = Options), in the main column +0x4b0, submenu item id +0x4b8,
// item count +0x4c0, "selected" flags +0x4d2[10], clip names of the ten submenu lines +0x2f0. The movie has ten lines
// and Options uses eight; "Mods" is the ninth. It carries the id of Game Options (8), so the game opens that page, and
// the page's three inner calls (setup, first selection, per-frame update) run ours instead. Game Options saves only
// when obj+0x72 is set, which we never do, and its own settings are never touched.
// Page object `obj`: movie +0x20, info bar +0x28, leave flag +0x40, selected row +0x44.
// The includer provides Sig, Rel32, Log, g_text, g_textSize and MODMENU_PATCH(call site, hook) -> original callee.
#pragma once
#include <initializer_list>
struct ModRow { const char *label, *help; int (*get)(); void (*set)(bool on); };  // get: 1 on, 0 off, -1 not available
extern "C" __declspec(dllexport) const ModRow* T7MM_Rows(int* n);  // each DLL's own rows

static const char* const SIG_MM_SUBMENU = "48 89 5C 24 20 55 56 57 41 55 41 56 48 8D 6C 24 80";   // SubmenuBuild(self)
static const char* const SIG_MM_ITEM = "48 83 EC 38 48 8B 05 ? ? ? ? 48 33 C4 48 89 44 24 20";    // SubmenuItem(self): index -> id
static const char* const SIG_MM_DESC = "48 63 81 B4 04 00 00 4C 8D 05 ? ? ? ?";                    // Describe(self)
static const char* const SIG_MM_MOVE = "E8 ? ? ? ? 8B 15 ? ? ? ? 39 15 ? ? ? ? 74 36 48 8B CB";   // call CursorMove, submenu
static const char* const SIG_MM_INFO = "48 8B 35 ? ? ? ? 48 85 F6 74 3A 41 B0 01 48 8B CE";       // info bar global
static const char* const SIG_MM_SETUP = "E8 ? ? ? ? 48 8B 4B 20 4C 8D 05 ? ? ? ? 48 8D 15 ? ? ? ? E8 ? ? ? ? 66 0F 6E 4B 34 48 8B CF F3 0F E6 C9 E8 ? ? ? ? 48 8B 15 ? ? ? ?";
static const char* const SIG_MM_SELECT = "E8 ? ? ? ? 80 7B 40 00 75 1F 0F 1F 00";
static const char* const SIG_MM_FRAME = "E8 ? ? ? ? 41 8B D4 48 8B CF E8 ? ? ? ? 80 7B 40 00";
static const char* const SIG_MM_RAWTEXT = "4E 8B 84 E3 C8 00 00 00 E8";                            // call RawText at +8

typedef void (*MmSelf_t)(uint8_t* self);
typedef void (*MmFrame_t)(uint8_t* obj, void* ctx);
typedef void (*MmSelect_t)(uint8_t* obj, uint32_t row, uint32_t old);
typedef void (*MmMove_t)(uint32_t* repeat, int32_t* index, int count, const uint8_t* enabled, uint32_t* pressed);
typedef void (*MmClip_t)(void* movie, const char* clip, const char* label);
typedef void (*MmRaw_t)(void* movie, const char* var, const char* text, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef void (*MmCall_t)(void* movie, const char* fn, uint8_t* args, uint64_t n);
typedef void (*MmRefresh_t)(void* movie, const char* fn);
typedef uint8_t* (*MmPad_t)();
typedef bool (*MmTest_t)(uint32_t* pressed);
typedef void* (*MmSndMgr_t)();
typedef void (*MmSound_t)(void* mgr, int id);
static struct {
    MmSelf_t submenu, item, desc, setup; MmSelect_t select; MmFrame_t frame; MmMove_t move; MmCall_t height;
    MmClip_t play, stop; MmRaw_t raw; MmRefresh_t refresh; MmPad_t pad; MmTest_t decide, back;
    MmSndMgr_t sndMgr; MmSound_t sound; int32_t* index; uint8_t** info;
} g_mm;
static const int MM_MODS = 8, MM_MAXROWS = 12;  // submenu line of "Mods"; rows in the options movie
static const uint8_t MM_ALL[MM_MAXROWS] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
static bool g_mmPicked, g_mmOpen;       // "Mods" is the current submenu line; the open page is ours (game thread)
static const ModRow* g_mmRows[MM_MAXROWS];
static int g_mmN;

static void MmAddRows(const ModRow* r, int n) {
    for (int i = 0; i < n && g_mmN < MM_MAXROWS; ++i) if (r[i].get() >= 0) g_mmRows[g_mmN++] = &r[i];
}
static void MmCollect() {
    g_mmN = 0;
    int n = 0; const ModRow* own = T7MM_Rows(&n);
    MmAddRows(own, n);
    for (const char* dll : {"t7rematch.asi", "t7backport.asi"}) {
        HMODULE m = GetModuleHandleA(dll);
        typedef const ModRow* (*Rows_t)(int*);
        Rows_t f = m ? (Rows_t)GetProcAddress(m, "T7MM_Rows") : NULL;
        const ModRow* r = f ? f(&n) : NULL;
        if (r && r != own) MmAddRows(r, n);
    }
}
static void MmText(void* movie, const char* var, const char* text) { g_mm.raw(movie, var, text, 0, 0, 0x400, 1, 0); }
static void MmHelp(uint8_t* info, const char* text) {
    if (!info) return;
    void* movie = *(void**)(info + 0x20);
    g_mm.raw(movie, "$InfoText0", text, 0, 1, 0x400, 1, 0);
    g_mm.refresh(movie, "_root.RefreshScroll");
}
static void MmBeep(int id) { g_mm.sound(g_mm.sndMgr(), id); }

// ---- main menu ----
static bool MmIsOptions(uint8_t* self) { return *(int32_t*)(self + 0x4b4) == 7; }
static void MmHookSubmenu(uint8_t* self) {
    g_mm.submenu(self);
    if (!MmIsOptions(self)) return;
    void* movie = *(void**)(self + 0x20);
    g_mm.play(movie, *(const char**)(self + 0x2f0 + MM_MODS * 8), "Normal");
    MmText(movie, "$Sub8", "Mods"); MmText(movie, "$Sub8_Glow", "Mods");
    *(int32_t*)(self + 0x4c0) = MM_MODS + 1;
}
static void MmHookItem(uint8_t* self) {
    g_mm.item(self);  // for line 8 it reads past its id table: always replaced here
    g_mmPicked = MmIsOptions(self) && *g_mm.index == MM_MODS;
    if (g_mmPicked) *(int32_t*)(self + 0x4b8) = 8;
}
static void MmHookDesc(uint8_t* self) {
    g_mm.desc(self);
    if (MmIsOptions(self) && *g_mm.index == MM_MODS && self[0x4d2 + MM_MODS])
        MmHelp(*g_mm.info, "Turn each mod feature on or off.");
}
static void MmHookMove(uint32_t* repeat, int32_t* index, int count, const uint8_t* enabled, uint32_t* pressed) {
    if (count == MM_MODS) { count = MM_MODS + 1; enabled = MM_ALL; }  // 8 lines = Options (the others have 2 or 4)
    g_mm.move(repeat, index, count, enabled, pressed);
}

// ---- the page ----
static void MmClip(char* out, size_t n, int row, const char* part) {
    _snprintf(out, n, "ListArea_mc.List1_mc.List1_Panel_mc.Panel%d%s", row, part); out[n - 1] = 0;
}
static void MmDrawRow(uint8_t* obj, int row, bool selected) {
    void* movie = *(void**)(obj + 0x20);
    char c[96], v[8]; bool on = g_mmRows[row]->get() == 1;
    sprintf(v, "$v%d", row);
    MmText(movie, v, on ? "On" : "Off");
    MmClip(c, sizeof c, row, ".OptionValue_mc"); g_mm.stop(movie, c, on ? "Blue" : "White");
    MmClip(c, sizeof c, row, ".Arrow_L_mc"); g_mm.stop(movie, c, selected ? "On" : "Off");
    MmClip(c, sizeof c, row, ".Arrow_R_mc"); g_mm.stop(movie, c, selected ? "On" : "Off");
}
static void MmSelect(uint8_t* obj, int row, int old) {
    void* movie = *(void**)(obj + 0x20);
    char c[96];
    if (old != row && old < g_mmN) { MmClip(c, sizeof c, old, ""); g_mm.play(movie, c, "Normal1"); MmDrawRow(obj, old, false); }
    MmClip(c, sizeof c, row, ""); g_mm.play(movie, c, "Select1"); MmDrawRow(obj, row, true);
    MmHelp(*(uint8_t**)(obj + 0x28), g_mmRows[row]->help);
}
static void MmHookHeight(void* movie, const char* fn, uint8_t* args, uint64_t n) {  // rows shown: int value at +0x20
    if (g_mmOpen) *(int32_t*)(args + 0x20) = g_mmN;
    g_mm.height(movie, fn, args, n);
}
static void MmHookSetup(uint8_t* obj) {
    g_mmOpen = g_mmPicked;
    if (g_mmOpen) { MmCollect(); g_mmOpen = g_mmN > 0; }
    g_mm.setup(obj);
    if (!g_mmOpen) return;
    void* movie = *(void**)(obj + 0x20);
    MmText(movie, "$t2", "Mods"); MmText(movie, "$t2g", "Mods");
    char v[8];
    for (int i = 0; i < MM_MAXROWS; ++i) {
        sprintf(v, "$c%d", i); MmText(movie, v, i < g_mmN ? g_mmRows[i]->label : "");
        if (i < g_mmN) MmDrawRow(obj, i, false);
        else { sprintf(v, "$v%d", i); MmText(movie, v, ""); }
    }
}
static void MmHookSelect(uint8_t* obj, uint32_t row, uint32_t old) {  // the first selection, after the opening animation
    if (!g_mmOpen) { g_mm.select(obj, row, old); return; }
    char c[96]; MmClip(c, sizeof c, 0, ".DifficultyValue_mc");  // Game Options just put the difficulty stars on row 0
    g_mm.stop(*(void**)(obj + 0x20), c, "Off");
    MmSelect(obj, 0, 0);
}
static void MmHookFrame(uint8_t* obj, void* ctx) {
    if (!g_mmOpen) { g_mm.frame(obj, ctx); return; }
    uint8_t* pad = g_mm.pad();
    uint32_t pressed = *(uint32_t*)(pad + 0x1fc), repeat = *(uint32_t*)(pad + 0x200);  // bits: 0 up, 1 down, 2 left, 3 right
    int32_t *row = (int32_t*)(obj + 0x44), old = *row;
    if (g_mm.back(&pressed)) { MmBeep(0xef); obj[0x40] = 1; return; }
    g_mm.move(&repeat, row, g_mmN, MM_ALL, &pressed);
    if (*row != old) { MmSelect(obj, *row, old); MmBeep(0x111); return; }
    if ((pressed & 0xC) || g_mm.decide(&pressed)) {
        const ModRow* r = g_mmRows[*row];
        r->set(r->get() != 1);
        Log("[*] Mods menu: %s %s", r->label, r->get() == 1 ? "on" : "off");
        MmDrawRow(obj, *row, true);
        MmBeep(0x111);
    }
}

// Every `call fn` within 32 KB of fn (all of the menu's own); hook = NULL only counts them.
static int MmNearCalls(uint8_t* fn, void* hook) {
    uint8_t *lo = fn - g_text > 0x8000 ? fn - 0x8000 : g_text, *hi = g_text + g_textSize - 5;
    if (hi > fn + 0x8000) hi = fn + 0x8000;
    int n = 0;
    for (uint8_t* p = lo; p < hi; ++p) if (*p == 0xE8 && Rel32(p + 1) == fn) { ++n; if (hook) MODMENU_PATCH(p, hook); p += 4; }
    return n;
}
static bool InstallModMenu() {
    // one host per game process; checked first, as the host's patches hide the code looked for below
    char name[48]; sprintf(name, "T7ModsMenu-%lu", GetCurrentProcessId());
    if (!CreateMutexA(NULL, FALSE, name) || GetLastError() == ERROR_ALREADY_EXISTS) { Log("[*] Mods page: hosted by the other mod"); return true; }
    uint8_t *sub = Sig(SIG_MM_SUBMENU), *item = Sig(SIG_MM_ITEM), *desc = Sig(SIG_MM_DESC), *mv = Sig(SIG_MM_MOVE), *info = Sig(SIG_MM_INFO),
            *su = Sig(SIG_MM_SETUP), *se = Sig(SIG_MM_SELECT), *fr = Sig(SIG_MM_FRAME), *raw = Sig(SIG_MM_RAWTEXT);
    if (!sub || !item || !desc || !mv || !info || !su || !se || !fr || !raw || memcmp(mv - 0x11, "\x48\x8D\x15", 3)) {
        Log("[-] Mods menu signatures not found (%d%d%d%d%d%d%d%d%d), no Mods page", !!sub, !!item, !!desc, !!mv, !!info, !!su, !!se, !!fr, !!raw);
        return false;
    }
    // helpers, from calls inside the functions found above
    uint8_t *setup = Rel32(su + 1), *select = Rel32(se + 1), *frame = Rel32(fr + 1);
    uint8_t *height = setup + 0x4c, *stop = sub + 0x4e, *play = select + 0x3c, *help = select + 0x86,
            *pad = frame + 0x2f, *dec = frame + 0x285, *back = frame + 0x2a0, *mgr = frame + 0x2d0, *snd = frame + 0x2dd;
    for (uint8_t* c : {height, stop, play, help, pad, dec, back, mgr, snd, raw + 8})
        if (*c != 0xE8) { Log("[-] Mods menu: helper call +0x%llx not found, no Mods page", (unsigned long long)(c - g_text)); return false; }
    uint8_t* refresh = Rel32(help + 1) + 0x59;  // the help text function ends in `jmp Refresh`
    if (*refresh != 0xE9 || MmNearCalls(sub, NULL) != 2 || MmNearCalls(item, NULL) != 3 || MmNearCalls(desc, NULL) != 6) {
        Log("[-] Mods menu: menu code differs, no Mods page"); return false;
    }
    g_mm.submenu = (MmSelf_t)sub; g_mm.item = (MmSelf_t)item; g_mm.desc = (MmSelf_t)desc; g_mm.setup = (MmSelf_t)setup;
    g_mm.select = (MmSelect_t)select; g_mm.frame = (MmFrame_t)frame; g_mm.move = (MmMove_t)Rel32(mv + 1);
    g_mm.height = (MmCall_t)Rel32(height + 1); g_mm.stop = (MmClip_t)Rel32(stop + 1); g_mm.play = (MmClip_t)Rel32(play + 1);
    g_mm.raw = (MmRaw_t)Rel32(raw + 9); g_mm.refresh = (MmRefresh_t)Rel32(refresh + 1); g_mm.pad = (MmPad_t)Rel32(pad + 1);
    g_mm.decide = (MmTest_t)Rel32(dec + 1); g_mm.back = (MmTest_t)Rel32(back + 1);
    g_mm.sndMgr = (MmSndMgr_t)Rel32(mgr + 1); g_mm.sound = (MmSound_t)Rel32(snd + 1);
    g_mm.index = (int32_t*)Rel32(mv - 0xE); g_mm.info = (uint8_t**)Rel32(info + 3);
    // the page first, its menu line last: a line without its page would open Game Options
    bool ok = MODMENU_PATCH(height, (void*)&MmHookHeight) && MODMENU_PATCH(su, (void*)&MmHookSetup) &&
              MODMENU_PATCH(se, (void*)&MmHookSelect) && MODMENU_PATCH(fr, (void*)&MmHookFrame);
    if (ok) {
        MmNearCalls(item, (void*)&MmHookItem); MmNearCalls(desc, (void*)&MmHookDesc);
        ok = MODMENU_PATCH(mv, (void*)&MmHookMove) != NULL;
        MmNearCalls(sub, (void*)&MmHookSubmenu);
    }
    Log(ok ? "[+] Main Menu > Options > Mods added" : "[-] no near page for the Mods menu hooks");
    return ok;
}

#ifdef MODMENU_SMOKE
// Signatures land on the functions reverse engineered for this build, then the hooks run on stand-ins.
static char g_mmSeen[40][200]; static int g_mmBeeps; static uint32_t g_mmPress; static int g_mmHeight; static bool g_mmVal[2] = {true, false};
static const char* MmVar(const char* var) { for (auto& s : g_mmSeen) if (!strncmp(s, var, strlen(var)) && s[strlen(var)] == '=') return s + strlen(var) + 1; return "?"; }
static void MmFakeRaw(void*, const char* var, const char* t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    for (auto& s : g_mmSeen) if (!s[0] || (!strncmp(s, var, strlen(var)) && s[strlen(var)] == '=')) { _snprintf(s, sizeof s - 1, "%s=%s", var, t); return; }
}
static bool TestModMenu() {
#define MM_CHECK(c) do { if (!(c)) { printf("FAIL: %s\n", #c); return false; } } while (0)
#define MM_AT(f, rva) MM_CHECK((uint8_t*)g_mm.f == g_base + rva)
    MM_AT(submenu, 0x4ce740); MM_AT(item, 0x4d2cc0); MM_AT(desc, 0x4d27a0); MM_AT(setup, 0x4b9ab0); MM_AT(select, 0x4b99e0);
    MM_AT(frame, 0x4b9fd0); MM_AT(move, 0x2c42d0); MM_AT(height, 0x450eb0); MM_AT(play, 0x453950); MM_AT(stop, 0x453e70);
    MM_AT(refresh, 0x450c50); MM_AT(pad, 0x2c57a0); MM_AT(decide, 0x2c3ed0); MM_AT(back, 0x2c3e90); MM_AT(sndMgr, 0x440d10);
    MM_AT(sound, 0x441270); MM_AT(index, 0x34d67b0); MM_AT(info, 0x34d6780);
    const struct { uint32_t at; void* hook; } calls[] = {
        {0x4d0987, (void*)&MmHookSubmenu}, {0x4d24b1, (void*)&MmHookSubmenu}, {0x4d0ce7, (void*)&MmHookItem}, {0x4d0e1c, (void*)&MmHookItem},
        {0x4d24a9, (void*)&MmHookItem}, {0x4cfb15, (void*)&MmHookDesc}, {0x4d0ff0, (void*)&MmHookDesc}, {0x4d0dec, (void*)&MmHookMove},
        {0x4b9003, (void*)&MmHookSetup}, {0x4b90f2, (void*)&MmHookSelect}, {0x4b9106, (void*)&MmHookFrame}, {0x4b9afc, (void*)&MmHookHeight}};
    for (auto& c : calls) MM_CHECK(g_base[c.at] == 0xE8 && *(void**)(Rel32(g_base + c.at + 1) + 6) == c.hook);

    static uint8_t self[0x600], obj[0x80], info[0x40], pad[0x210]; static int32_t index; static uint8_t* pinfo = info;
    MmMove_t realMove = g_mm.move;  // the game's own cursor code: no imports or globals on its path
    g_mm = {[](uint8_t* s) { *(int32_t*)(s + 0x4c0) = 8; }, [](uint8_t* s) { *(int32_t*)(s + 0x4b8) = 0xBAD; }, [](uint8_t*) {},
            [](uint8_t*) { uint8_t a[0x30] = {}; MmHookHeight(NULL, "", a, 1); }, [](uint8_t*, uint32_t, uint32_t) { g_mmBeeps = -1; },
            [](uint8_t*, void*) { g_mmBeeps = -2; }, realMove, [](void*, const char*, uint8_t* a, uint64_t) { g_mmHeight = *(int32_t*)(a + 0x20); },
            [](void*, const char*, const char*) {}, [](void*, const char*, const char*) {}, MmFakeRaw, [](void*, const char*) {},
            [] { *(uint32_t*)(pad + 0x1fc) = *(uint32_t*)(pad + 0x200) = g_mmPress; return pad; },
            [](uint32_t* b) { return (*b & 0x1000) != 0; }, [](uint32_t* b) { return (*b & 0x2000) != 0; },
            []() -> void* { return NULL; }, [](void*, int) { ++g_mmBeeps; }, &index, &pinfo};
    // main menu: the ninth line opens the page, Game Options stays Game Options
    *(int32_t*)(self + 0x4b4) = 7; MmHookSubmenu(self);
    MM_CHECK(*(int32_t*)(self + 0x4c0) == 9 && !strcmp(MmVar("$Sub8"), "Mods"));
    uint32_t down = 2, none = 0; index = 7; MmHookMove(&down, &index, 8, NULL, &none); MM_CHECK(index == 8);
    MmHookMove(&down, &index, 8, NULL, &down); MM_CHECK(index == 0);                 // wraps after Mods
    MmHookItem(self); MM_CHECK(!g_mmPicked);
    index = 8; self[0x4d2 + 8] = 1; MmHookItem(self); MmHookDesc(self);
    MM_CHECK(g_mmPicked && *(int32_t*)(self + 0x4b8) == 8 && strstr(MmVar("$InfoText0"), "on or off"));
    // the page, with two rows of our own
    static const ModRow rows[] = {{"A", "help a", [] { return (int)g_mmVal[0]; }, [](bool v) { g_mmVal[0] = v; }},
                                  {"gone", "", [] { return -1; }, NULL}, {"B", "help b", [] { return (int)g_mmVal[1]; }, [](bool v) { g_mmVal[1] = v; }}};
    memset(g_mmSeen, 0, sizeof g_mmSeen); *(void**)(obj + 0x28) = info;
    MmHookSetup(obj); MM_CHECK(g_mmOpen && g_mmN > 0 && g_mmHeight == g_mmN);        // this DLL's real rows
    g_mmN = 0; MmAddRows(rows, 3); MM_CHECK(g_mmN == 2);                             // unavailable rows are left out
    MmHookSelect(obj, 0, 1); MM_CHECK(!strcmp(MmVar("$InfoText0"), "help a") && !strcmp(MmVar("$v0"), "On"));
    g_mmPress = 8; MmHookFrame(obj, NULL); MM_CHECK(!g_mmVal[0] && !strcmp(MmVar("$v0"), "Off"));
    g_mmPress = 2; MmHookFrame(obj, NULL); MM_CHECK(*(int32_t*)(obj + 0x44) == 1 && !strcmp(MmVar("$InfoText0"), "help b"));
    g_mmPress = 0x1000; MmHookFrame(obj, NULL); MM_CHECK(g_mmVal[1] && !strcmp(MmVar("$v1"), "On") && !obj[0x40]);
    g_mmPress = 0x2000; MmHookFrame(obj, NULL); MM_CHECK(obj[0x40] == 1 && !obj[0x72] && g_mmBeeps == 4);
    index = 0; MmHookItem(self); MmHookSetup(obj); MmHookFrame(obj, NULL); MM_CHECK(!g_mmOpen && g_mmBeeps == -2);  // Game Options
    printf("mods menu: ok\n");
    return true;
}
#endif
