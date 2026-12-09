// Tekken 7 seamless online rematch (dinput8.dll proxy) + ImGui overlay (F7).
// Build: build.bat (release) / build.bat research (adds full game trace, match-loop and UE probes to the log).
// No exe version pin: every game address comes from a unique byte signature (see CLAUDE.md); a feature whose
// signatures don't match this exe stays off and the game behaves normally. Settings: rematch_mod.ini.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <stdio.h>
#include <share.h>
#include <stdint.h>
#include <string.h>
#include "imgui/imgui.h"
#include "imgui/imgui_impl_win32.h"
#include "imgui/imgui_impl_dx11.h"

#ifndef RESEARCH
#define RESEARCH 0  // release: log only status/errors, fresh file per launch, no UE ProcessEvent probe
#endif
// Release builds must not pull in libstdc++/winpthread: static winpthread imports OpenProcess, Suspend/ResumeThread
// and Get/SetThreadContext, which (with VirtualProtect) make Defender's ML flag the DLL as Trojan:Win32/Wacatac.B!ml.
// build.bat fails the release build if those imports come back.
#if RESEARCH
#include <string>
#include <unordered_map>
#include <unordered_set>
#endif

// ---------- proxy export ----------
typedef HRESULT (WINAPI *DirectInput8Create_t)(HINSTANCE, DWORD, REFIID, LPVOID*, void*);
static DirectInput8Create_t g_pfnDirectInput8Create = NULL;

extern "C" __declspec(dllexport) HRESULT WINAPI DirectInput8Create(
    HINSTANCE hinst, DWORD dwVersion, REFIID riidltf, LPVOID *ppvOut, void *punkOuter)
{
    if (!g_pfnDirectInput8Create) {
        char sysPath[MAX_PATH];
        GetSystemDirectoryA(sysPath, MAX_PATH);
        strcat_s(sysPath, "\\dinput8.dll");
        HMODULE hReal = LoadLibraryA(sysPath);
        if (hReal) g_pfnDirectInput8Create = (DirectInput8Create_t)GetProcAddress(hReal, "DirectInput8Create");
    }
    return g_pfnDirectInput8Create ? g_pfnDirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter) : E_FAIL;
}

// ---------- log ----------
// Win32 WriteFile, no CRT stdio: msvcrt's text-mode _write reserves 15.5 KB of stack per flush
// (`mov eax,3CA0h; call __chkstk`), which overflowed game threads near their stack limit
// (user crash at msvcrt.dll+0x7ae67, reproduced). Keep every logging frame small.
static CRITICAL_SECTION g_logLock;
static HANDLE g_log = INVALID_HANDLE_VALUE;

static void Log(const char* fmt, ...) {
    char buf[768];
    int h = _snprintf(buf, sizeof buf, "%lu [%lu:%lu] ", GetTickCount(), GetCurrentProcessId(), GetCurrentThreadId());
    if (h < 0 || h >= (int)sizeof buf) h = 0;
    va_list args;
    va_start(args, fmt);
    int n = _vsnprintf(buf + h, sizeof buf - h - 2, fmt, args);
    va_end(args);
    n = (n < 0 || n > (int)sizeof buf - h - 3) ? (int)sizeof buf - h - 3 : n;  // truncated: msvcrt returns -1
    n += h;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == 0)) --n;
    buf[n++] = '\r'; buf[n++] = '\n';
    EnterCriticalSection(&g_logLock);
    if (g_log == INVALID_HANDLE_VALUE)  // shared: tail it live
        g_log = CreateFileA("rematch_mod.log", FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                            RESEARCH ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD wr;
    if (g_log != INVALID_HANDLE_VALUE) WriteFile(g_log, buf, n, &wr, NULL);
    LeaveCriticalSection(&g_logLock);
}

// ImGui asserts (imgui_user_config.h) log instead of abort()ing the game.
void ImAssertLog(const char* expr, const char* file, int line) {
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 20) Log("[-] ImGui assert: %s (%s:%d)", expr, file, line);
}

// Crash breadcrumbs: log fatal exceptions with module+offset so bug reports pinpoint the fault.
// Vectored handlers also see exceptions the game handles itself (first chance, any thread), so: capped, and skipped
// when the thread has under 64 KB of stack left. Stack overflows are not touched (nothing safe to do there).
static const char* volatile* g_crashStep;  // -> overlay step, set once the overlay exists
static LONG CALLBACK CrashLogger(EXCEPTION_POINTERS* e) {
    DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_PRIV_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != 0xC0000409)
        return EXCEPTION_CONTINUE_SEARCH;
    // x64 TEB+0x1478 = DeallocationStack (bottom of the reserved stack); avoids the Win8+ GetCurrentThreadStackLimits
    ULONG_PTR lo = *(ULONG_PTR*)((uint8_t*)NtCurrentTeb() + 0x1478);
    if (!lo || (ULONG_PTR)&code - lo < 64 * 1024) return EXCEPTION_CONTINUE_SEARCH;
    static volatile LONG count;
    if (InterlockedIncrement(&count) > 8) return EXCEPTION_CONTINUE_SEARCH;
    void* pc = e->ExceptionRecord->ExceptionAddress;
    HMODULE mod = NULL;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)pc, &mod))
        GetModuleFileNameA(mod, name, sizeof name);
    const char* base = strrchr(name, '\\');
    Log("[!] exception 0x%08lx at %s+0x%llx (addr 0x%llx) thread %lu overlay step %s", code, base ? base + 1 : name,
        (unsigned long long)((uint8_t*)pc - (uint8_t*)mod), (unsigned long long)e->ExceptionRecord->ExceptionInformation[1],
        GetCurrentThreadId(), g_crashStep ? *g_crashStep : "-");
    return EXCEPTION_CONTINUE_SEARCH;
}

// Set when the game logs a mutually accepted online rematch (playermatch_revenge, accept path), and when
// the session layer finishes its rematch handshake (battle connection re-established).
static volatile bool g_rematchAccepted, g_sessionIdle;

// Overlay state: what the rematch path is doing, and Accept -> Ready-Fight time of the last rematch.
static const char* volatile g_status = "Idle";
static volatile DWORD g_acceptTick, g_lastRematchMs;

// Opponent's room member id: NetInterCS logs it at every battle start, one of these on each side (test run 1:
// both sides logged both, consistently):
//   0x14038108e "SendBattleStartSyncResponsePacket  my_member_id[me]  sync_packet.nRoomMemberId[opp] ..."
//   0x1403811a3 "member_id[opp]  sync_packet.nRoomMemberId[me]"   (sync sent to the opponent)
// Its SteamID comes from the game's own FromSM2MemberId (see OpponentSteamId). The IDConMap log is not usable:
// only the room owner prints it.
static volatile LONG g_oppMember = -1;

