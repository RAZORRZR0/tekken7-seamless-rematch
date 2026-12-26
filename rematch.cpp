// Tekken 7 seamless online rematch (t7rematch.asi, load with any ASI loader) + ImGui overlay (F7).
// Build: build.bat (release) / build.bat research (adds full game trace, match-loop and UE probes to the log).
// No exe version pin: every game address comes from a unique byte signature (see CONTRIBUTING.md); a feature whose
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
    // backtrace through the unwind tables (game frames as exe+rva)
    CONTEXT c = *e->ContextRecord;
    char bt[512]; int len = 0;
    for (int i = 0; i < 12 && c.Rip && len < (int)sizeof bt - 32; ++i) {
        DWORD64 img; PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &img, NULL);
        len += sprintf(bt + len, " %s%llx", img == (DWORD64)GetModuleHandleA(NULL) ? "+" : "?",
                       (unsigned long long)(img ? c.Rip - img : c.Rip));
        if (!f) { c.Rip = *(DWORD64*)c.Rsp; c.Rsp += 8; continue; }  // leaf
        void* hd; DWORD64 est;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, c.Rip, f, &c, &hd, &est, NULL);
    }
    Log("[!] backtrace:%s", bt);
    return EXCEPTION_CONTINUE_SEARCH;
}

