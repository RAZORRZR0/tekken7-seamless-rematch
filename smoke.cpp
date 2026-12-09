// Smoke test: runs the real patcher against a mapped TekkenGame-Win64-Shipping.exe (code is patched, never run),
// then draws the overlay menu through a real D3D11 swap chain.
//   build.bat smoke "<path>\TekkenGame-Win64-Shipping.exe"   (prints PASS, exit 0; details in obj\rematch_mod.log)
#include <windows.h>
static HMODULE g_image;
#define GetModuleHandleA(x) g_image  // PatchThread's "main module" = the mapped game exe
#include "dinput8.cpp"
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

int main(int argc, char** argv) {
    CHECK(argc == 2);
    InitializeCriticalSection(&g_logLock);
    DeleteFileA(INI);  // fresh defaults: overlay on (the overlay checks below need it)
    g_image = LoadLibraryExA(argv[1], NULL, DONT_RESOLVE_DLL_REFERENCES);
    CHECK(g_image);
    PatchThread(NULL);
    if (TestPeer()) return 1;  // after PatchThread: needs .text for the signatures

    CHECK(g_inplaceReady);  // every anchor verified + thunk built
    for (auto& s : g_sites) CHECK(s.orig);
    // every signature lands on the address reverse engineered for this build (exe stamp 0x63eb1c19)
    const uint32_t siteRva[][2] = {{0x3f8353, 0x3f4870}, {0x3f49e1, 0x3f4c40}, {0x3f4ae1, 0x3f8510}, {0x3f4af1, 0x3f3210},
                                   {0x3f4b04, 0x3fb4b0}, {0x3f4b17, 0x3fb4b0}, {0x3f4b27, 0x3fa310}, {0x3f4b37, 0x3fb1e0},
                                   {0x3f4b47, 0x3f9d80}, {0x3f4b57, 0x3fac40}};
    for (int i = 0; i < 10; ++i) CHECK(g_sites[i].at == g_base + siteRva[i][0] && (uint8_t*)g_sites[i].orig == g_base + siteRva[i][1]);
    CHECK((uint8_t*)g_networkSetup == g_base + 0x3f8c60 && (uint8_t*)g_waitFrames == g_base + 0x5463d0);
    CHECK((uint8_t*)g_msgbox == g_base + 0x34d5218 && (uint8_t*)g_msgboxClose == g_base + 0x38cfa0);
    MEMORY_BASIC_INFORMATION mbi;
    CHECK(VirtualQuery(g_slots, &mbi, sizeof mbi) && mbi.Protect == PAGE_EXECUTE_READ);  // never left RWX
    // match_loop call site -> slot -> jmp [rip] -> Wrap<0>
    uint8_t* site = g_sites[0].at;
    uint8_t* slot = site + 5 + *(int32_t*)(site + 1);
    CHECK(slot[0] == 0xFF && slot[1] == 0x25 && *(void**)(slot + 6) == (void*)g_wraps[0]);
    CHECK(*(uint8_t**)((uint8_t*)g_retryReset + 59) == g_base + 0x3fa627);  // thunk written through WriteCode
    CHECK(*(uint8_t**)((uint8_t*)g_retryReset + 28) == g_base + 0x34ce030);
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