// Replacement for the game's stripped debug printf (shipping build: save args + ret). 852 call sites on many
// threads with format/argument pairs that never ran in retail; release builds format only the three we need.
static void GameTrace(const char* fmt, ...) {
    if (!strcmp(fmt, "SendBattleStartSyncResponsePacket  my_member_id[%d]  sync_packet.nRoomMemberId[%d] sync[%d]\n")) {
        va_list a; va_start(a, fmt);
        va_arg(a, int); g_oppMember = va_arg(a, int);
        va_end(a);
    } else if (!strcmp(fmt, "member_id[%d]  sync_packet.nRoomMemberId[%d]\n")) {
        va_list a; va_start(a, fmt);
        g_oppMember = va_arg(a, int);
        va_end(a);
    }
    bool revenge = !strncmp(fmt, "CBattleManagerConsole::playermatch_revenge : rematch [", 54);
    bool battleStat = !strncmp(fmt, "NetInterCS::ChangenBattleStat : ", 32);
    bool readyFight = !strncmp(fmt, "Called Ready-Fight.", 19);
    if (!RESEARCH && !revenge && !battleStat && !readyFight) return;
    char buf[512];
    va_list args;
    va_start(args, fmt);
    int n = _vsnprintf(buf, sizeof buf - 1, fmt, args);
    va_end(args);
    buf[(n < 0 || n >= (int)sizeof buf - 1) ? sizeof buf - 1 : n] = 0;
    if (revenge && !strncmp(buf, "CBattleManagerConsole::playermatch_revenge : rematch [Rematch]", 62)) {
        g_rematchAccepted = true;
        g_acceptTick = GetTickCount();
    }
    if (battleStat && strstr(buf, "[BATTLE_STAT_BATTLE_START_SYNC]->[BATTLE_STAT_IDLE]")) g_sessionIdle = true;
    if (readyFight && g_acceptTick) {
        g_lastRematchMs = GetTickCount() - g_acceptTick;
        g_acceptTick = 0;
        g_status = "Idle";
    }
    if (RESEARCH) Log("%s", buf);
}

// ---------- patch helpers ----------
static uint8_t* g_base;

static void WriteCode(void* at, const void* bytes, size_t n) {
    DWORD old;
    VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old);
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
}

static uint8_t* FindPattern(uint8_t* base, size_t size, const uint8_t* pattern, const char* mask) {
    size_t len = strlen(mask);
    for (size_t i = 0; i + len <= size; ++i) {
        size_t j = 0;
        while (j < len && (mask[j] == '?' || base[i + j] == pattern[j])) ++j;
        if (j == len) return base + i;
    }
    return NULL;
}

// .text of the game exe (set in PatchThread). Signature lookup: NULL unless the pattern matches exactly once.
static uint8_t* g_text;
static size_t g_textSize;
static uint8_t* FindUnique(const uint8_t* pattern, const char* mask) {
    uint8_t* p = g_text ? FindPattern(g_text, g_textSize, pattern, mask) : NULL;
    if (!p) return NULL;
    size_t rest = g_textSize - (size_t)(p + 1 - g_text);
    return FindPattern(p + 1, rest, pattern, mask) ? NULL : p;
}

// IDA-style signature ("48 8B 0D ? ? ? ? E8"), unique in .text, else NULL. Signatures: TEKKEN_7 RE\tools\siggen.py.
static uint8_t* Sig(const char* ida) {
    uint8_t pat[256]; char mask[257]; size_t n = 0;
    for (const char* s = ida; *s;) {
        if (n == sizeof pat) return NULL;  // too long: fail, never match a truncated pattern
        if (*s == ' ') { ++s; continue; }
        if (*s == '?') { pat[n] = 0; mask[n++] = '?'; ++s; continue; }
        pat[n] = (uint8_t)strtoul(s, (char**)&s, 16); mask[n++] = 'x';
    }
    mask[n] = 0;
    return FindUnique(pat, mask);
}
static uint8_t* Rel32(uint8_t* disp) { return disp + 4 + *(int32_t*)disp; }  // rel32 / RIP disp ending the insn

// rel32 calls need a target within +-2GB, so stubs live in an executable page next to the exe.
// The page is RX (never RWX-allocated, an AV shellcode heuristic); stubs are written through WriteCode.
static uint8_t* g_slots;
static size_t g_slotUsed;

static uint8_t* NearAlloc(const void* code, size_t n) {
    if (!g_slots) {
        uintptr_t lo = (uintptr_t)g_base > 0x7FF00000 ? (uintptr_t)g_base - 0x7FF00000 : 0x10000;
        for (uintptr_t a = (uintptr_t)g_base - 0x10000; a > lo; a -= 0x10000)
            if ((g_slots = (uint8_t*)VirtualAlloc((void*)a, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READ))) break;
        if (!g_slots) return NULL;
    }
    if (g_slotUsed + n > 0x1000) return NULL;
    uint8_t* s = g_slots + g_slotUsed;
    g_slotUsed += (n + 15) & ~(size_t)15;
    WriteCode(s, code, n);
    return s;
}

static uint8_t* NearJump(void* target) {
    uint8_t s[14] = {0xFF, 0x25};  // jmp [rip+0]
    memcpy(s + 6, &target, 8);
    return NearAlloc(s, sizeof s);
}

// Redirect `call rel32` at site to hook; returns the original callee or NULL if site isn't a call.
static void* PatchCall(uint8_t* site, void* hook) {
    if (!site || site[0] != 0xE8) return NULL;
    uint8_t* orig = Rel32(site + 1);
    uint8_t* slot = NearJump(hook);
    if (!slot) return NULL;
    int32_t rel = (int32_t)(slot - (site + 5));
    WriteCode(site + 1, &rel, 4);
    return orig;
}

// ---------- mod-to-mod link: private Steam P2P channel to the opponent ----------
// T7's battle link is Steam P2P through the classic SteamNetworking() accessor (steam_api64.dll export). Steam
// hands a packet only to a ReadP2PPacket call on its exact channel, so this channel never reaches the game.
// Like Tekken 8's RequestRematchProtocol: after a mutual accept both mods announce themselves over the live
// connection; the in-place path runs only when the opponent's mod answers (else the game's normal rematch).
static const int PEER_CHANNEL = 0x7352;            // "Rs": unused by the game (it reads its own channels only)
static const uint32_t PEER_MAGIC = 0x52533754;     // "T7SR"
static const uint8_t PEER_VERSION = 2;             // bump when the in-place sequence changes; mismatch = fallback
enum : uint8_t { PEER_HELLO = 1, PEER_GO = 2 };
struct PeerMsg { uint32_t magic; uint8_t version, type; uint16_t pad; };

// Transport, swappable for the smoke test. send/recv return false when nothing was sent/read.
struct PeerLink {
    bool (*send)(uint64_t to, const PeerMsg&);
    bool (*recv)(PeerMsg*, uint64_t* from);
    void (*waitFrame)(uint64_t ctx);  // one game frame (battle coroutine yield)
};

