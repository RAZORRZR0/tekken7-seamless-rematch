// Smoke test: runs the real patcher against a mapped TekkenGame-Win64-Shipping.exe (code is patched, never run),
// then draws the overlay menu through a real D3D11 swap chain.
//   build.bat smoke "<path>\TekkenGame-Win64-Shipping.exe"   (prints PASS, exit 0; details in obj\rematch_mod.log)
#include <windows.h>
static HMODULE g_image;
#define GetModuleHandleA(x) g_image  // PatchThread's "main module" = the mapped game exe
#define MODMENU_SMOKE
#include "rematch.cpp"
#undef GetModuleHandleA

#include <deque>
#include <thread>
#define CHECK(c) do { if (!(c)) { printf("FAIL: %s\n", #c); return 1; } } while (0)

// ---- simulated network for the mod-to-mod handshake: two (or more) peers, one thread each ----
static CRITICAL_SECTION g_netLock;
static std::deque<std::pair<uint64_t, PeerMsg>> g_inbox[4];  // indexed by SteamID 1..3
static thread_local uint64_t t_self;
static bool SimSend(uint64_t to, const PeerMsg& m) {
    EnterCriticalSection(&g_netLock); g_inbox[to].push_back({t_self, m}); LeaveCriticalSection(&g_netLock); return true;
}
static bool SimRecv(PeerMsg* m, uint64_t* from) {
    EnterCriticalSection(&g_netLock);
    bool got = !g_inbox[t_self].empty();
    if (got) { *from = g_inbox[t_self].front().first; *m = g_inbox[t_self].front().second; g_inbox[t_self].pop_front(); }
    LeaveCriticalSection(&g_netLock);
    return got;
}
static void SimFrame(uint64_t) { Sleep(1); }
static const PeerLink g_sim = {SimSend, SimRecv, SimFrame};

// Runs peers 1 and 2 (peer 2 optional / delayed / replaced by a custom sender); returns both results.
static void Duel(bool* r1, bool* r2, bool run2, int delay2, void (*custom2)() = NULL) {
    for (auto& q : g_inbox) q.clear();
    *r2 = false;
    std::thread b([&] {
        t_self = 2;
        Sleep(delay2);
        if (custom2) custom2(); else if (run2) *r2 = PeerHandshake(g_sim, 0, 1, 300);
    });
    t_self = 1;
    *r1 = PeerHandshake(g_sim, 0, 2, 300);
    b.join();
}