// Set when the game logs a mutually accepted online rematch (playermatch_revenge, accept path), and when
// the session layer finishes its rematch handshake (battle connection re-established).
static volatile bool g_rematchAccepted, g_sessionIdle;
static volatile bool g_fastStarted;  // fast battle connect done, up to Ready-Fight: see HookRoomWait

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
// Online match made (NetInterCS::MatchedAsHost/MatchedAsClient, before the battle's movesets load): this machine's
// network side and when. The opponent's member id is also taken from the first battle packet sent to it
// ("NetPacketManager: Send packet:[...][send_to:opp]"), which comes before the battle-start sync above.
static volatile LONG g_mySide = -1;
static volatile DWORD g_matchTick;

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
    } else if (!strncmp(fmt, "NetInterCS::MatchedAs", 21) && strstr(fmt, "[my side:%d]")) {
        va_list a; va_start(a, fmt);
        g_mySide = va_arg(a, int);
        va_end(a);
        g_matchTick = GetTickCount();
    } else if (!strcmp(fmt, "NetPacketManager: Send packet:[id:%d][send_to:%d][recv_from:%d][seq:%d][reliable:%s][count:%d]\n")) {
        va_list a; va_start(a, fmt);
        va_arg(a, int); g_oppMember = va_arg(a, int);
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
    if (readyFight) g_fastStarted = false;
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

// IDA-style signature ("48 8B 0D ? ? ? ? E8"), unique in .text, else NULL. Generate with tools/siggen.py.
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
static const uint8_t PEER_VERSION = 4;             // bump when the in-place sequence changes; mismatch = fallback
// HELLO flags: PEER_WANT_SS = this player picked Simple Select in the rematch dialog (opens it for both).
// SS_STATE: the sender's own Simple Select panel (a = row | item<<8 | side<<16 | decided<<24, b = character index,
// c = customized-slot index, d = fighter). SS_FINAL: a = cancelled, b = fighter, c = costume, d = custom slot.
// ACCEPT: the sender accepted the rematch and waits (see HookSelecting). SYNC: the sender is at BATTLE_START_SYNC.
enum : uint8_t { PEER_HELLO = 1, PEER_GO = 2, PEER_SS_STATE = 3, PEER_SS_FINAL = 4, PEER_ACCEPT = 5, PEER_SYNC = 6 };
enum : uint16_t { PEER_WANT_SS = 1 };
struct PeerMsg { uint32_t magic; uint8_t version, type; uint16_t flags; int32_t a, b, c, d; };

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
static bool PeerHandshake(const PeerLink& l, uint64_t ctx, uint64_t opponent, int frames, uint16_t myFlags = 0,
                          uint16_t* theirFlags = NULL) {
    const PeerMsg hello = {PEER_MAGIC, PEER_VERSION, PEER_HELLO, myFlags};
    for (int f = 0; f < frames; ++f) {
        if (f % 20 == 0) l.send(opponent, hello);
        PeerMsg m; uint64_t from;
        while (l.recv(&m, &from))
            if (from == opponent && m.magic == PEER_MAGIC && m.type == PEER_HELLO) {
                if (m.version != PEER_VERSION) { Log("PEER: opponent mod version %u, ours %u", m.version, PEER_VERSION); return false; }
                if (theirFlags) *theirFlags = m.flags;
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
static const int SESSION_WAIT_FRAMES = 60 * 30;  // fixed 30 s timeout; raise it if handshakes ever run longer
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
// ---------- boot straight to the main menu ----------
// CGameSequence::game_seq starts the attract loop (CAttractLoopConsole) through AttractNew(stack, noLogos, autoTitle)
// (0x3e7320, call at 0x3e8192). The game passes noLogos=1 (no logos, no opening movie) and autoTitle=1 (CTitle accepts
// without a press) when it returns to the title later; on the first boot we pass the same. The title's loading after
// the press (save data, Steam checks) runs as usual, then the main menu opens.
typedef void* (*AttractNew_t)(void* stack, uint8_t noLogos, uint32_t autoTitle);
static AttractNew_t g_origAttract;
static volatile LONG g_bootSeen;
static void* HookAttract(void* stack, uint8_t noLogos, uint32_t autoTitle) {
    if (!InterlockedExchange(&g_bootSeen, 1)) {  // first boot only; later returns to the title stay as the game has them
        Log("[*] Boot: logos, opening movie and title screen skipped");
        noLogos = 1; autoTitle = 1;
    }
    return g_origAttract(stack, noLogos, autoTitle);
}
static bool HookBoot() {
    g_origAttract = (AttractNew_t)PatchCall(Sig("E8 ? ? ? ? 48 8B F8 80 78 60 00"), (void*)&HookAttract);
    return g_origAttract != NULL;
}

// Portrait swap after an in-place rematch: the retry path re-runs HudSetup (0x4c5a70), which stores the portrait and
// name-art textures at hud + slot*0x38 (slot = side ^ hud[+0x43]) while its bind loop reads hud + side*0x38 and flips
// again. Offline the flip is always 0, so only an online client (flip 1) replaying in place sees the portraits swap;
// the online HUD load (0x4c4a30) indexes by side. Point the store at the side index ([rsp+0x70]) like every other
// texture there: imul r13, [rsp+0x78], 0x38 -> [rsp+0x70].
static uint8_t* g_hudIconIdx;
static bool FixHudPortraits() {
    g_hudIconIdx = Sig("4C 6B 6C 24 78 38 48 8B 4E 20");
    if (!g_hudIconIdx) return false;
    const uint8_t side = 0x70;
    WriteCode(g_hudIconIdx + 4, &side, 1);
    return true;
}

static bool g_inplaceReady;          // all anchors verified, thunk built
static volatile bool g_inplace;      // user toggle (overlay / file)
static Fn4 g_retryReset, g_networkSetup, g_waitFrames, g_msgboxClose;
static uint8_t** g_msgbox;
static uint8_t* g_retrySlot2;  // retry handler's `mov edx, 2` (second player's slot) in its character-change branch
// Offline-only writes of that branch (offsets from g_retrySlot2), skipped on an online reload so the match's own
// settings stay: setup+4 local side (0x2c8bb0), setup+8 screen mirror = 0 (0x10d05d0), setup+9/+0xa side flags = 0
// (0x2c8bc0 x2), stage from the first slot (0x2c8bd0), setup+0x97c battle seed = local random (both machines must
// keep the seed the host sent as nRandSeed, or intros and everything random differ).
static const struct { uint8_t off, len; } KEEP[] = {{0x3c, 5}, {0x4c, 5}, {0x61, 5}, {0x78, 5}, {0x8d, 5}, {0xb4, 6}};
static uint8_t g_keepOrig[6][6];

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
        // the prologue's game-setup object (0x3fa331..0x3fa349): rsi and [rsp+80h]; the character-change path
        // reads it back after HudSetup (0x3fa9b5 -> 0x3faba0), and [rsp+80h] is our caller's shadow space otherwise
        0x49, 0x8D, 0x8D, 0x60, 0x04, 0, 0,                          // lea rcx, [r13+460h]
        0x48, 0x8B, 0x01, 0xFF, 0x50, 0x10,                          // mov rax, [rcx]; call [rax+10h]
        0x48, 0x8B, 0xC8,                                            // mov rcx, rax
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,                          // mov rax, setup getter (0x26061b0)
        0xFF, 0xD0,                                                  // call rax
        0x48, 0x8B, 0xF0,                                            // mov rsi, rax
        0x48, 0x89, 0x84, 0x24, 0x80, 0, 0, 0,                       // mov [rsp+80h], rax
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,                          // mov rax, reset entry
        0xFF, 0xE0,                                                  // jmp rax (returns to our caller, al = 1)
    };
    static const uint8_t setup[] = {0x4C, 0x8B, 0xF1, 0x4C, 0x8B, 0xFA, 0x49, 0x8D, 0x8D, 0x60, 0x04, 0, 0,
                                    0x48, 0x8B, 0x01, 0xFF, 0x50, 0x10, 0x48, 0x8B, 0xC8, 0xE8};  // 0x3fa32b..0x3fa341
    if (memcmp(h + 0x1b, setup, sizeof setup) || memcmp(h + 0x36, "\x48\x8B\xF0\x48\x89\x84\x24\x80\x00\x00\x00", 11))
        return false;
    uint8_t* getter = Rel32(h + 0x32);
    memcpy(code + 28, &glob, 8);
    memcpy(code + 73, &getter, 8);
    memcpy(code + 96, &reset, 8);
    uint8_t* s2 = Sig("BA 02 00 00 00 48 8B E8");  // 0x3fa671: rsi = slot(2) for the character-change branch
    // its first slot: `mov edx, 1` 0x11 bytes before; setup+4 (local side) from `mov ebx, [rbp+68h]` at +0x29
    g_retrySlot2 = s2 && reset < s2 && s2 < t && !memcmp(s2 - 0x11, "\xBA\x01\x00\x00\x00", 5) ? s2 : NULL;
    if (g_retrySlot2) {  // each skipped write must be exactly the call/store described at KEEP
        static const char* const body[5] = {"\x89\x51\x04\xC3", "\xC6\x41\x08\x00\xC3", "\x83\xFA\x02\x73\x07\x8B\xC2\x44\x88\x44\x08\x09",
                                            "\x83\xFA\x02\x73\x07\x8B\xC2\x44\x88\x44\x08\x09", "\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x57\x48\x83\xEC\x20\x89\x51\x14"};
        static const size_t bodyLen[5] = {4, 5, 12, 12, 18};
        bool ok = !memcmp(s2 + 0xb4, "\x89\x98\x7C\x09\x00\x00", 6);
        for (int i = 0; i < 5 && ok; ++i) ok = s2[KEEP[i].off] == 0xE8 && !memcmp(Rel32(s2 + KEEP[i].off + 1), body[i], bodyLen[i]);
        if (ok) for (int i = 0; i < 6; ++i) memcpy(g_keepOrig[i], s2 + KEEP[i].off, KEEP[i].len);
        else g_retrySlot2 = NULL;
    }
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
// For t7backport.asi's online season sync (any thread): the opponent's SteamID (0 = unknown), this machine's
// network side of the last online match (-1 = none yet) and the ms since that match was made.
extern "C" __declspec(dllexport) uint64_t T7SR_OnlineMatch(int* mySide, DWORD* msSince) {
    *mySide = g_mySide;
    *msSince = GetTickCount() - g_matchTick;
    return OpponentSteamId();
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
        g_fastStarted = true;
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

// Accept without the lobby. After "Rematch" the revenge handler (0x3f9d80) shows "Connecting..." and polls
// IsPlayerMatchRematchSelecting (0x37d750) every frame until both lobby states (+0x3b8/+0x3b9) read accepted (14); each
// press takes 3-4 s of lobby relay to get there. Polling means this player accepted, so say so over P2P, every 20 frames;
// an ACCEPT (or the HELLO that follows it) from the opponent sets both states at once. What was queued before our own
// press is dropped: the opponent may have timed out since, and resends while it still waits.
typedef bool (*NmTest_t)(uint8_t* nm);
static NmTest_t g_origSelecting, g_isOwner;
static int g_selFrame;                 // polls since the rematch dialog closed
static bool HookSelecting(uint8_t* nm) {
    uint64_t opp = g_inplaceReady && g_inplace ? OpponentSteamId() : 0;
    if (opp && nm) {
        PeerMsg m; uint64_t from; bool accepted = false;
        while (g_fastLink->recv(&m, &from))
            if (from == opp && m.magic == PEER_MAGIC && m.version == PEER_VERSION && (m.type == PEER_ACCEPT || m.type == PEER_HELLO)) accepted = true;
        if (g_selFrame % 20 == 0) g_fastLink->send(opp, {PEER_MAGIC, PEER_VERSION, PEER_ACCEPT, 0});
        if (accepted && g_selFrame) {
            if (nm[0x3b8] != 14 || nm[0x3b9] != 14) Log("FAST: both accepted (P2P), lobby not waited for");
            nm[0x3b8] = nm[0x3b9] = 14;
        }
        ++g_selFrame;
    }
    return g_origSelecting(nm);
}

// SubState_SessionRoomBattleWait (0x36fb50, substate 0x31, every frame until the room ends). When session state +0x3a5
// reads 7 it goes to the battle-start check; the owner sets 7 itself once both battlers' states are "done" (1, 10, 14, 15).
//   before the fast start: the other side doesn't wait for the owner's 7 to come through the lobby
//   after it (up to Ready-Fight): lobby updates still on their way carry the old 7 / 10 / 14, which would start the battle
//   connect a second time; put back what the running match has
static Sub_t g_origRoomWait;
static void HookRoomWait(uint8_t* self) {
    uint8_t* nm = *g_netMgr;
    if (nm && g_fastStarted) {
        if (nm[0x3a5] == 7) nm[0x3a5] = 6;
        for (int i = 0x3b8; i < 0x3ba; ++i) if (nm[i] < 16 && (0xc402 >> nm[i] & 1)) nm[i] = 7;
    } else if (nm && g_fastArmed && (nm[0x3a5] == 5 || nm[0x3a5] == 6) && !g_isOwner(nm)) nm[0x3a5] = 7;
    g_origRoomWait(self);
}

// BATTLE_STAT_BATTLE_START_SYNC (0x371f30) only counts 120 frames (+0x28) so that both sides are surely done connecting.
// Ask instead: go on as soon as the opponent says it is here too. No answer: the 120 frames run as usual.
static Sub_t g_origStartSync;
static volatile bool g_syncArmed;
static void HookStartSync(uint8_t* self) {
    uint32_t& frame = *(uint32_t*)(self + 0x28);
    if (g_syncArmed) {
        PeerMsg m; uint64_t from; bool here = false;
        const PeerMsg sync = {PEER_MAGIC, PEER_VERSION, PEER_SYNC, 0};
        if (frame % 20 == 0) g_fastLink->send(g_fastOpp, sync);
        while (!here && g_fastLink->recv(&m, &from)) here = from == g_fastOpp && m.magic == PEER_MAGIC && m.type == PEER_SYNC;
        if (here) { Log("FAST: both connected after %u frames", frame); g_fastLink->send(g_fastOpp, sync); frame = 121; }
        if (frame > 120) g_syncArmed = false;
    }
    g_origStartSync(self);
}

// network_setup's peer sync looks for the opponent's answer (packet 0x14) every 30 frames and waits 30 more after it. In
// our in-place network_setup: look every frame, go on right after a "ready" (1). A "not ready" (0) keeps the 30-frame
// pace, since the loop gives up after 120 rounds.
typedef uint32_t (*GetSync_t)(uint8_t* nm);
typedef bool (*HasPacket_t)(uint8_t* netInter, uint64_t id);
static GetSync_t g_origGetSync;
static HasPacket_t g_hasPacket;
static uint32_t g_lastSync;
static uint32_t HookGetSync(uint8_t* nm) { return g_lastSync = g_origGetSync(nm); }
static uint64_t HookSyncWait(uint64_t ctx, uint64_t n, uint64_t c, uint64_t d) {
    if (!g_reuseRtt || g_lastSync == 0) return g_waitFrames(ctx, n, c, d);
    uint8_t* nm;
    do g_waitFrames(ctx, 1, 0, 0);
    while (--n && g_lastSync != 1 && (nm = *g_netMgr) && *(uint8_t**)(nm + 0x28) && !g_hasPacket(*(uint8_t**)(nm + 0x28), 0x14));
    return 0;
}

static bool HookFastConnect() {  // after HookCheckBattleStart (g_netMgr)
    if (!g_origCheckBattle) return false;
    uint8_t* s1 = Sig("E8 ? ? ? ? 84 C0 74 12 BA 01 00 00 00");                      // 0x3f9ec7, the wait loop
    uint8_t* s2 = Sig("E8 ? ? ? ? 84 C0 75 16 48 8B 0D ? ? ? ? E8 ? ? ? ?");         // 0x3f9ee9, after it
    uint8_t* sel = Sig("80 B9 A5 03 00 00 05 72 F0 0F B6 91 B8 03 00 00");           // 0x37d79e: the offsets used above
    uint8_t* room = Sig("E8 ? ? ? ? E9 ? ? ? ? 48 8B CB E8 ? ? ? ? E9 ? ? ? ? 48 8B CB E8 ? ? ? ? E9 ? ? ? ? 48 8B CB E8 ? ? ? ? E9 ? ? ? ? 48 8B CB E8 ? ? ? ? EB 78");  // 0x375b30
    uint8_t* roomFn = Sig("48 8D 99 A4 03 00 00 48 8D A9 E8 02 00 00 E8 ? ? ? ? 84 C0");  // 0x36fb7e
    if (s1 && s2 && sel && room && roomFn && Rel32(s1 + 1) == Rel32(s2 + 1) && Rel32(s1 + 1) == sel - 0x4e && Rel32(room + 1) == roomFn - 0x2e) {
        g_isOwner = (NmTest_t)Rel32(roomFn + 15);
        g_origRoomWait = (Sub_t)PatchCall(room, (void*)&HookRoomWait);  // first: the others rely on its guard
        g_origSelecting = (NmTest_t)Rel32(s1 + 1);
        PatchCall(s1, (void*)&HookSelecting); PatchCall(s2, (void*)&HookSelecting);
    }
    uint8_t* st = Sig("E8 ? ? ? ? EB 26 48 8B CB E8 ? ? ? ? EB 1C 48 8B CB E8 ? ? ? ? EB 12 48 8B CB E8 ? ? ? ? EB 08 48 8B CB E8 ? ? ? ? FF 43 28");  // 0x369433
    if (st && !memcmp(Rel32(st + 1), "\x40\x53\x48\x83\xEC\x20\x83\x79\x28\x78", 10)) g_origStartSync = (Sub_t)PatchCall(st, (void*)&HookStartSync);
    uint8_t* gs = Sig("E8 ? ? ? ? 85 C0 74 0B 41 3B C6");                            // 0x3f998b
    uint8_t* w = Sig("E8 ? ? ? ? FF C7 83 FF 78 77 0B");                             // 0x3f9a08
    uint8_t* fn = gs ? Rel32(gs + 1) : NULL;
    if (fn && w && (Fn4)Rel32(w + 1) == g_waitFrames && !memcmp(fn + 0x12, "\xBA\x14\x00\x00\x00\xE8", 6)) {
        g_hasPacket = (HasPacket_t)Rel32(fn + 0x18);
        g_origGetSync = (GetSync_t)PatchCall(gs, (void*)&HookGetSync);
        PatchCall(w, (void*)&HookSyncWait);
    }
    Log("[*] fast connect: accept %d, start sync %d, peer sync %d", !!g_origRoomWait, !!g_origStartSync, !!g_origGetSync);
    return g_origRoomWait && g_origStartSync && g_origGetSync;
}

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

// ---------- Simple Select in the online rematch dialog ----------
// Offline VS's retry menu has "Simple Select": SwfCharacterSelectSimple (made by 0x3f25b0(list), coroutine
// 0x478430, movie SW_UI_CharacterSelect_Simple) over the live stage, then the retry handler's character-change
// branch (+0xac = 1) reloads both fighters in place. Online the rematch dialog (0x507e90) only offers the countdown
// "Rematch" and a decline. We add the game's own "Simple Select" entry (S2_003_qsel_000) as entry 2; the dialog's
// index->action table (0x284b7c0 = {0, 3, 0}) already treats index 2 as "rematch". If either player picks it, both
// mods open the overlay after the rematch handshake.
// Panels: block i at obj+0x688+i*0x378 (+0x200 row, +0x20c item, +0x218 side, +0x220 character index, +0x23c slot
// index, +0x256 decided, +0x25c fighter). Panel 0 = this player (player slot 1); panel 1 = the opponent (slot 3
// online). Each frame the per-side update 0x479c10(obj, ctx, side) reads its pad through 0x3ed510/0x3ed5f0 (held,
// pressed); panel 0 reads the local pad, panel 1 gets no input and mirrors the opponent's panel state (SS_STATE).
// Both decided (+0x8de, +0xc56) ends it; +0x670 = cancelled. The game's end-of-overlay fix-ups (0x477090 / 0x47b070)
// use offline slots 0/2, so they are skipped online; the picks are exchanged (SS_FINAL) and written into slots 1/3,
// sides restored, and the retry handler's branch runs with its "second player" slot read as 3.
typedef uint8_t* (*SsMake_t)(void* list);
typedef uint8_t* (*SsTask_t)(void* tasks);
typedef void (*SsFree_t)(void* list, void* obj);
typedef void (*SsSide_t)(uint8_t* obj, uint64_t ctx, uint64_t side);
typedef void (*Pad_t)(void* mgr, uint32_t* out, uint64_t port);
typedef void (*SsVoid_t)(uint8_t* obj);
typedef uint8_t* (*Slot_t)(void* mgr, uint64_t idx);
typedef void (*SlotSet_t)(uint8_t* slot, uint64_t v);
typedef void (*MenuAdd_t)(void* menu, const char* text, uint64_t idx, uint64_t a4, int32_t a5);
typedef int32_t (*MenuSel_t)(void* menu);
static SsTask_t g_ssTask; static SsMake_t g_ssMake; static SsFree_t g_ssFree; static SsSide_t g_ssOrigSide;
static Pad_t g_padHeld, g_padPressed; static SsVoid_t g_ssOrigMirror, g_ssOrigApply;
static Slot_t g_slot; static void** g_slotMgr; static SlotSet_t g_setFighter, g_setFighter2, g_setSide;
static MenuAdd_t g_menuAdd; static MenuSel_t g_menuSel;
static bool g_ssReady, g_ssEnabled;
static volatile bool g_ssPicked;      // this player chose "Simple Select" in the rematch dialog
static uint8_t* g_ssObj;              // overlay running online (game thread)
static int g_ssSide = -1;             // panel being updated
static int32_t g_ssRemote[4];         // opponent's panel state (SS_STATE a..d)
static bool g_ssHaveRemote;
static int g_ssFrame;                 // overlay frame (RunSimpleSelect loop)
// Online countdown ([0x34d6938]): when it reaches 0 the per-side update decides every panel (0x532710), also the
// mirrored one, and a decide on its Character row opens a sub-screen (obj+0x600+side*8) that stops its updates. The
// rematch dialog's countdown is still registered while the overlay runs, so the overlay's updates don't see it.
static void** g_ssTimer;
static const int SS_BLOCK = 0x688, SS_STRIDE = 0x378;
// Moveset row: online, row 2 of both panels is "Controller Settings" (item 3, text $Command_L2/_R2). With t7backport
// loaded it picks this player's season instead: left/right/Decide cycle the seasons that have the panel's character
// (Decide no longer opens the controller task). The pick goes to t7backport, whose load-time agreement with the
// opponent applies it; the opponent's panel shows their pick (SS_STATE flags = season + 1).
typedef void (*RawText_t)(void* movie, const char* var, const char* text, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef bool (*PadTest_t)(uint32_t* bits, uint64_t);
static RawText_t g_rawText;   // 0x458250: Flash text variable, text as given (0x4570e0 looks up a message id)
static PadTest_t g_isDecide;  // 0x2c3ed0: Decide in pressed bits (bit 12 or 13, by the confirm-button setting)
static struct { int (*count)(); const char* (*name)(int); int (*has)(int, int); int (*loaded)(int); void (*set)(int); } g_bp;
static int g_ssSeason, g_ssRemoteSeason;
static bool FindBackport() {
    if (g_bp.set) return true;
    HMODULE m = GetModuleHandleA("t7backport.asi");
    if (!m) return false;
    g_bp.count = (int (*)())GetProcAddress(m, "T7BP_SeasonCount");
    g_bp.name = (const char* (*)(int))GetProcAddress(m, "T7BP_SeasonName");
    g_bp.has = (int (*)(int, int))GetProcAddress(m, "T7BP_SeasonHas");
    g_bp.loaded = (int (*)(int))GetProcAddress(m, "T7BP_LoadedSeason");
    g_bp.set = (void (*)(int))GetProcAddress(m, "T7BP_SetMySeason");
    if (!g_bp.count || !g_bp.name || !g_bp.has || !g_bp.loaded || !g_bp.set) g_bp.set = NULL;
    return g_bp.set != NULL;
}
static bool SsSeasonRow() { return g_bp.set && g_bp.count() > 1 && g_rawText && g_isDecide; }  // 1 = seasons switched off
static void SsCycleSeason(int dir) {
    int n = g_bp.count(), s = g_ssSeason, fighter = *(int32_t*)(g_ssObj + SS_BLOCK + 0x25c);
    do s = (s + dir + n) % n; while (s && !g_bp.has(s, fighter));
    g_ssSeason = s;
}
static void SsShowSeasons(uint8_t* obj) {
    void* movie = *(void**)(obj + 0x40);
    if (!movie) return;
    char t[96];
    _snprintf(t, sizeof t - 1, "Moveset: %s", g_bp.name(g_ssSeason)); t[sizeof t - 1] = 0;
    g_rawText(movie, "$Command_L2", t, 0, 0, 0x400, 1, 0);
    // ponytail: the opponent's index is read in this machine's season list (the shared package has the same
    // folders); send the name if packages ever differ. Only the label: the load agrees by name.
    if (g_ssRemoteSeason >= 0) _snprintf(t, sizeof t - 1, "Moveset: %s", g_bp.name(g_ssRemoteSeason));
    else strcpy(t, "Moveset");
    g_rawText(movie, "$Command_R2", t, 0, 0, 0x400, 1, 0);
}

static void HookMenuAdd(void* menu, const char* text, uint64_t idx, uint64_t a4, int32_t a5) {
    g_menuAdd(menu, text, idx, a4, a5);
    if (g_ssEnabled && g_inplace) g_menuAdd(menu, "S2_003_qsel_000", 2, 0, -1);  // after the decline entry
}
static int32_t HookMenuSel(void* menu) {
    int32_t r = g_menuSel(menu);
    g_ssPicked = r == 2;
    if (g_ssPicked) Log("SS: Simple Select picked in the rematch dialog");
    return r;
}
static void HookPad(bool pressed, void* mgr, uint32_t* out, uint64_t port) {
    if (g_ssObj && g_ssSide == 1) { *out = 0; return; }  // one dword  // opponent's panel: mirrored, not driven
    if (!g_ssObj) { (pressed ? g_padPressed : g_padHeld)(mgr, out, port); return; }
    // this player's panel: any local pad (port 2). Presses are the held state's new bits, once per overlay frame:
    // the game's own pressed read came back empty on one machine (left/right, which repeat from held, still moved).
    static uint32_t held, prev, edge; static int frame = -1;
    if (frame != g_ssFrame) {
        frame = g_ssFrame;
        uint32_t gp = 0;
        g_padHeld(mgr, &held, 2); g_padPressed(mgr, &gp, 2);
        edge = (held & ~prev) | gp;
        if (RESEARCH && held != prev) Log("SS: held 0x%x", held);
        if (RESEARCH && edge) Log("SS: my input 0x%x", edge);
        prev = held;
        uint8_t* b = g_ssObj + SS_BLOCK;
        if (SsSeasonRow() && *(int32_t*)(b + 0x20c) == 3 && !b[0x256]) {  // Moveset row, panel not decided
            uint32_t dm = 0x1000;
            if (!g_isDecide(&dm, 0)) dm = 0x2000;
            if (edge & (0xC | dm)) {
                SsCycleSeason(edge & 4 ? -1 : 1);
                Log("SS: my moveset -> %s", g_bp.name(g_ssSeason));
                edge &= ~(0xC | dm);  // the game's Decide here would open the controller task
            }
        }
    }
    *out = pressed ? edge : held;
}
static void HookPadHeld(void* m, uint32_t* o, uint64_t p) { HookPad(false, m, o, p); }
static void HookPadPressed(void* m, uint32_t* o, uint64_t p) { HookPad(true, m, o, p); }
static void HookSsSide(uint8_t* obj, uint64_t ctx, uint64_t side) {
    if (obj == g_ssObj && side == 1 && g_ssHaveRemote) {
        uint8_t* b = obj + SS_BLOCK + SS_STRIDE;
        *(int32_t*)(b + 0x200) = g_ssRemote[0] & 0xff;
        *(int32_t*)(b + 0x20c) = (g_ssRemote[0] >> 8) & 0xff;
        *(int32_t*)(b + 0x218) = (g_ssRemote[0] >> 16) & 0xff;
        b[0x256] = (uint8_t)(g_ssRemote[0] >> 24);
        *(int32_t*)(b + 0x220) = g_ssRemote[1];
        *(int32_t*)(b + 0x23c) = g_ssRemote[2];
        *(int32_t*)(b + 0x25c) = g_ssRemote[3];
    }
    g_ssSide = obj == g_ssObj ? (int)side : -1;
    void* timer = NULL;
    if (obj == g_ssObj) { timer = *g_ssTimer; *g_ssTimer = NULL; }
    g_ssOrigSide(obj, ctx, side);
    if (obj == g_ssObj) *g_ssTimer = timer;
    g_ssSide = -1;
}
static void HookSsMirror(uint8_t* obj) { if (obj != g_ssObj) g_ssOrigMirror(obj); }  // offline slots 0/2
static void HookSsApply(uint8_t* obj) { if (obj != g_ssObj) g_ssOrigApply(obj); }

struct SlotSnap { int32_t fighter, costume, custom, side; };
static SlotSnap Snap(uint8_t* s) { return {*(int32_t*)(s + 0x10), *(int32_t*)(s + 0xc0a8), *(int32_t*)(s + 0xc298), *(int32_t*)(s + 0x68)}; }
static void Put(uint8_t* s, const SlotSnap& v) {
    g_setFighter(s, v.fighter); g_setFighter2(s, v.fighter);
    *(int32_t*)(s + 0xc0a8) = v.costume; *(int32_t*)(s + 0xc298) = v.custom;
    g_setSide(s, v.side);
}

// The game wants this battle over (opponent left, disconnect, shutdown): m_is_term +0x97 / m_is_request_term +0x9a, which
// each of its own wait loops checks every frame (0x3f9e30). Right after, it destroys the NetManager, and the overlay's
// normal exit (confirm and cancel alike: 0x478867 -> 0x40be90 -> 0x37db40) reads it without a null check.
static bool BattleEnding(uint64_t self) {
    return ((uint8_t*)self)[0x97] || ((uint8_t*)self)[0x9a] || (g_netMgr && !*g_netMgr);
}

// Runs the overlay on both machines (game coroutine `ctx`); true = new picks are in slots 1 and 3.
// False also when the battle is ending: the caller must check BattleEnding.
static bool RunSimpleSelect(uint64_t self, uint64_t ctx, uint64_t opp) {
    void* mgr = *g_slotMgr;
    uint8_t *me = mgr ? g_slot(mgr, 1) : NULL, *them = mgr ? g_slot(mgr, 3) : NULL;
    if (!me || !them) { Log("SS: player slots 1/3 missing -> plain rematch"); return false; }
    const SlotSnap me0 = Snap(me), them0 = Snap(them);
    Log("SS: open (me fighter %d side %d, opponent fighter %d side %d)", me0.fighter, me0.side, them0.fighter, them0.side);
    g_ssHaveRemote = false;
    g_ssRemoteSeason = -1;
    g_ssSeason = 0;
    if (FindBackport()) {
        int s = g_bp.loaded(g_mySide);
        g_ssSeason = s > 0 && s < g_bp.count() ? s : 0;
        Log("SS: moveset row (t7backport, %d seasons), this player's last season %s%s", g_bp.count(), g_bp.name(g_ssSeason),
            SsSeasonRow() ? "" : " - row off: game functions not found");
    }
    uint8_t* mb = *g_msgbox;  // "Connecting..." is modal: close it first, or it covers the panels and takes the input
    if (mb && *(void**)(mb + 0x58)) { g_msgboxClose((uint64_t)mb, 0, 0, 0); Log("SS: message box closed"); }
    uint8_t* obj = g_ssMake((uint8_t*)self + 0x50);
    obj[0x641] = 1;  // two-player panels, both must decide (offline VS's mode)
    // Per-side controller tasks (obj+0x10/+0x18): the coroutine makes them only in practice/offline VS, but its
    // exit and the Controller Setup row wait on them. Online they stay NULL -> make them as practice mode does.
    for (int i = 0; i < 2; ++i) {
        uint8_t*& t = *(uint8_t**)(obj + 0x10 + i * 8);
        if (t) continue;
        t = g_ssTask(obj + 0x20);
        t[0x2e] = 1; *(int32_t*)(t + 0x28) = 0; t[0x2c] = 0; t[0x2d] = 0;
    }
    g_ssObj = obj;
    int32_t last[4] = {-1, -1, -1, -1};
    bool peerFinal = false; PeerMsg fin = {};
    int lastSeason = -1, lastRemote = -1;
    for (int f = 0; !obj[0x5d8]; ++f) {
        uint8_t* b = obj + SS_BLOCK;
        int32_t st[4] = {(*(int32_t*)(b + 0x200) & 0xff) | (*(int32_t*)(b + 0x20c) & 0xff) << 8 |
                         (*(int32_t*)(b + 0x218) & 0xff) << 16 | b[0x256] << 24,
                         *(int32_t*)(b + 0x220), *(int32_t*)(b + 0x23c), *(int32_t*)(b + 0x25c)};
        if (RESEARCH && memcmp(st, last, sizeof st)) Log("SS: my panel row %d item %d character index %d fighter %d decided %d",
                                             st[0] & 0xff, (st[0] >> 8) & 0xff, st[1], st[3], (uint32_t)st[0] >> 24);
        if (SsSeasonRow()) {
            if (!g_bp.has(g_ssSeason, st[3])) g_ssSeason = 0;  // this character never had that season
            if (f == 0 || g_ssSeason != lastSeason || g_ssRemoteSeason != lastRemote || f % 30 == 0) SsShowSeasons(obj);
        }
        const uint16_t season = SsSeasonRow() ? (uint16_t)(g_ssSeason + 1) : 0;
        if (memcmp(st, last, sizeof st) || season != lastSeason + 1 || f % 30 == 0) {
            g_steamLink.send(opp, {PEER_MAGIC, PEER_VERSION, PEER_SS_STATE, season, st[0], st[1], st[2], st[3]});
            memcpy(last, st, sizeof st);
        }
        lastSeason = g_ssSeason; lastRemote = g_ssRemoteSeason;
        PeerMsg m; uint64_t from;
        while (g_steamLink.recv(&m, &from)) {
            if (from != opp || m.magic != PEER_MAGIC) continue;
            if (m.type == PEER_SS_STATE && !g_ssHaveRemote) Log("SS: first opponent state (row %d, character index %d, fighter %d)", m.a & 0xff, m.b, m.d);
            if (m.type == PEER_SS_STATE && m.flags && (int)m.flags - 1 != g_ssRemoteSeason && SsSeasonRow()) {
                g_ssRemoteSeason = m.flags - 1;
                Log("SS: opponent's moveset -> %s", g_bp.name(g_ssRemoteSeason));
            }
            if (m.type == PEER_SS_STATE && m.b >= -1 && m.b < 128) { g_ssRemote[0] = m.a; g_ssRemote[1] = m.b; g_ssRemote[2] = m.c; g_ssRemote[3] = m.d; g_ssHaveRemote = true; }
            if (m.type == PEER_SS_FINAL) { peerFinal = true; fin = m; if (m.a) obj[0x670] = 1; }  // their cancel ends ours
        }
        if (f > 60 * 120) obj[0x670] = 1;  // 2 min: give up, same characters
        g_ssFrame = f;
        g_waitFrames(ctx, 1, 0, 0);
        if (BattleEnding(self)) {  // destroy the overlay where it stands: its destructor closes movie and coroutine
            Log("SS: battle is ending (opponent left?) -> panels closed");
            g_ssObj = NULL;
            g_ssFree((uint8_t*)self + 0x50, obj);
            return false;
        }
    }
    bool cancelled = obj[0x670] != 0;
    g_ssObj = NULL;
    g_ssFree((uint8_t*)self + 0x50, obj);
    const SlotSnap mine = Snap(me);
    g_steamLink.send(opp, {PEER_MAGIC, PEER_VERSION, PEER_SS_FINAL, 0, cancelled, mine.fighter, mine.costume, mine.custom});
    for (int f = 0; !peerFinal && f < 60 * 10 && !BattleEnding(self); ++f) {
        PeerMsg m; uint64_t from;
        while (g_steamLink.recv(&m, &from))
            if (from == opp && m.magic == PEER_MAGIC && m.type == PEER_SS_FINAL) { peerFinal = true; fin = m; }
        if (!peerFinal) g_waitFrames(ctx, 1, 0, 0);
    }
    const bool bad = peerFinal && !fin.a && (uint32_t)fin.b >= 0x4b;  // 0x4b: char select's own id bound
    if (cancelled || !peerFinal || fin.a || bad) {
        Log("SS: %s -> same characters", !peerFinal ? "no answer from the opponent" : bad ? "opponent sent an unknown character" : "cancelled");
        Put(me, me0); Put(them, them0);
        return false;
    }
    Put(me, {mine.fighter, mine.costume, mine.custom, me0.side});  // sides stay as the match made them
    Put(them, {fin.b, fin.c, fin.d, them0.side});
    Log("SS: picks me fighter %d costume %d, opponent fighter %d costume %d", mine.fighter, mine.costume, fin.b, fin.c);
    if (SsSeasonRow()) g_bp.set(g_ssSeason);  // t7backport sends it to the opponent's at the reload
    return true;
}

static bool InstallSimpleSelect() {
    uint8_t *mk = Sig("E8 ? ? ? ? 49 89 86 B8 00 00 00 C6 80 41 06 00 00 01"),
            *fr = Sig("E8 ? ? ? ? 41 80 BE AD 00 00 00 00"),
            *sd = Sig("E8 ? ? ? ? FF C6 48 83 C7 08 48 81 C5 78 03 00 00"),
            *ap = Sig("E8 ? ? ? ? EB 08 48 8B CB E8 ? ? ? ? 48 8B 0D ? ? ? ?"),
            *mi = Sig("E8 ? ? ? ? 48 8B 0D ? ? ? ? 48 85 C9 74 05 E8 ? ? ? ? 48 8B 0D ? ? ? ? 48 85 C9 74 07"),
            *pd = Sig("E8 ? ? ? ? 48 8B 0D ? ? ? ? 48 8D 55 20 45 8B C6"),
            *ad = Sig("E8 ? ? ? ? 48 8B 4B 20 33 D2 41 B1 01 C7 43 2C FF FF FF FF"),
            *se = Sig("E8 ? ? ? ? 48 8B 53 20 48 8B CB 48 63 F8 E8 ? ? ? ? 83 7B 30 00"),
            *tk = Sig("E8 ? ? ? ? 48 89 07 48 8D 7F 08 C6 40 2E 01"),
            *tm = Sig("48 8B 0D ? ? ? ? 48 85 C9 0F 84 ? ? ? ? E8 ? ? ? ? 84 C0 0F 84 ? ? ? ? 8B 8F 0C 02 00 00");
    if (!mk || !fr || !sd || !ap || !mi || !pd || pd[0x13] != 0xE8 || !ad || !se || !tk || !tm || !g_retrySlot2) {
        Log("[-] Simple Select signatures: %d%d%d%d%d%d%d%d%d", !!mk, !!fr, !!sd, !!ap, !!mi, !!pd, !!ad, !!se, !!g_retrySlot2 && !!tk && !!tm);
        return false;
    }
    // slot accessors called by the apply function, told apart by their bodies (lookup; fighter +0x10/+0xc0a4;
    // fighter +0x14; side +0x68)
    uint8_t* fn = Rel32(ap + 1);
    uint8_t *lookup = NULL, *f1 = NULL, *f2 = NULL, *side = NULL;
    for (uint8_t* p = fn; p < fn + 0x130; ++p) {
        if (*p != 0xE8) continue;
        uint8_t* t = Rel32(p + 1);
        if (t < g_text || t + 16 > g_text + g_textSize) continue;  // a stray E8 byte inside another instruction
        if (!memcmp(t, "\x48\x8B\x01\x4C\x8B\x41\x08", 7)) lookup = t;
        else if (!memcmp(t, "\x89\x51\x10\x89\x91\xA4\xC0\x00\x00\xC3", 10)) f1 = t;
        else if (!memcmp(t, "\x89\x51\x14\xC3", 4)) f2 = t;
        else if (!memcmp(t, "\x8B\xC2\x89\x51\x68", 5)) side = t;
    }
    if (!lookup || !f1 || !f2 || !side || memcmp(fn + 0x1a, "\x48\x8B\x3D", 3)) {
        Log("[-] Simple Select: slot accessors not found (%d%d%d%d)", !!lookup, !!f1, !!f2, !!side);
        return false;
    }
    uint8_t* side0 = Rel32(sd + 1);
    g_slot = (Slot_t)lookup; g_slotMgr = (void**)Rel32(fn + 0x1d);
    g_setFighter = (SlotSet_t)f1; g_setFighter2 = (SlotSet_t)f2; g_setSide = (SlotSet_t)side;
    g_padHeld = (Pad_t)Rel32(pd + 1); g_padPressed = (Pad_t)Rel32(pd + 0x14);
    int pads = 0;  // the per-side update's own pad reads (2 held + 2 pressed)
    for (uint8_t* p = side0; p < side0 + 0xe00 && !(p[0] == 0xCC && p[1] == 0xCC); ++p) {
        if (*p != 0xE8) continue;
        uint8_t* t = Rel32(p + 1);
        if (t == (uint8_t*)g_padHeld) { PatchCall(p, (void*)&HookPadHeld); ++pads; p += 4; }
        else if (t == (uint8_t*)g_padPressed) { PatchCall(p, (void*)&HookPadPressed); ++pads; p += 4; }
    }
    if (pads != 4) { Log("[-] Simple Select: %d pad reads (want 4)", pads); return false; }
    g_ssTask = (SsTask_t)Rel32(tk + 1);
    // Moveset row helpers: the per-side update's Decide test right before the countdown check, and the raw text
    // setter (as t7backport's name tag finds it). Missing -> the row stays "Controller Settings".
    uint8_t* tx = Sig("4E 8B 84 E3 C8 00 00 00 E8");
    if (tm[-9] == 0xE8 && !memcmp(tm - 4, "\x84\xC0\x75", 3)) g_isDecide = (PadTest_t)Rel32(tm - 8);
    if (tx) g_rawText = (RawText_t)Rel32(tx + 9);
    if (!g_isDecide || !g_rawText) Log("[-] Simple Select: moveset row off (%d%d)", !!g_isDecide, !!g_rawText);
    g_ssTimer = (void**)Rel32(tm + 3);
    if (tm < side0 || tm > side0 + 0xe00) {
        Log("[-] Simple Select: countdown check not inside the per-side update");
        return false;
    }
    g_ssMake = (SsMake_t)Rel32(mk + 1); g_ssFree = (SsFree_t)Rel32(fr + 1);
    g_ssOrigSide = (SsSide_t)PatchCall(sd, (void*)&HookSsSide);
    g_ssOrigApply = (SsVoid_t)PatchCall(ap, (void*)&HookSsApply);
    g_ssOrigMirror = (SsVoid_t)PatchCall(mi, (void*)&HookSsMirror);
    g_menuAdd = (MenuAdd_t)PatchCall(ad, (void*)&HookMenuAdd);
    g_menuSel = (MenuSel_t)PatchCall(se, (void*)&HookMenuSel);
    return g_ssOrigSide && g_ssOrigApply && g_ssOrigMirror && g_menuAdd && g_menuSel;
}

// Meters of Akuma, Eliza and Geese (one HUD movie each). The character-change branch shows/hides them (0x3fb1a0) before
// the reload; online that reads the fighter from the player buffers, which still hold the previous character, so the old
// meter is marked shown. The per-frame update (0x4c7400 for Geese) then shows the new character's but never hides one
// that is marked shown: two meters. The buffers are current once the reset returns, so ask again there.
static void (*g_refreshMeters)();
static bool ResolveMeters() {
    g_refreshMeters = (void (*)())Sig("48 83 EC 28 48 8B 0D ? ? ? ? 48 85 C9 74 05 E8 ? ? ? ? 48 8B 0D ? ? ? ? 48 85 C9 74 05 "
                                      "E8 ? ? ? ? 48 8B 0D ? ? ? ? 48 85 C9 74 09 48 83 C4 28 E9");
    return g_refreshMeters != NULL;
}

template <int N>
static uint64_t Wrap(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    if (RESEARCH) Log("NATIVE> %s enter", g_sites[N].name);
    if (N == SITE_REVENGE || N == SITE_PLAY_MATCH) g_fastArmed = g_syncArmed = false;
    if (N == SITE_REVENGE) { g_rematchAccepted = g_sessionIdle = g_ssPicked = g_fastStarted = false; g_selFrame = 0; }
    if (N == SITE_PLAY_MATCH && g_inplaceReady) PeerDrain(g_steamLink);  // messages from an earlier match are stale
    uint64_t r = g_sites[N].orig(a, b, c, d);
    if (RESEARCH) Log("NATIVE< %s -> %u", g_sites[N].name, N == SITE_PLAY_MATCH ? (uint32_t)r : (uint32_t)(uint8_t)r);
    if (N == SITE_REVENGE && g_inplaceReady && g_inplace && g_rematchAccepted && !(uint8_t)r) {
        uint64_t opp = OpponentSteamId();
        g_status = "Checking opponent's mod";
        uint16_t theirFlags = 0;
        if (!opp || !PeerHandshake(g_steamLink, b, opp, PEER_WAIT_FRAMES, g_ssPicked ? PEER_WANT_SS : 0, &theirFlags)) {
            Log("PEER: no answer from opponent's mod (id %llu) -> normal rematch", (unsigned long long)opp);
            g_status = "Opponent has no mod: normal rematch";
            return r;
        }
        Log("PEER: opponent's mod answered -> in-place rematch");
        g_fastOpp = opp;
        g_fastArmed = g_origCheckBattle != NULL;
        g_syncArmed = g_origStartSync != NULL;
        Log("EXPERIMENT: rematch accepted -> waiting for session handshake");
        g_status = "Waiting for session handshake";
        int f = 0;
        while (!g_sessionIdle && f < SESSION_WAIT_FRAMES && !BattleEnding(a)) { g_waitFrames(b, 1, 0, 0); ++f; }
        if (!g_sessionIdle) {
            Log("EXPERIMENT: no session handshake after %d frames -> normal teardown", f);
            g_status = "Handshake timeout: normal rematch";
            g_fastStarted = false;
            return r;
        }
        Log("EXPERIMENT: session idle after %d frames -> network_setup", f);
        bool newChars = false;
        if (g_ssReady && (g_ssPicked || (theirFlags & PEER_WANT_SS))) {
            g_status = "Simple Select";
            newChars = RunSimpleSelect(a, b, opp);
        }
        if (BattleEnding(a)) {  // nothing to restart: the match loop sees the same flags and tears the battle down
            Log("EXPERIMENT: battle is ending -> normal teardown");
            g_status = "Opponent left";
            g_fastArmed = g_fastStarted = false;
            return r;
        }
        g_status = "Syncing with opponent";
        g_reusedRttMs = UINT32_MAX;
        g_reuseRtt = true;
        g_networkSetup(a, b, 0, 0);
        g_reuseRtt = false;
        if (g_reusedRttMs != UINT32_MAX) Log("FAST: ping reused (%u ms estimate), no re-measure", g_reusedRttMs);
        Log("EXPERIMENT: network_setup done -> offline retry reset");
        g_status = "Restarting in place";
        // Character-change branch (+0xac), offline VS code: fighter[0] = first slot, fighter[1] = second slot. Online
        // the fighters go by screen side (as MatchedAsClient writes them): the left player's slot first. Its
        // offline-only setup writes (KEEP) are skipped so side, mirror, flags, stage and battle seed stay the match's.
        const uint8_t ac = newChars;
        const bool right = newChars && *(int32_t*)(g_slot(*g_slotMgr, 1) + 0x68) == 1;
        const uint8_t first = right ? 3 : 1, second = right ? 1 : 3;
        WriteCode((uint8_t*)g_retryReset + 46, &ac, 1);
        g_matchTick = GetTickCount();  // the reset reloads the movesets: t7backport must still see a fresh online match
        if (newChars) {
            static const uint8_t nop[6] = {0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00};
            WriteCode(g_retrySlot2 - 0x10, &first, 1); WriteCode(g_retrySlot2 + 1, &second, 1);
            for (auto& k : KEEP) WriteCode(g_retrySlot2 + k.off, k.len == 6 ? nop : nop + 1, k.len);
            Log("SS: reload fighters by side (this player on the %s), match settings kept", right ? "right" : "left");
        }
        r = g_retryReset(a, b, c, d);
        if (newChars) {
            const uint8_t one = 1, two = 2, zero = 0;
            WriteCode(g_retrySlot2 - 0x10, &one, 1); WriteCode(g_retrySlot2 + 1, &two, 1);
            for (int i = 0; i < 6; ++i) WriteCode(g_retrySlot2 + KEEP[i].off, g_keepOrig[i], KEEP[i].len);
            WriteCode((uint8_t*)g_retryReset + 46, &zero, 1);
            if (g_refreshMeters && !BattleEnding(a)) g_refreshMeters();
        }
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
// Limitation: ProcessEvent only sees C++->Blueprint calls (Receive*/On* events), not Blueprint->native calls.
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
// Drawn from a patch at the engine's own Present call site (InstallOverlay). The toggle is saved in rematch_mod.ini.
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);
typedef HRESULT (STDMETHODCALLTYPE *Present_t)(IDXGISwapChain*, UINT, UINT);
static IDXGISwapChain* g_sc;           // the one swap chain the overlay draws on (first game window presented)
static ID3D11Device* g_dev;
static ID3D11DeviceContext* g_ctx;
static ID3D11RenderTargetView* g_rtv;
static WNDPROC g_origWndProc;
static volatile bool g_menu;
static volatile bool g_overlayOn = true;  // [Overlay] Enabled, switched live by the Mods page
static DWORD g_hintUntil;
static volatile bool g_overlayReady;  // set only after ImGui is fully initialized
static bool g_overlayFailed;
// UE4 can call Present from more than one thread (RHI thread, loading-screen thread); ImGui is single-threaded.
static SRWLOCK g_overlayLock = SRWLOCK_INIT;
static const char* volatile g_overlayStep = "none";  // breadcrumb for the crash log

static LRESULT CALLBACK OverlayWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_KEYDOWN && wp == VK_F7 && g_overlayOn && !(lp & (1 << 30))) g_menu = !g_menu;
    if (g_menu && ImGui_ImplWin32_WndProcHandler(h, msg, wp, lp)) return 1;
    return CallWindowProcW(g_origWndProc, h, msg, wp, lp);
}

static void SetInplace(bool on) {
    g_inplace = on;
    IniWrite("Rematch", "Seamless", on);
    Log("[*] Seamless rematch %s", on ? "ON" : "off");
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
            ImGui::TextUnformatted("Opponent without the mod: the normal rematch runs.");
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
    if (g_overlayOn && !(flags & DXGI_PRESENT_TEST) && TryAcquireSRWLockExclusive(&g_overlayLock)) {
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

// ---------- Main Menu > Options > Mods ----------
#define MODMENU_PATCH PatchCall
#include "modmenu.h"
extern "C" __declspec(dllexport) const ModRow* T7MM_Rows(int* n) {
    static const ModRow rows[] = {
        {"Seamless Rematch", "Online rematches start right away, without going back through the loading screens. Both players need the mod with this on.",
         [] { return g_inplaceReady ? (int)g_inplace : -1; }, SetInplace},
        {"Simple Select on Rematch", "Adds Simple Select to the online rematch menu, to change character without leaving. Needs Seamless Rematch.",
         [] { return g_ssReady ? (int)g_ssEnabled : -1; }, [](bool on) { g_ssEnabled = on; IniWrite("Rematch", "SimpleSelect", on); }},
        {"Skip Boot Screens", "Goes straight to the main menu when the game starts. Applies from the next start.",
         [] { return IniRead("Boot", "SkipToMenu", 1); }, [](bool on) { IniWrite("Boot", "SkipToMenu", on); }},
        {"F7 Overlay", "The mod's status window, opened with F7. If it was off when the game started, turning it on needs a restart.",
         [] { return (int)g_overlayOn; }, [](bool on) { g_overlayOn = on; if (!on) g_menu = false; IniWrite("Overlay", "Enabled", on); }},
    };
    *n = sizeof rows / sizeof *rows;
    return rows;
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
    Log(FixHudPortraits() ? "[+] Rematch portraits fixed (HUD side index)" : "[-] HUD portrait signature not found; portraits may swap after a rematch");
    if (IniRead("Boot", "SkipToMenu", 1)) Log(HookBoot() ? "[+] Boot goes straight to the main menu" : "[-] boot signature not found; boot unchanged");
    {
        for (size_t i = 0; i < sizeof g_sites / sizeof *g_sites; ++i) {
            g_sites[i].at = Sig(g_sites[i].sig);
            g_sites[i].orig = (Fn4)PatchCall(g_sites[i].at, (void*)g_wraps[i]);
            if (!g_sites[i].orig) Log("[-] native site %s mismatch, skipped", g_sites[i].name);
        }
        g_inplaceReady = g_sites[SITE_REVENGE].orig && BuildRetryThunk();
        if (g_inplaceReady && !HookCheckBattleStart()) Log("[-] battle-start signature not found; rematch uses the lobby wait");
        if (g_inplaceReady && !HookFastConnect()) Log("[-] fast connect incomplete; the rest uses the game's own waits");
        if (g_inplaceReady && !HookRttReuse()) Log("[-] ping signatures not found; rematch re-measures ping");
        g_ssEnabled = IniRead("Rematch", "SimpleSelect", 1);
        g_ssReady = g_inplaceReady && InstallSimpleSelect();
        if (g_ssReady && !ResolveMeters()) Log("[-] character meter signature not found; an old meter may stay after Simple Select");
        Log(g_ssReady ? "[+] Simple Select in the online rematch dialog%s" : "[-] Simple Select signatures not found; rematch dialog unchanged%s",
            g_ssReady && !g_ssEnabled ? " (off in rematch_mod.ini)" : "");
        g_ssEnabled = g_ssEnabled && g_ssReady;
        g_inplace = g_inplaceReady && seamless;
        if (!g_inplaceReady) Log("[-] seamless rematch anchors mismatch; feature unavailable");
        Log("[+] Seamless rematch %s", g_inplace ? "ON" : "off");
#if RESEARCH
        InstallUEProbe(rdata);
#endif
        g_crashStep = &g_overlayStep;
        g_overlayOn = overlay;
        if (overlay) InstallOverlay();
        else Log("[*] Overlay disabled in rematch_mod.ini; seamless rematch follows its Seamless setting");
    }
    InstallModMenu();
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