// ISteamNetworking vtable (stable since 001): 0 SendP2PPacket(CSteamID, data, size, EP2PSend, channel),
// 2 ReadP2PPacket(dest, size, *msgSize, *CSteamID, channel). CSteamID is a plain 64-bit value in a register.
static void* SteamNet() {
    static void* (*acc)();
    if (!acc) {
        HMODULE s = GetModuleHandleA("steam_api64.dll");
        acc = s ? (void* (*)())GetProcAddress(s, "SteamNetworking") : NULL;
    }
    return acc ? acc() : NULL;
}
static bool SteamSend(uint64_t to, const PeerMsg& m) {
    void* n = SteamNet();
    typedef bool (*Send_t)(void*, uint64_t, const void*, uint32_t, int, int);
    return n && (*(Send_t**)n)[0](n, to, &m, sizeof m, 2 /*k_EP2PSendReliable*/, PEER_CHANNEL);
}
static bool SteamRecv(PeerMsg* m, uint64_t* from) {
    void* n = SteamNet();
    typedef bool (*Read_t)(void*, void*, uint32_t, uint32_t*, uint64_t*, int);
    uint32_t got = 0;
    return n && (*(Read_t**)n)[2](n, m, sizeof *m, &got, from, PEER_CHANNEL) && got == sizeof *m;
}
static void GameWaitFrame(uint64_t ctx);  // defined after the game anchors are resolved
static PeerLink g_steamLink = {SteamSend, SteamRecv, GameWaitFrame};

static void PeerDrain(const PeerLink& l) { PeerMsg m; uint64_t f; while (l.recv(&m, &f)) {} }  // drop stale messages

// Both sides run this after a mutual accept. Resends HELLO every 20 frames (and once more on receipt, so a
// peer that started late still gets one) until the opponent's HELLO arrives or `frames` pass.
static bool PeerHandshake(const PeerLink& l, uint64_t ctx, uint64_t opponent, int frames) {
    const PeerMsg hello = {PEER_MAGIC, PEER_VERSION, PEER_HELLO, 0};
    for (int f = 0; f < frames; ++f) {
        if (f % 20 == 0) l.send(opponent, hello);
        PeerMsg m; uint64_t from;
        while (l.recv(&m, &from))
            if (from == opponent && m.magic == PEER_MAGIC && m.type == PEER_HELLO) {
                if (m.version != PEER_VERSION) { Log("PEER: opponent mod version %u, ours %u", m.version, PEER_VERSION); return false; }
                l.send(opponent, hello);
                return true;
            }
        l.waitFrame(ctx);
    }
    return false;
}

// ---------- native probe: CBattleManagerConsole match loop ----------
// match loop 0x3f4870 (non-zero = replay in place, zero = term()); play_match returns end type 1..8;
// post-match handlers return non-zero to replay in place. end type 7 = playermatch_revenge (online).
// Everything but play_match returns bool in al; the upper bits of rax are garbage.
typedef uint64_t (*Fn4)(uint64_t, uint64_t, uint64_t, uint64_t);
// Call sites (signature starts at the E8); callees in comments are this build's, for reference only.
struct Site { const char* sig; const char* name; Fn4 orig; uint8_t* at; };
static Site g_sites[] = {
    {"E8 ? ? ? ? 84 C0 0F 85 ? ? ? ? 48 8B D5", "match_loop"},                             // 0x3f8353 -> 0x3f4870
    {"E8 ? ? ? ? 80 BB 97 00 00 00 00 8B E8", "play_match(end_type)"},                     // 0x3f49e1 -> 0x3f4c40
    {"E8 ? ? ? ? 0F B6 F0 EB 79 48 8B D7", "end1_handler"},                                // 0x3f4ae1 -> 0x3f8510
    {"E8 ? ? ? ? 0F B6 F0 EB 69 45 33 C0", "end2_handler"},                                // 0x3f4af1 -> 0x3f3210
    {"E8 ? ? ? ? 0F B6 F0 EB 56 41 B0 01", "end3_handler"},                                // 0x3f4b04 -> 0x3fb4b0
    {"E8 ? ? ? ? 0F B6 F0 EB 43 48 8B D7", "end4_handler"},                                // 0x3f4b17 -> 0x3fb4b0
    {"E8 ? ? ? ? 0F B6 F0 EB 33 48 8B D7", "end5_handler"},                                // 0x3f4b27 -> 0x3fa310 (retry handler)
    {"E8 ? ? ? ? 0F B6 F0 EB 23 48 8B D7", "end6_handler"},                                // 0x3f4b37 -> 0x3fb1e0
    {"E8 ? ? ? ? 0F B6 F0 EB 13 48 8B D7", "end7_playermatch_revenge"},                    // 0x3f4b47 -> 0x3f9d80
    {"E8 ? ? ? ? 0F B6 F0 EB 03 40 32 F6 80 BB 97 00 00 00 00", "end8_handler"},           // 0x3f4b57 -> 0x3fac40
};
static const int SITE_PLAY_MATCH = 1, SITE_RETRY = 6, SITE_REVENGE = 8;

// Experiment v3 (both players need it): on a mutually accepted online rematch, replay in place in the
// game's own per-match order instead of term() + reload. Off unless rematch_inplace.on sits next to the exe.
//   1. wait (game frame-wait on the battle coroutine) for the session's rematch handshake ->BATTLE_STAT_IDLE;
//      timeout -> leave the original 0 (normal teardown path)
//   2. network_setup(this, ctx) 0x3f8c60: per-match peer sync + online battle setup (match_loop prologue)
//   3. offline retry handler's "rematch, same characters" reset (0x3fa627..0x3fac1e, ends `mov al,1`):
//      reinit characters + battle start
// The step-3 thunk rebuilds 0x3fa310's frame (same pushes, sub rsp 0x30, rbx at [rsp+0x78]) and sets the
// only registers that path reads: r13 = [0x34ce030], r14 = this, r15 = ctx; +0xac = 0 keeps it off the
// character-select branch (the only rsi reader).
// Message box (one dialog slot at +0x58). NetSeqSession closes it at 0x391b98 right before starting the next
// battle; the in-place replay never reaches that, so "Connecting..." stays up. We do the same close.
static const int SESSION_WAIT_FRAMES = 60 * 30;  // ponytail: fixed 30 s timeout, tune if handshakes run longer
// Settings next to the exe (current directory = exe dir, like the log). Written in full on first launch.
static const char* const INI = ".\\rematch_mod.ini";
static void IniWrite(const char* sec, const char* key, int v) {
    char b[12]; sprintf(b, "%d", v);
    WritePrivateProfileStringA(sec, key, b, INI);
}
static int IniRead(const char* sec, const char* key, int def) {
    int v = GetPrivateProfileIntA(sec, key, -1, INI);
    if (v == -1) { v = def; IniWrite(sec, key, v); }  // missing: add it with the default so it's visible
    return v != 0;
}
static void LoadConfig(bool* seamless, bool* overlay) {
    // one-time migration from the old marker files (rematch_inplace.on / rematch_overlay.off)
    bool oldOn = GetFileAttributesA("rematch_inplace.on") != INVALID_FILE_ATTRIBUTES;
    bool oldOff = GetFileAttributesA("rematch_overlay.off") != INVALID_FILE_ATTRIBUTES;
    if (GetFileAttributesA(INI) == INVALID_FILE_ATTRIBUTES && (oldOn || oldOff)) {
        IniWrite("Rematch", "Seamless", oldOn);
        IniWrite("Overlay", "Enabled", !oldOff);
    }
    DeleteFileA("rematch_inplace.on");
    DeleteFileA("rematch_overlay.off");
    *seamless = IniRead("Rematch", "Seamless", 1);  // safe default: the in-place path needs the opponent's mod too
    *overlay = IniRead("Overlay", "Enabled", 1);
}
static bool g_inplaceReady;          // all anchors verified, thunk built
static volatile bool g_inplace;      // user toggle (overlay / file)
static Fn4 g_retryReset, g_networkSetup, g_waitFrames, g_msgboxClose;
static uint8_t** g_msgbox;