static int TestPeer() {
    InitializeCriticalSection(&g_netLock);
    bool a, b;
    Duel(&a, &b, true, 0);   CHECK(a && b);            // both mods: both go in place
    Duel(&a, &b, true, 150); CHECK(a && b);            // opponent accepts ~150 frames later: still both
    Duel(&a, &b, false, 0);  CHECK(!a);                // opponent without the mod: timeout -> normal rematch
    {   // HELLO carries "picked Simple Select" to the other side
        for (auto& q : g_inbox) q.clear();
        uint16_t got = 0; bool ok2 = false;
        std::thread t([&] { t_self = 2; ok2 = PeerHandshake(g_sim, 0, 1, 300, PEER_WANT_SS); });
        t_self = 1; bool ok1 = PeerHandshake(g_sim, 0, 2, 300, 0, &got); t.join();
        CHECK(ok1 && ok2 && got == PEER_WANT_SS);
    }
    Duel(&a, &b, false, 0, [] { SimSend(1, {PEER_MAGIC, PEER_VERSION + 1, PEER_HELLO, 0}); });
    CHECK(!a);                                         // other mod version: fallback
    Duel(&a, &b, false, 0, [] { t_self = 3; SimSend(1, {PEER_MAGIC, PEER_VERSION, PEER_HELLO, 0}); });
    CHECK(!a);                                         // HELLO from someone else in the room: ignored
    // stale HELLO left from an earlier match is dropped by PeerDrain at match start
    for (auto& q : g_inbox) q.clear();
    t_self = 2; SimSend(1, {PEER_MAGIC, PEER_VERSION, PEER_HELLO, 0});
    t_self = 1; PeerDrain(g_sim);
    CHECK(!PeerHandshake(g_sim, 0, 2, 50));

    // fast battle start: hook resolved by signature, then the owner/other exchange over the simulated link
    CHECK((uint8_t*)g_origCheckBattle == g_base + 0x373430 && (uint8_t*)g_netMgr == g_base + 0x34d0b80);
    {
        static bool owner;
        Sub_t realOrig = g_origCheckBattle; uint8_t** realNm = g_netMgr; const PeerLink* realLink = g_fastLink;
        g_origCheckBattle = [](uint8_t* self) {  // the game's 0x34 handler, reduced
            uint8_t* nm = *g_netMgr;
            if (self[0x18a4]) return;  // 180-frame delay
            if (owner && nm[0x3b8] == 7 && nm[0x3b9] == 7) nm[0x3a5] = 6;
            if (nm[0x3a5] == 6) self[0x18] = 0x31;
        };
        static uint8_t self1[0x2000], self2[0x2000], nm1[0x400], nm2[0x400];
        uint8_t* nmPtr; g_netMgr = &nmPtr; g_fastLink = &g_sim;
        for (auto* p : {self1, self2}) p[0x18a4] = 1;
        nm1[0x3a5] = nm2[0x3a5] = 7;
        for (auto& q : g_inbox) q.clear();
        g_fastArmed = false; nmPtr = nm2; HookCheckBattle(self2);
        CHECK(self2[0x18a4] == 1 && self2[0x18] == 0);  // not armed: untouched (lobby path)
        t_self = 2; owner = false; nmPtr = nm2; g_fastOpp = 1; g_fastArmed = true; HookCheckBattle(self2);
        CHECK(self2[0x18a4] == 0 && self2[0x18] == 0 && g_fastArmed);  // other side waits for GO
        t_self = 1; owner = true; nmPtr = nm1; g_fastOpp = 2; g_fastArmed = true; HookCheckBattle(self1);
        CHECK(self1[0x18] == 0x31 && nm1[0x3a5] == 6 && !g_fastArmed);  // owner: own code set 6, GO sent
        t_self = 2; owner = false; nmPtr = nm2; g_fastOpp = 1; g_fastArmed = true; HookCheckBattle(self2);
        CHECK(self2[0x18] == 0x31 && nm2[0x3a5] == 6 && !g_fastArmed);  // GO -> 6 -> picks HOST/GUEST
        g_origCheckBattle = realOrig; g_netMgr = realNm; g_fastLink = realLink;
    }

    // config: defaults written on first launch; old marker files migrated once, then removed
    {
        bool seam, ov;
        CHECK(GetPrivateProfileIntA("Rematch", "Seamless", -1, INI) == 1 && GetPrivateProfileIntA("Overlay", "Enabled", -1, INI) == 1);
        DeleteFileA(INI);
        fclose(fopen("rematch_overlay.off", "w"));  // old install: overlay off, no rematch_inplace.on
        LoadConfig(&seam, &ov);
        CHECK(!seam && !ov && GetFileAttributesA("rematch_overlay.off") == INVALID_FILE_ATTRIBUTES);
        LoadConfig(&seam, &ov);
        CHECK(!seam && !ov);                          // persisted in the ini
        SetInplace(true);
        LoadConfig(&seam, &ov);
        CHECK(seam && !ov);                           // overlay toggle writes the ini
        DeleteFileA(INI);
        g_inplace = false;
    }

    // ping reuse: both network_setup calls hooked; full reset only when not armed or without a full sample set
    CHECK((uint8_t*)g_origRttReset == g_base + 0x3a1eb0 && (uint8_t*)g_origRttStart == g_base + 0x3a2d50);
    CHECK(Rel32(g_base + 0x3f9238 + 1) != g_base + 0x3a1eb0 && Rel32(g_base + 0x3f9b04 + 1) != g_base + 0x3a2d50);  // patched
    {
        static uint8_t rtt[0x400];
        *(uint32_t*)(rtt + 0x150) = 17; *(uint32_t*)(rtt + 0x154) = 34;
        g_reuseRtt = false; CHECK(RttFull(rtt, 1) == 1);                               // normal network_setup
        g_reuseRtt = true;  CHECK(RttFull(rtt, 1) == 0 && g_reusedRttMs == 34);         // in-place: reuse
        CHECK(RttFull(rtt, 0) == 0);                                                    // game already reusing
        *(uint32_t*)(rtt + 0x150) = 16; g_reusedRttMs = UINT32_MAX;
        CHECK(RttFull(rtt, 1) == 1 && g_reusedRttMs == UINT32_MAX);                     // too few samples: measure
        g_reuseRtt = false;
    }

    // opponent member id from both sync-log variants; SteamID lookup anchored in doSend (client is NULL here:
    // the game isn't running, so the lookup must return 0, never call through)
    CHECK(ResolveMemberLookup() && (uint8_t*)g_memberLookup == (uint8_t*)g_image + 0x3537a0 && *g_memberClient == NULL);
    CHECK(OpponentSteamId() == 0);
    GameTrace("SendBattleStartSyncResponsePacket  my_member_id[%d]  sync_packet.nRoomMemberId[%d] sync[%d]\n", 773, 774, 1);
    CHECK(g_oppMember == 774);
    GameTrace("member_id[%d]  sync_packet.nRoomMemberId[%d]\n", 773, 774);
    CHECK(g_oppMember == 773);
    CHECK(OpponentSteamId() == 0);
    printf("peer handshake: ok\n");
    return 0;
}