static bool BuildRetryThunk() {
    const uint8_t prologue[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x30,
                                0x4C, 0x8B, 0x2D};  // + mov r13, [rip+x] (r13 load at 0x3fa324)
    const uint8_t tail[] = {0xB0, 0x01, 0xEB, 0x02, 0x32, 0xC0, 0x48, 0x8B, 0x5C, 0x24, 0x78, 0x48, 0x83, 0xC4, 0x30,
                            0x41, 0x5F, 0x41, 0x5E, 0x41, 0x5D, 0x41, 0x5C, 0x5F, 0x5E, 0x5D, 0xC3};
    // retry handler = end5's callee (0x3fa310); reset entry 0x3fa627 and shared tail 0x3fac1e lie inside it
    uint8_t* h = (uint8_t*)g_sites[SITE_RETRY].orig;
    uint8_t* reset = Sig("49 8B CD E8 ? ? ? ? B9 01 00 00 00");
    uint8_t* t = Sig("B0 01 EB 02 32 C0 48 8B 5C 24 78 48 83 C4 30");
    uint8_t* ns = Sig("48 89 5C 24 08 48 89 6C 24 18 48 89 74 24 20 57 41 54 41 55 41 56 41 57 48 81 EC B0 01 00 00 48 8B 05 ? ? ? ?");
    uint8_t* wait = Sig("48 8B 49 28 89 51 18 48 83 C1 08 E9");  // ctx->[+28h].count = n; yield
    uint8_t* cs = Sig("48 8B 0D ? ? ? ? E8 ? ? ? ? 4C 8B 64 24 38");  // NetSeqSession: mov rcx, [msgbox]; call close
    if (!h || !reset || !t || !ns || !wait || !cs || memcmp(h, prologue, sizeof prologue) ||
        memcmp(t, tail, sizeof tail) || !(h < reset && reset < t && t < h + 0x1000))
        return false;
    uint8_t* glob = Rel32(h + 0x17);  // r13 global (0x34ce030)
    g_networkSetup = (Fn4)ns;
    g_waitFrames = (Fn4)wait;
    g_msgbox = (uint8_t**)Rel32(cs + 3);
    g_msgboxClose = (Fn4)Rel32(cs + 8);

    uint8_t code[] = {
        0x48, 0x89, 0x5C, 0x24, 0x10,                                // mov [rsp+10h], rbx
        0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,  // push rbp,rsi,rdi,r12..r15
        0x48, 0x83, 0xEC, 0x30,                                      // sub rsp, 30h
        0x49, 0x89, 0xCE,                                            // mov r14, rcx
        0x49, 0x89, 0xD7,                                            // mov r15, rdx
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,                          // mov rax, &global
        0x4C, 0x8B, 0x28,                                            // mov r13, [rax]
        0x41, 0xC6, 0x86, 0xAC, 0, 0, 0, 0,                          // mov byte [r14+0ACh], 0
        0x41, 0xC6, 0x86, 0xA2, 0, 0, 0, 1,                          // mov byte [r14+0A2h], 1: reload stage (0x3f8600) like offline VS
        0x31, 0xF6,                                                  // xor esi, esi
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,                          // mov rax, reset entry
        0xFF, 0xE0,                                                  // jmp rax (returns to our caller, al = 1)
    };
    memcpy(code + 28, &glob, 8);
    memcpy(code + 59, &reset, 8);
    uint8_t* thunk = NearAlloc(code, sizeof code);
    if (!thunk) return false;
    g_retryReset = (Fn4)thunk;
    return true;
}

static void GameWaitFrame(uint64_t ctx) { g_waitFrames(ctx, 1, 0, 0); }

// Room member id -> SteamID: TkSteamClient::FromSM2MemberId 0x3537a0(client, CSteamID* out, uint16 member), the
// lookup doSend 0x35eff0 uses for every battle packet (own lock; unknown member -> 0). Anchor = doSend's
// `mov rcx, [rip -> client]; lea rdx, [rsp+58h]; mov [rsp+40h], rbx; call lookup; mov edx, [rsp+5Ch];
// mov ecx, edx; mov rbx, [rsp+58h]; shr ecx, 14h` (signature; resolved once).
typedef void (*MemberLookup_t)(void* client, uint64_t* out, uint64_t member);
static MemberLookup_t g_memberLookup;
static void** g_memberClient;
static bool ResolveMemberLookup() {
    if (g_memberLookup) return true;
    const uint8_t sig[] = {0x48, 0x8B, 0x0D, 0, 0, 0, 0, 0x48, 0x8D, 0x54, 0x24, 0x58, 0x48, 0x89, 0x5C, 0x24, 0x40,
                           0xE8, 0, 0, 0, 0, 0x8B, 0x54, 0x24, 0x5C, 0x8B, 0xCA, 0x48, 0x8B, 0x5C, 0x24, 0x58, 0xC1, 0xE9, 0x14};
    uint8_t* s = FindUnique(sig, "xxx????xxxxxxxxxxx????xxxxxxxxxxxxxx");
    if (!s) return false;
    g_memberClient = (void**)(s + 7 + *(int32_t*)(s + 3));
    g_memberLookup = (MemberLookup_t)(s + 0x16 + *(int32_t*)(s + 0x12));
    return true;
}
static uint64_t OpponentSteamId() {
    void* client = ResolveMemberLookup() ? *g_memberClient : NULL;
    LONG opp = g_oppMember;
    if (!client || opp <= 0 || opp > 0xFFFF) return 0;
    uint64_t id = 0;
    g_memberLookup(client, &id, (uint16_t)opp);
    return id;
}
static const int PEER_WAIT_FRAMES = 60 * 10;  // like T8's requester: give up 10 s after accept -> normal rematch

// Fast battle start. SUBSTAT_SESSION_REMATCH_CHECK_BATTLE_START (substate 0x34, handler 0x373430, every frame on the
// game thread) normally waits 180 frames, publishes "accepted" (7) through Steam lobby member data, and the session
// owner, once both lobby states read 7, sets session state 6 and publishes it through lobby room data; each side
// picks HOST/GUEST when it sees 6. That is ~7 s of lobby relay. After the P2P handshake proved both accepted:
//   both sides: no 180-frame delay, both members' states = 7 -> the owner's own code sets 6 at once
//   owner (state became 6): send GO over P2P;  other side: GO -> state 6 -> its own code picks HOST/GUEST
// Role-free (the owner is whoever the game makes it); without GO the lobby path still completes.
// NetManager: session record at +0x3a4 (+0x3a5 state, +0x3b8/+0x3b9 the two battlers' states).
// NetInterCS: +0x18a4 m_bPlayerMatchRematch (enables the 180-frame delay).
typedef void (*Sub_t)(uint8_t*);
static Sub_t g_origCheckBattle;
static uint8_t** g_netMgr;
static const PeerLink* g_fastLink = &g_steamLink;  // swapped by the smoke test
static volatile bool g_fastArmed;
static uint64_t g_fastOpp;

static void HookCheckBattle(uint8_t* self) {
    uint8_t* nm = *g_netMgr;
    if (g_fastArmed && nm) {
        self[0x18a4] = 0;
        nm[0x3b8] = nm[0x3b9] = 7;
        PeerMsg m; uint64_t from;
        while (g_fastLink->recv(&m, &from))
            if (from == g_fastOpp && m.magic == PEER_MAGIC && m.type == PEER_GO) nm[0x3a5] = 6;
    }
    g_origCheckBattle(self);
    if (g_fastArmed && nm && nm[0x3a5] == 6) {
        g_fastArmed = false;
        g_fastLink->send(g_fastOpp, {PEER_MAGIC, PEER_VERSION, PEER_GO, 0});  // the other side may still wait
        Log("FAST: session state 6 -> battle connect");
    }
}

static bool HookCheckBattleStart() {
    // whole prologue through the two state checks, so the offsets written below are this exe's
    uint8_t* fn = Sig("48 89 5C 24 10 48 89 74 24 18 57 48 83 EC 20 48 8B 35 ? ? ? ? 48 8B D9 48 8D BE A4 03 00 00 "
                      "E8 ? ? ? ? 84 C0 74 ? BA 23 00 00 00 48 8B CE E8 ? ? ? ? E9 ? ? ? ? "
                      "80 BB A4 18 00 00 00 74 ? 8B 43 1C 3D B4 00 00 00 0F 82 ? ? ? ? 75 ? "
                      "48 8D 8E 00 03 00 00 C6 41 0B 07 E8 ? ? ? ? 48 8B 35 ? ? ? ? "
                      "80 7F 14 07 48 89 6C 24 30 75 ? 80 7F 15 07");
    uint8_t* site = Sig("E8 ? ? ? ? E9 ? ? ? ? 48 8B CB E8 ? ? ? ? EB 78");  // dispatcher case 0x34
    if (!fn || !site || Rel32(site + 1) != fn) return false;
    g_netMgr = (uint8_t**)Rel32(fn + 18);
    g_origCheckBattle = (Sub_t)PatchCall(site, (void*)&HookCheckBattle);
    return g_origCheckBattle != NULL;
}

// Ping reuse (like Tekken 8, which never re-measures on rematch). network_setup 0x3f8c60 resets the RTT object
// (0x3a1eb0(rtt, full)) and starts measuring (0x3a2d50(rtt, full)); with full = true the 16-slot sample ring and
// count (+0x150) are cleared and it waits for 17 fresh ping replies (~5.7 s). full = false is the game's own path
// for 2 of every 3 matches in its continuous modes: samples and the estimate (+0x154) survive, the wait ends at
// once, battle init copies +0x154 into m_nFixedRTT and "Adjust game RTT" still takes the higher of both sides.
// Only during our in-place network_setup, and only with a full sample set.
typedef void (*RttFn_t)(uint8_t* rtt, uint64_t full);
static RttFn_t g_origRttReset, g_origRttStart;
static volatile bool g_reuseRtt;
static volatile uint32_t g_reusedRttMs = UINT32_MAX;
static uint64_t RttFull(uint8_t* rtt, uint64_t full) {
    if (!g_reuseRtt || !(uint8_t)full || *(uint32_t*)(rtt + 0x150) <= 16) return full;
    g_reusedRttMs = *(uint32_t*)(rtt + 0x154);
    return 0;
}
static void HookRttReset(uint8_t* rtt, uint64_t full) { g_origRttReset(rtt, RttFull(rtt, full)); }
static void HookRttStart(uint8_t* rtt, uint64_t full) { g_origRttStart(rtt, RttFull(rtt, full)); }

// The one `call target` in [from, from+len), NULL if none or several.
static uint8_t* FindCallIn(uint8_t* from, size_t len, uint8_t* target) {
    uint8_t* hit = NULL;
    for (uint8_t* p = from; p + 5 <= from + len; ++p)
        if (*p == 0xE8 && Rel32(p + 1) == target) { if (hit) return NULL; hit = p; }
    return hit;
}

static bool HookRttReuse() {
    uint8_t* reset = Sig("48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 54 41 56 41 57 48 83 EC 20 45 33 E4 C7 81 40 01 00 00 FF FF FF FF");
    uint8_t* start = Sig("C6 81 4C 01 00 00 01 84 D2 74 0A C7 81 50 01 00 00 00 00 00 00 C3");  // +0x14c on, +0x150 = 0
    uint8_t* ns = (uint8_t*)g_networkSetup;
    uint8_t* cr = reset && ns ? FindCallIn(ns, 0x1200, reset) : NULL;
    uint8_t* cs = start && ns ? FindCallIn(ns, 0x1200, start) : NULL;
    if (!cr || !cs) return false;
    g_origRttReset = (RttFn_t)PatchCall(cr, (void*)&HookRttReset);
    g_origRttStart = (RttFn_t)PatchCall(cs, (void*)&HookRttStart);
    return g_origRttReset && g_origRttStart;
}