// Meters after an online character change, run on the game's own code (only the movie call is replaced): Geese ->
// Akuma reproduces the leftover meter, the refresh after the reload removes it; both screen sides, and to no meter.
static bool g_mtShown[3][2]; static uint8_t g_mtMovie[3]; static char g_mtClip[2];
static void MtVisible(uint8_t* movie, char* clip, uint8_t on) { g_mtShown[movie - g_mtMovie][clip - g_mtClip] = on; }
static uint8_t g_mtSetup[0x40]; static uint8_t* MtGetSetup(void*) { return g_mtSetup; }
static int TestMeters() {
    CHECK((uint8_t*)g_refreshMeters == g_base + 0x3fb1a0);
    static uint8_t meter[3][0x200], game[0x480], buf[2][0x100]; static void* vt[3] = {NULL, NULL, (void*)&MtGetSetup}; static void* meterPtr[3];
    const uint32_t slot[3] = {0x34d6778, 0x34d6650, 0x34d6770};             // Akuma, Eliza, Geese
    const int id[3] = {0x20, 0x24, 0x2b}, index[3] = {0x10, 0x10, 0x18}, clip[3] = {0x28, 0x28, 0x30}, step[3] = {0x88, 0x88, 0xa8};
    void **mgr = (void**)(g_base + 0x34ce030), **bufs = (void**)(g_base + 0x34e9970);
    void* old[6] = {*mgr, bufs[0], bufs[1]}; for (int m = 0; m < 3; ++m) old[3 + m] = *(void**)(g_base + slot[m]);
    uint8_t jmp[14] = {0xFF, 0x25}, orig[14]; void* to = (void*)&MtVisible; memcpy(jmp + 6, &to, 8);
    memcpy(orig, g_base + 0x458ad0, 14); WriteCode(g_base + 0x458ad0, jmp, 14);
    *(void**)(game + 0x460) = vt; *mgr = game; bufs[0] = buf[0]; bufs[1] = buf[1];
    *(int*)(g_mtSetup + 0x10) = 4;                                          // online player match
    auto frame = [&] { ((void (*)(void*))(g_base + 0x4c85d0))(meter[0]); ((void (*)(void*))(g_base + 0x4c7400))(meter[2]); };
    auto fighters = [&](int l, int r) { *(int*)(buf[0] + 0xdc) = l; *(int*)(buf[1] + 0xdc) = r; };
    auto shown = [&](int side) { return g_mtShown[0][side] + g_mtShown[1][side] * 2 + g_mtShown[2][side] * 4; };
    bool ok = true, bug = true;
    for (int flip = 0; flip < 2; ++flip) {
        memset(meter, 0, sizeof meter); memset(g_mtShown, 0, sizeof g_mtShown);
        for (int m = 0; m < 3; ++m) for (int s = 0; s < 2; ++s) {
            uint8_t* at = meter[m] + s * step[m];
            *(int*)(at + index[m]) = s ^ flip; *(void**)(at + clip[m]) = &g_mtClip[s];
            *(void**)(meter[m] + 8) = &g_mtMovie[m]; *(void**)(g_base + slot[m]) = meter[m];
        }
        const int me = flip, opp = !flip;                                   // where player buffer 0 / 1 is drawn
        fighters(id[2], 26); g_refreshMeters(); frame(); ok &= shown(me) == 4 && shown(opp) == 0;
        g_refreshMeters(); fighters(id[0], id[1]); frame(); bug &= shown(me) == 5;  // the game alone: both meters
        g_refreshMeters(); frame(); ok &= shown(me) == 1 && shown(opp) == 2;
        g_refreshMeters(); fighters(26, id[2]); g_refreshMeters(); frame(); ok &= shown(me) == 0 && shown(opp) == 4;
    }
    WriteCode(g_base + 0x458ad0, orig, 14);
    *mgr = old[0]; bufs[0] = old[1]; bufs[1] = old[2]; for (int m = 0; m < 3; ++m) *(void**)(g_base + slot[m]) = old[3 + m];
    CHECK(bug); CHECK(ok);
    printf("character meters: ok\n");
    return 0;
}