template <int N>
static uint64_t Wrap(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    if (RESEARCH) Log("NATIVE> %s enter", g_sites[N].name);
    if (N == SITE_REVENGE || N == SITE_PLAY_MATCH) g_fastArmed = false;
    if (N == SITE_REVENGE) g_rematchAccepted = g_sessionIdle = false;
    if (N == SITE_PLAY_MATCH && g_inplaceReady) PeerDrain(g_steamLink);  // messages from an earlier match are stale
    uint64_t r = g_sites[N].orig(a, b, c, d);
    if (RESEARCH) Log("NATIVE< %s -> %u", g_sites[N].name, N == SITE_PLAY_MATCH ? (uint32_t)r : (uint32_t)(uint8_t)r);
    if (N == SITE_REVENGE && g_inplaceReady && g_inplace && g_rematchAccepted && !(uint8_t)r) {
        uint64_t opp = OpponentSteamId();
        g_status = "Checking opponent's mod";
        if (!opp || !PeerHandshake(g_steamLink, b, opp, PEER_WAIT_FRAMES)) {
            Log("PEER: no answer from opponent's mod (id %llu) -> normal rematch", (unsigned long long)opp);
            g_status = "Opponent has no mod: normal rematch";
            return r;
        }
        Log("PEER: opponent's mod answered -> in-place rematch");
        g_fastOpp = opp;
        g_fastArmed = g_origCheckBattle != NULL;
        Log("EXPERIMENT: rematch accepted -> waiting for session handshake");
        g_status = "Waiting for session handshake";
        int f = 0;
        while (!g_sessionIdle && f < SESSION_WAIT_FRAMES) { g_waitFrames(b, 1, 0, 0); ++f; }
        if (!g_sessionIdle) {
            Log("EXPERIMENT: no session handshake after %d frames -> normal teardown", f);
            g_status = "Handshake timeout: normal rematch";
            return r;
        }
        Log("EXPERIMENT: session idle after %d frames -> network_setup", f);
        g_status = "Syncing with opponent";
        g_reusedRttMs = UINT32_MAX;
        g_reuseRtt = true;
        g_networkSetup(a, b, 0, 0);
        g_reuseRtt = false;
        if (g_reusedRttMs != UINT32_MAX) Log("FAST: ping reused (%u ms estimate), no re-measure", g_reusedRttMs);
        Log("EXPERIMENT: network_setup done -> offline retry reset");
        g_status = "Restarting in place";
        r = g_retryReset(a, b, c, d);
        Log("EXPERIMENT: retry reset -> %u (match loop replays in place)", (uint32_t)(uint8_t)r);
        uint8_t* mb = *g_msgbox;
        bool open = mb && *(void**)(mb + 0x58);
        if (open) g_msgboxClose((uint64_t)mb, 0, 0, 0);
        Log("EXPERIMENT: message box %s", open ? "closed (was open)" : "already empty");
    }
    return r;
}
static Fn4 g_wraps[] = {Wrap<0>, Wrap<1>, Wrap<2>, Wrap<3>, Wrap<4>, Wrap<5>, Wrap<6>, Wrap<7>, Wrap<8>, Wrap<9>};
static_assert(sizeof g_wraps / sizeof *g_wraps == sizeof g_sites / sizeof *g_sites, "one wrapper per site");

#if RESEARCH
// ---------- UE probe: UObject::ProcessEvent (research builds only) ----------
// Layout from UnrealModLoader EngineInfo + disassembly (UE 4.13 fork):
//   UObject: Name(FName) +0x18, Outer +0x20. GNames global -> {FNameEntry** chunks[128]; int32 num @+0x400},
//   16384 entries per chunk; FNameEntry: Index @0 (bit0 = wide), name @+0x10.
// ponytail: ProcessEvent only sees C++->Blueprint calls (Receive*/On* events), not Blueprint->native calls.
static uint8_t* g_gnames;    // 0x368af60: `mov [rip -> GNames], rsi` in the name table init
static uint8_t* g_gobjects;  // 0x3693550: `lea rcx, [rip -> GObjects]`

typedef void (*ProcessEvent_t)(void*, void*, void*);
static ProcessEvent_t g_origPE;

static bool SafeRead(const void* addr, void* out, size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), addr, out, n, &got) && got == n;
}

static std::string NameOf(int32_t idx) {
    uint8_t* names;
    if (idx < 0 || !SafeRead(g_gnames, &names, 8) || !names) return "?";
    uint8_t* chunk; uint8_t* entry; int32_t flags; char buf[128] = {0};
    if (!SafeRead(names + (idx / 16384) * 8, &chunk, 8) || !chunk) return "?";
    if (!SafeRead(chunk + (idx % 16384) * 8, &entry, 8) || !entry) return "?";
    if (!SafeRead(entry, &flags, 4)) return "?";
    if (flags & 1) {  // wide name
        wchar_t w[128] = {0};
        SafeRead(entry + 0x10, w, sizeof w - 2);
        for (int i = 0; i < 127 && w[i]; ++i) buf[i] = (char)w[i];
    } else {
        SafeRead(entry + 0x10, buf, sizeof buf - 1);
    }
    return buf;
}

static std::string ObjName(void* obj) {
    int32_t idx;
    return obj && SafeRead((uint8_t*)obj + 0x18, &idx, 4) ? NameOf(idx) : "null";
}

static std::string OuterName(void* obj) {
    void* outer;
    return obj && SafeRead((uint8_t*)obj + 0x20, &outer, 8) ? ObjName(outer) : "null";
}

static const std::unordered_set<std::string> g_watch = {
    // level streaming
    "LoadStreamLevel", "UnloadStreamLevel", "ReloadStreamLevel", "LoadRequestedLevel",
    "RequestSwitchLevels", "SwitchLevels", "PostSwitchLevels", "OnReplayReloadedStage",
    "RequestTransition", "OnTransitionRequested", "OnTransitionCompleted",
    // characters / battle actors
    "ReceiveCharactersBeginLoad", "ReceiveCharactersBeginUnload", "ReceiveCharactersBeginReinitialize",
    "AsyncLoadCharacters", "AsyncLoadCharacter", "LoadCharacter", "ReinitializeCharacter",
    "SpawnBattleActors", "AsyncSpawnBattleActors", "DestroyBattleActors", "CleanUpItemsInLevel",
    // game mode flags
    "SetLevelLoadCompletedFlag", "SetLevelReLoadCompletedFlag", "SetReinitCharCompletedFlag",
    "SetSecretlySwitchingStageFlag", "SetLevelVisiblingFlag", "SetLevelLoadCancelFlag",
    // battle lifecycle events
    "OnPreInitBattle", "OnInitBattle", "OnUnloadLevel", "OnBattleEnd", "OnRoundSettled",
};

static SRWLOCK g_cacheLock = SRWLOCK_INIT;
static std::unordered_map<void*, std::string*> g_cache;  // UFunction* -> "Outer.Func" or NULL
static bool g_namesChecked, g_namesOk;

static std::string* Watched(void* fn) {
    AcquireSRWLockShared(&g_cacheLock);
    auto it = g_cache.find(fn);
    bool hit = it != g_cache.end();
    std::string* v = hit ? it->second : NULL;
    ReleaseSRWLockShared(&g_cacheLock);
    if (hit) return v;

    std::string name = ObjName(fn);
    v = g_watch.count(name) ? new std::string(OuterName(fn) + "." + name) : NULL;
    AcquireSRWLockExclusive(&g_cacheLock);
    g_cache.emplace(fn, v);
    ReleaseSRWLockExclusive(&g_cacheLock);
    return v;
}