// Fast connect: accept over P2P, late lobby data, start-sync barrier, peer-sync polling. Peers 1 (room owner) and 2.
static uint8_t g_fcNm[3][0x920], g_fcSelf[0x100], g_fcNet[8]; static uint8_t* g_fcPtr; static uint64_t g_fcOpp;
static int g_fcWaits, g_fcPacketAt, g_fcRoom; static uint32_t g_fcAnswer, g_fcFrame;
static void FcAs(int me) { t_self = me; g_fcPtr = g_fcNm[me]; g_fastOpp = g_fcOpp = 3 - me; }
static int TestFastConnect() {
    CHECK((uint8_t*)g_origSelecting == g_base + 0x37d750 && (uint8_t*)g_isOwner == g_base + 0x37da90 && (uint8_t*)g_origRoomWait == g_base + 0x36fb50);
    CHECK((uint8_t*)g_origStartSync == g_base + 0x371f30 && (uint8_t*)g_origGetSync == g_base + 0x37b780 && (uint8_t*)g_hasPacket == g_base + 0x36aaa0);
    for (uint32_t at : {0x3f9ec7u, 0x3f9ee9u, 0x375b30u, 0x369433u, 0x3f998bu, 0x3f9a08u}) CHECK(*(uint16_t*)Rel32(g_base + at + 1) == 0x25FF);
    auto sel = g_origSelecting, own = g_isOwner; auto room = g_origRoomWait, st = g_origStartSync; auto gs = g_origGetSync; auto hp = g_hasPacket;
    auto wait = g_waitFrames; auto lookup = g_memberLookup; auto client = g_memberClient; auto netMgr = g_netMgr; auto link = g_fastLink; bool inpl = g_inplace;
    LONG opp = g_oppMember; static void* dummy = g_fcSelf;
    g_netMgr = &g_fcPtr; g_fastLink = &g_sim; g_memberClient = &dummy; g_oppMember = 771; g_inplace = true;
    g_memberLookup = [](void*, uint64_t* out, uint64_t) { *out = g_fcOpp; };
    g_origSelecting = [](uint8_t* nm) { return !(nm[0x3b8] == 14 && nm[0x3b9] == 14); };  // the game's check, reduced
    g_isOwner = [](uint8_t* nm) { return nm == g_fcNm[1]; };
    g_origRoomWait = [](uint8_t*) {  // 0x36fb50, reduced: counts going to the battle-start check
        uint8_t* nm = g_fcPtr; auto done = [&](int i) { return nm[i] < 16 && (0xc402 >> nm[i] & 1); };
        if (g_isOwner(nm) && done(0x3b8) && done(0x3b9) && *(int*)(nm + 0x90c) != 1) nm[0x3a5] = 7;
        g_fcRoom += nm[0x3a5] == 7; };
    for (auto& q : g_inbox) q.clear();
    for (auto& n : g_fcNm) { memset(n, 0, sizeof n); n[0x3a5] = 6; n[0x3b8] = n[0x3b9] = 10; *(int*)(n + 0x90c) = 1; }

    // accept: peer 1 presses first and waits; peer 2 presses later; both go on without any lobby update
    int f1 = 0, f2 = 0; bool w1 = true, w2 = true; g_selFrame = 0;
    for (; f1 < 100; ++f1) { FcAs(1); g_selFrame = f1; CHECK(HookSelecting(g_fcPtr)); }      // the opponent hasn't pressed
    for (int t = 0; t < 40 && (w1 || w2); ++t) {
        if (w2) { FcAs(2); g_selFrame = f2; w2 = HookSelecting(g_fcPtr); ++f2; }
        if (w1) { FcAs(1); g_selFrame = f1; w1 = HookSelecting(g_fcPtr); ++f1; }
        if (!w1) SimSend(2, {PEER_MAGIC, PEER_VERSION, PEER_HELLO, 0});                      // the handshake that follows
    }
    CHECK(!w1 && !w2 && f2 <= 21);
    // an ACCEPT queued from an opponent that has since timed out doesn't count; nor does another version or player
    for (auto& q : g_inbox) q.clear();
    for (auto& n : g_fcNm) n[0x3b8] = n[0x3b9] = 10;
    t_self = 1; SimSend(2, {PEER_MAGIC, PEER_VERSION, PEER_ACCEPT, 0});
    FcAs(2); g_selFrame = 0; for (int i = 0; i < 60; ++i) CHECK(HookSelecting(g_fcPtr));
    t_self = 1; SimSend(2, {PEER_MAGIC, PEER_VERSION - 1, PEER_ACCEPT, 0}); t_self = 3; SimSend(2, {PEER_MAGIC, PEER_VERSION, PEER_ACCEPT, 0});
    FcAs(2); for (int i = 0; i < 60; ++i) CHECK(HookSelecting(g_fcPtr));
    g_inplace = false; g_inbox[1].clear(); g_selFrame = 0; CHECK(HookSelecting(g_fcPtr) && g_inbox[1].empty()); g_inplace = true;  // switched off

    // room wait: the other side goes to the start check on its own, once; the owner by the game's rule
    for (auto& n : g_fcNm) { n[0x3b8] = n[0x3b9] = 14; *(int*)(n + 0x90c) = 2; }
    g_fastArmed = false; g_fastStarted = false; g_fcRoom = 0; FcAs(2); HookRoomWait(g_fcSelf); CHECK(g_fcRoom == 0);
    g_fastArmed = true; HookRoomWait(g_fcSelf); CHECK(g_fcRoom == 1);
    FcAs(1); HookRoomWait(g_fcSelf); CHECK(g_fcRoom == 2);
    // started; then late lobby data: the owner's old 7 at peer 2, old member states at the owner. No second start
    g_fastArmed = false; g_fastStarted = true; g_fcRoom = 0;
    for (auto& n : g_fcNm) n[0x3a5] = 6;
    FcAs(2); g_fcPtr[0x3a5] = 7; HookRoomWait(g_fcSelf); CHECK(g_fcRoom == 0 && g_fcPtr[0x3a5] == 6);
    FcAs(1); for (int late : {10, 14}) { g_fcPtr[0x3b8] = 14; g_fcPtr[0x3b9] = late; HookRoomWait(g_fcSelf); CHECK(g_fcRoom == 0 && g_fcPtr[0x3a5] == 6); }
    GameTrace("Called Ready-Fight.\n"); CHECK(!g_fastStarted);

    // start sync: both leave as soon as both are there, whoever comes first; alone: the game's 120 frames
    g_origStartSync = [](uint8_t* s) { g_fcFrame = *(uint32_t*)(s + 0x28); };
    auto step = [](int me, uint32_t frame) { FcAs(me); *(uint32_t*)(g_fcSelf + 0x28) = frame; g_syncArmed = true; HookStartSync(g_fcSelf); return g_fcFrame > 120; };
    for (auto& q : g_inbox) q.clear();
    CHECK(!step(1, 0) && !step(1, 1) && step(2, 0) && !g_syncArmed && step(1, 2));
    for (auto& q : g_inbox) q.clear();
    for (uint32_t i = 0; i <= 120; ++i) CHECK(!step(1, i));
    CHECK(step(1, 121) && !g_syncArmed);
    g_syncArmed = false; g_inbox[2].clear(); *(uint32_t*)(g_fcSelf + 0x28) = 0; HookStartSync(g_fcSelf); CHECK(g_fcFrame == 0 && g_inbox[2].empty());

    // peer sync: the answer is seen the frame it arrives, one frame after "ready"; "not ready" and normal matches keep 30
    g_waitFrames = [](uint64_t, uint64_t n, uint64_t, uint64_t) -> uint64_t { g_fcWaits += (int)n; return 0; };
    g_hasPacket = [](uint8_t*, uint64_t id) { return id == 0x14 && g_fcWaits >= g_fcPacketAt; };
    g_origGetSync = [](uint8_t*) { return g_fcAnswer; };
    *(void**)(g_fcPtr + 0x28) = g_fcNet;
    auto run = [](uint32_t answer, int packetAt) { g_fcAnswer = answer; g_fcPacketAt = packetAt; g_fcWaits = 0; HookGetSync(g_fcPtr); HookSyncWait(0, 30, 0, 0); return g_fcWaits; };
    g_reuseRtt = true;  CHECK(run(~0u, 5) == 5 && run(~0u, 99) == 30 && run(1, 99) == 1 && run(0, 5) == 30);
    g_reuseRtt = false; CHECK(run(~0u, 5) == 30 && run(1, 99) == 30);

    g_origSelecting = sel; g_isOwner = own; g_origRoomWait = room; g_origStartSync = st; g_origGetSync = gs; g_hasPacket = hp; g_waitFrames = wait;
    g_memberLookup = lookup; g_memberClient = client; g_netMgr = netMgr; g_fastLink = link; g_oppMember = opp; g_inplace = inpl;
    for (auto& q : g_inbox) q.clear();
    printf("fast connect: ok\n");
    return 0;
}

// Opponent leaves while Simple Select is open: the panels are destroyed at once, without the game's own exit, and nothing
// is restarted. `at` = frame of the loss, `how` = 0 request_term flag, 1 NetManager destroyed. Runs the real revenge wrapper.
static uint8_t g_self[0x100], g_panel[0xd78], g_slotMem[0xc300], g_tasks[2][0x40], g_nm[0x400];
static uint8_t *g_nmPtr, *g_noBox; static void* g_mgrPtr = g_slotMem;
static int g_frames, g_lossAt, g_lossHow, g_freed, g_restarts, g_nTask;
static int TestSimpleSelectLoss(int at, int how) {
    auto link = g_steamLink; auto lookup = g_memberLookup; auto client = g_memberClient; auto netMgr = g_netMgr;
    auto box = g_msgbox; auto wait = g_waitFrames; auto setup = g_networkSetup, reset = g_retryReset, rev = g_sites[SITE_REVENGE].orig;
    auto slot = g_slot; auto slotMgr = g_slotMgr; auto mk = g_ssMake; auto tk = g_ssTask; auto fr = g_ssFree;
    static void* dummy = g_self;
    memset(g_self, 0, sizeof g_self); memset(g_panel, 0, sizeof g_panel); memset(g_nm, 0, sizeof g_nm);
    g_nmPtr = g_nm; g_frames = g_freed = g_restarts = g_nTask = 0; g_lossAt = at; g_lossHow = how;
    g_netMgr = &g_nmPtr; g_msgbox = &g_noBox; g_memberClient = &dummy; g_slotMgr = &g_mgrPtr;
    g_memberLookup = [](void*, uint64_t* out, uint64_t) { *out = 2; };
    g_steamLink = {[](uint64_t, const PeerMsg&) { return true; },
                   [](PeerMsg* m, uint64_t* from) {  // the opponent's mod answers the handshake, then is silent
                       static int n; if (++n % 2 == 0) return false;
                       *m = {PEER_MAGIC, PEER_VERSION, PEER_HELLO, 0}; *from = 2; return true; }, GameWaitFrame};
    g_waitFrames = [](uint64_t, uint64_t, uint64_t, uint64_t) -> uint64_t {
        if (++g_frames == g_lossAt) { if (g_lossHow) g_nmPtr = NULL; else g_self[0x9a] = 1; }
        if (g_frames > g_lossAt + 5) g_panel[0x5d8] = g_panel[0x670] = 1;  // still open: end it, the checks below fail
        return 0; };
    g_sites[SITE_REVENGE].orig = [](uint64_t, uint64_t, uint64_t, uint64_t) -> uint64_t {
        g_rematchAccepted = g_sessionIdle = g_ssPicked = true; return 0; };
    g_networkSetup = g_retryReset = [](uint64_t, uint64_t, uint64_t, uint64_t) -> uint64_t { ++g_restarts; return 1; };
    g_slot = [](void*, uint64_t) { return g_slotMem; };
    g_ssMake = [](void*) { return g_panel; };
    g_ssTask = [](void*) { return g_tasks[g_nTask++]; };
    g_ssFree = [](void* list, void* obj) { g_freed += list == g_self + 0x50 && obj == g_panel; };
    g_inplace = true;
    uint64_t r = Wrap<SITE_REVENGE>((uint64_t)g_self, 0, 0, 0);
    int frames = g_frames;
    g_steamLink = link; g_memberLookup = lookup; g_memberClient = client; g_netMgr = netMgr; g_msgbox = box; g_waitFrames = wait;
    g_networkSetup = setup; g_retryReset = reset; g_sites[SITE_REVENGE].orig = rev; g_slot = slot; g_slotMgr = slotMgr;
    g_ssMake = mk; g_ssTask = tk; g_ssFree = fr;
    CHECK(g_nTask == 2);  // the panels did open
    CHECK(r == 0 && frames == at && g_freed == 1 && !g_ssObj && g_restarts == 0 && !g_fastArmed);
    return 0;
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    InitializeCriticalSection(&g_logLock);
    DeleteFileA(INI);  // fresh defaults: overlay on (the overlay checks below need it)
    g_image = LoadLibraryExA(argv[1], NULL, DONT_RESOLVE_DLL_REFERENCES);
    CHECK(g_image);
    PatchThread(NULL);
    if (TestPeer()) return 1;  // after PatchThread: needs .text for the signatures

    if (TestFastConnect()) return 1;
    if (TestMeters()) return 1;
    if (!TestModMenu()) return 1;
    CHECK(g_inplaceReady);  // every anchor verified + thunk built
    for (auto& s : g_sites) CHECK(s.orig);
    // every signature lands on the address reverse engineered for this build (exe stamp 0x63eb1c19)
    const uint32_t siteRva[][2] = {{0x3f8353, 0x3f4870}, {0x3f49e1, 0x3f4c40}, {0x3f4ae1, 0x3f8510}, {0x3f4af1, 0x3f3210},
                                   {0x3f4b04, 0x3fb4b0}, {0x3f4b17, 0x3fb4b0}, {0x3f4b27, 0x3fa310}, {0x3f4b37, 0x3fb1e0},
                                   {0x3f4b47, 0x3f9d80}, {0x3f4b57, 0x3fac40}};
    for (int i = 0; i < 10; ++i) CHECK(g_sites[i].at == g_base + siteRva[i][0] && (uint8_t*)g_sites[i].orig == g_base + siteRva[i][1]);
    CHECK(g_ssReady && (uint8_t*)g_ssMake == g_base + 0x3f25b0 && (uint8_t*)g_ssFree == g_base + 0x556440 && (uint8_t*)g_ssTask == g_base + 0x30b560 && (uint8_t*)g_ssTimer == g_base + 0x34d6938 &&
          (uint8_t*)g_isDecide == g_base + 0x2c3ed0 && (uint8_t*)g_rawText == g_base + 0x458250);  // Simple Select
    CHECK((uint8_t*)g_ssOrigSide == g_base + 0x479c10 && (uint8_t*)g_ssOrigApply == g_base + 0x47b070 && (uint8_t*)g_ssOrigMirror == g_base + 0x477090);
    CHECK((uint8_t*)g_slot == g_base + 0x3cda60 && (uint8_t*)g_slotMgr == g_base + 0x34d55a0 && (uint8_t*)g_setSide == g_base + 0x3cd720);
    CHECK((uint8_t*)g_setFighter == g_base + 0x3cd6a0 && (uint8_t*)g_setFighter2 == g_base + 0x3cd6b0 && g_retrySlot2 == g_base + 0x3fa671);
    CHECK((uint8_t*)g_padHeld == g_base + 0x3ed510 && (uint8_t*)g_padPressed == g_base + 0x3ed5f0);
    CHECK((uint8_t*)g_menuAdd == g_base + 0x2a1970 && (uint8_t*)g_menuSel == g_base + 0x2a1890);
    if (TestSimpleSelectLoss(1, 0) || TestSimpleSelectLoss(200, 0) || TestSimpleSelectLoss(50, 1)) return 1;
    // the flags it relies on: the revenge handler's own wait loop checks +0x9a and +0x97 (cmp byte [rbx+..], r12b)
    CHECK(!memcmp(g_base + 0x3f9e30, "\x44\x38\xA3\x9A\x00\x00\x00", 7) && !memcmp(g_base + 0x3f9e39, "\x44\x38\xA3\x97\x00\x00\x00", 7));
    printf("opponent leaves simple select: ok\n");
    CHECK(*((uint8_t*)g_retryReset + 46) == 0 && g_retrySlot2[1] == 2);
    CHECK(g_retrySlot2[-0x10] == 1);  // first slot
    {   // skipped offline-only writes: side, mirror, side flags x2, stage, battle seed
        const uint32_t at[6] = {0x3fa6ad, 0x3fa6bd, 0x3fa6d2, 0x3fa6e9, 0x3fa6fe, 0x3fa725};
        for (int i = 0; i < 6; ++i) CHECK(g_retrySlot2 + KEEP[i].off == g_base + at[i] && !memcmp(g_keepOrig[i], g_base + at[i], KEEP[i].len));
        CHECK(Rel32(g_base + 0x3fa6bd + 1) == g_base + 0x10d05d0 && Rel32(g_base + 0x3fa6fe + 1) == g_base + 0x2c8bd0);
    }  // thunk keeps +0xac = 0 until a Simple Select
    CHECK(g_hudIconIdx == g_base + 0x4c60ee && g_hudIconIdx[4] == 0x70);  // rematch portraits: side index
    CHECK((uint8_t*)g_origAttract == g_base + 0x3e7320 && Rel32(g_base + 0x3e8192 + 1) != g_base + 0x3e7320);  // boot skip
    CHECK((uint8_t*)g_networkSetup == g_base + 0x3f8c60 && (uint8_t*)g_waitFrames == g_base + 0x5463d0);
    CHECK((uint8_t*)g_msgbox == g_base + 0x34d5218 && (uint8_t*)g_msgboxClose == g_base + 0x38cfa0);
    MEMORY_BASIC_INFORMATION mbi;
    CHECK(VirtualQuery(g_slots, &mbi, sizeof mbi) && mbi.Protect == PAGE_EXECUTE_READ);  // never left RWX
    // match_loop call site -> slot -> jmp [rip] -> Wrap<0>
    uint8_t* site = g_sites[0].at;
    uint8_t* slot = site + 5 + *(int32_t*)(site + 1);
    CHECK(slot[0] == 0xFF && slot[1] == 0x25 && *(void**)(slot + 6) == (void*)g_wraps[0]);
    CHECK(*(uint8_t**)((uint8_t*)g_retryReset + 96) == g_base + 0x3fa627);  // thunk written through WriteCode
    CHECK(*(uint8_t**)((uint8_t*)g_retryReset + 28) == g_base + 0x34ce030);
    CHECK(*(uint8_t**)((uint8_t*)g_retryReset + 73) == g_base + 0x26061b0);  // setup object getter (prologue replay)
    // Present call site -> call slot; nop
    site = g_base + 0xb35bdc;  // reference address of the Present signature
    CHECK(site[0] == 0xE8 && site[5] == 0x90);
    slot = site + 5 + *(int32_t*)(site + 1);
    CHECK(*(void**)(slot + 6) == (void*)&HookPresent);

    // Overlay: real window + swap chain, menu open.
    HWND wnd = CreateWindowA("STATIC", "smoke", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, NULL, NULL, NULL, NULL);
    CHECK(wnd);
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = wnd; sd.SampleDesc.Count = 1; sd.Windowed = TRUE;
    IDXGISwapChain* sc; ID3D11Device* dev; ID3D11DeviceContext* ctx;
    CHECK(SUCCEEDED(D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, NULL, &ctx)));
    g_menu = true;
    for (int i = 0; i < 5; ++i) CHECK(SUCCEEDED(HookPresent(sc, 0, 0)));
    CHECK(g_overlayReady);
    CHECK(ImGui::GetDrawData() && ImGui::GetDrawData()->TotalVtxCount > 0);  // menu actually rendered
    printf("PASS\n");
    return 0;
}