static void HookPE(void* self, void* fn, void* parms) {
    if (!g_namesChecked) {  // first call: GObjects[0] must be the CoreUObject package ("/Script/CoreUObject")
        uint8_t* objs; void* obj0 = NULL;
        std::string n0 = SafeRead(g_gobjects + 0x10, &objs, 8) && SafeRead(objs, &obj0, 8) ? ObjName(obj0) : "?";
        g_namesOk = n0.size() >= 11 && n0.compare(n0.size() - 11, 11, "CoreUObject") == 0;
        g_namesChecked = true;
        Log(g_namesOk ? "[+] UE name table verified (GObjects[0]=%s)" : "[-] UE name table check failed (got '%s'); UE probe off", n0.c_str());
    }
    if (g_namesOk) {
        std::string* w = Watched(fn);
        if (w) {
            uint8_t p[8] = {0};
            if (parms) SafeRead(parms, p, 8);
            Log("UE> %s self=%s parms=%02x%02x%02x%02x%02x%02x%02x%02x", w->c_str(), ObjName(self).c_str(), p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
        }
    }
    g_origPE(self, fn, parms);
}

static void InstallUEProbe(PIMAGE_SECTION_HEADER rdata) {
    uint8_t* pe = Sig("40 55 56 57 41 54 41 55 41 56 41 57 48 81 EC F0 00 00 00");  // 0x936b80
    uint8_t* gn = Sig("48 89 35 ? ? ? ? 41 83 3F 00 0F 8D ? ? ? ?");
    uint8_t* go = Sig("48 8D 0D ? ? ? ? E8 ? ? ? ? E8 ? ? ? ? 48 8B D6");
    // 0x12be28f: the one direct call (others go through the vtable)
    uint8_t* dc = Sig("E8 ? ? ? ? 48 8B 5C 24 30 48 8B 6C 24 38 48 8B 74 24 40 48 83 C4 20 5F C3 CC CC CC CC CC CC CC 48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18");
    if (!pe || !gn || !go) { Log("[-] ProcessEvent/GNames/GObjects signature not found; UE probe off"); return; }
    g_gnames = Rel32(gn + 3);
    g_gobjects = Rel32(go + 3);
    g_origPE = (ProcessEvent_t)pe;

    void* hook = (void*)&HookPE;
    uint64_t* p = (uint64_t*)(g_base + rdata->VirtualAddress);
    size_t n = rdata->Misc.VirtualSize / 8, patched = 0;
    for (size_t i = 0; i < n; ++i)
        if (p[i] == (uint64_t)g_origPE) { WriteCode(&p[i], &hook, 8); ++patched; }
    bool direct = dc && Rel32(dc + 1) == pe && PatchCall(dc, hook);
    Log("[+] ProcessEvent hooked: %zu vtable slots, direct call %s", patched, direct ? "ok" : "MISSING");
}
#endif

// ---------- ImGui overlay (F7) ----------
// Hooks IDXGISwapChain::Present/ResizeBuffers through the vtable shared by every swap chain dxgi creates
// (read from a throwaway device), so no detour library. Toggle persists as rematch_inplace.on.
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);
typedef HRESULT (STDMETHODCALLTYPE *Present_t)(IDXGISwapChain*, UINT, UINT);
static IDXGISwapChain* g_sc;           // the one swap chain the overlay draws on (first game window presented)
static ID3D11Device* g_dev;
static ID3D11DeviceContext* g_ctx;
static ID3D11RenderTargetView* g_rtv;
static WNDPROC g_origWndProc;
static volatile bool g_menu;
static DWORD g_hintUntil;
static volatile bool g_overlayReady;  // set only after ImGui is fully initialized
static bool g_overlayFailed;
// UE4 can call Present from more than one thread (RHI thread, loading-screen thread); ImGui is single-threaded.
static SRWLOCK g_overlayLock = SRWLOCK_INIT;
static const char* volatile g_overlayStep = "none";  // breadcrumb for the crash log

static LRESULT CALLBACK OverlayWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_KEYDOWN && wp == VK_F7 && !(lp & (1 << 30))) g_menu = !g_menu;
    if (g_menu && ImGui_ImplWin32_WndProcHandler(h, msg, wp, lp)) return 1;
    return CallWindowProcW(g_origWndProc, h, msg, wp, lp);
}

static void SetInplace(bool on) {
    g_inplace = on;
    IniWrite("Rematch", "Seamless", on);
    Log("[*] Seamless rematch %s (overlay)", on ? "ON" : "off");
}

static void DrawOverlay() {
    if (g_menu) {
        ImGui::SetNextWindowPos(ImVec2(30, 30), ImGuiCond_FirstUseEver);
        bool open = true;
        ImGui::Begin("Tekken 7 Seamless Rematch  [F7]", &open, ImGuiWindowFlags_AlwaysAutoResize);
        if (!open) g_menu = false;
        if (!g_inplaceReady) {
            ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "Unavailable: unsupported game build or patch check failed.");
            ImGui::TextUnformatted("See rematch_mod.log next to the game exe.");
        } else {
            bool on = g_inplace;
            if (ImGui::Checkbox("Seamless online rematch", &on)) SetInplace(on);
            ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "Both players need this mod with this ON.");
            ImGui::TextUnformatted("Opponent without the mod: turn it OFF, or the rematch desyncs.");
            ImGui::Separator();
            ImGui::Text("Status: %s", g_status);
            if (g_lastRematchMs) ImGui::Text("Last rematch: %.1f s from accept to fight", g_lastRematchMs / 1000.0f);
        }
        ImGui::End();
    } else if (GetTickCount() < g_hintUntil) {
        ImGui::SetNextWindowPos(ImVec2(10, 10));
        ImGui::SetNextWindowBgAlpha(0.6f);
        ImGui::Begin("##hint", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs);
        ImGui::Text("Seamless Rematch: %s   (F7 for menu)", !g_inplaceReady ? "unavailable" : g_inplace ? "ON" : "off");
        ImGui::End();
    }
}

static void CreateRtv(IDXGISwapChain* sc) {
    ID3D11Texture2D* back = nullptr;
    if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back)) && back) {
        g_dev->CreateRenderTargetView(back, nullptr, &g_rtv);
        back->Release();
    }
}

static bool InitOverlay(IDXGISwapChain* sc) {
    DXGI_SWAP_CHAIN_DESC desc;
    if (FAILED(sc->GetDesc(&desc)) || !desc.OutputWindow || !IsWindow(desc.OutputWindow)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(desc.OutputWindow, &pid);
    if (pid != GetCurrentProcessId()) return false;
    ID3D11Device* dev = nullptr;
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev)) || !dev) return false;
    g_overlayStep = "init";
    g_dev = dev;
    g_dev->GetImmediateContext(&g_ctx);
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    if (!ImGui_ImplWin32_Init(desc.OutputWindow) || !ImGui_ImplDX11_Init(g_dev, g_ctx)) {
        Log("[-] Overlay: ImGui backend init failed; overlay off");
        g_overlayFailed = true;
        return false;
    }
    g_origWndProc = (WNDPROC)SetWindowLongPtrW(desc.OutputWindow, GWLP_WNDPROC, (LONG_PTR)OverlayWndProc);
    g_sc = sc;
    g_hintUntil = GetTickCount() + 10000;
    g_overlayReady = true;
    Log("[+] Overlay ready (F7)");
    return true;
}

static void DrawFrame(IDXGISwapChain* sc) {
    if (!g_overlayReady && !g_overlayFailed && !InitOverlay(sc)) return;
    if (!g_overlayReady || sc != g_sc) return;  // other swap chains / devices: never touch
    if (!g_rtv) { g_overlayStep = "rtv"; CreateRtv(sc); }
    g_overlayStep = "newframe";
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    ImGui::GetIO().MouseDrawCursor = g_menu;
    g_overlayStep = "draw";
    DrawOverlay();
    ImGui::Render();
    if (g_rtv) {
        g_overlayStep = "render";
        ID3D11RenderTargetView* oldRtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ID3D11DepthStencilView* oldDsv = nullptr;
        g_ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, &oldDsv);
        g_ctx->OMSetRenderTargets(1, &g_rtv, nullptr);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, oldDsv);
         for (auto* v : oldRtv) if (v) v->Release();
         if (oldDsv) oldDsv->Release();
        g_rtv->Release();
        g_rtv = nullptr;
     }
    g_overlayStep = "present";
}

static HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (!(flags & DXGI_PRESENT_TEST) && TryAcquireSRWLockExclusive(&g_overlayLock)) {
        DrawFrame(sc);
        ReleaseSRWLockExclusive(&g_overlayLock);
    }
    void** vt = *(void***)sc;
    Present_t realPresent = (Present_t)vt[8];
    return realPresent(sc, sync, flags);
}

static void InstallOverlay() {
    uint8_t* site = Sig("48 8B 01 FF 50 40 85 C0 79 28");  // 0xb35bdc: mov rax, [rcx]; call [rax+40h] (Present)
    if (!site) {
        Log("[-] Present call site signature not found; overlay off");
        return;
    }
    uint8_t* slot = NearJump((void*)&HookPresent);
    if (!slot) {
        Log("[-] NearJump failed for HookPresent; overlay off");
        return;
    }
    int32_t rel = (int32_t)(slot - (site + 5));
    uint8_t patch[6] = {0xE8, 0, 0, 0, 0, 0x90};
    memcpy(patch + 1, &rel, 4);
    WriteCode(site, patch, sizeof patch);
    Log("[+] Overlay hooked via engine Present call site (+0x%x)", (unsigned)(site - g_base));
}

// ---------- startup ----------
static DWORD WINAPI PatchThread(LPVOID) {
    Sleep(100);
    g_base = (uint8_t*)GetModuleHandleA(NULL);
    PIMAGE_NT_HEADERS nt = (PIMAGE_NT_HEADERS)(g_base + ((PIMAGE_DOS_HEADER)g_base)->e_lfanew);
    PIMAGE_SECTION_HEADER sec = IMAGE_FIRST_SECTION(nt), text = NULL, rdata = NULL;
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (!memcmp(sec[i].Name, ".text", 6)) text = &sec[i];
        if (!memcmp(sec[i].Name, ".rdata", 7)) rdata = &sec[i];
    }
    Log("[*] Tekken 7 seamless rematch loaded (%s build, exe stamp 0x%08lx)", RESEARCH ? "research" : "release", nt->FileHeader.TimeDateStamp);
    if (!text || !rdata) { Log("[-] sections not found"); return 0; }

    // Game trace: stub bytes occur twice in .text, so resolve it through the unique is_btl_loop call site.
    uint8_t* textBase = g_base + text->VirtualAddress;
    g_text = textBase;
    g_textSize = text->Misc.VirtualSize;
    const uint8_t patCall[] = {0x48, 0x8D, 0x0D, 0, 0, 0, 0, 0xE8, 0, 0, 0, 0, 0x84, 0xDB, 0x74, 0x78};
    const uint8_t stubBytes[] = {0x48, 0x89, 0x54, 0x24, 0x10, 0x4C, 0x89, 0x44, 0x24, 0x18, 0x4C, 0x89, 0x4C, 0x24, 0x20, 0xC3};
    uint8_t* cs = FindPattern(textBase, text->Misc.VirtualSize, patCall, "xxx????x????xxxx");
    uint8_t* stub = cs ? cs + 12 + *(int32_t*)(cs + 8) : NULL;
    if (stub && !memcmp(stub, stubBytes, sizeof stubBytes)) {
        uint8_t jmp[14] = {0xFF, 0x25, 0, 0, 0, 0};
        void* target = (void*)&GameTrace;
        memcpy(jmp + 6, &target, 8);
        WriteCode(stub, jmp, sizeof jmp);
        Log("[+] Game trace hooked");
    } else {
        Log("[-] Game trace stub not found");
    }

    bool seamless, overlay;
    LoadConfig(&seamless, &overlay);
    {
        for (size_t i = 0; i < sizeof g_sites / sizeof *g_sites; ++i) {
            g_sites[i].at = Sig(g_sites[i].sig);
            g_sites[i].orig = (Fn4)PatchCall(g_sites[i].at, (void*)g_wraps[i]);
            if (!g_sites[i].orig) Log("[-] native site %s mismatch, skipped", g_sites[i].name);
        }
        g_inplaceReady = g_sites[SITE_REVENGE].orig && BuildRetryThunk();
        if (g_inplaceReady && !HookCheckBattleStart()) Log("[-] battle-start signature not found; rematch uses the lobby wait");
        if (g_inplaceReady && !HookRttReuse()) Log("[-] ping signatures not found; rematch re-measures ping");
        g_inplace = g_inplaceReady && seamless;
        if (!g_inplaceReady) Log("[-] seamless rematch anchors mismatch; feature unavailable");
        Log("[+] Seamless rematch %s", g_inplace ? "ON" : "off");
#if RESEARCH
        InstallUEProbe(rdata);
#endif
        g_crashStep = &g_overlayStep;
        if (overlay) InstallOverlay();
        else Log("[*] Overlay disabled in rematch_mod.ini; seamless rematch follows its Seamless setting");
    }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        InitializeCriticalSection(&g_logLock);
        AddVectoredExceptionHandler(0, CrashLogger);
        DisableThreadLibraryCalls(hinstDLL);
        CreateThread(NULL, 0, PatchThread, NULL, 0, NULL);
    }
    return TRUE;
}
