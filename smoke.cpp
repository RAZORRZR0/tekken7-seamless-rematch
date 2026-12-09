// Smoke test: runs the real patcher against a mapped TekkenGame-Win64-Shipping.exe (code is patched, never run),
// then draws the overlay menu through a real D3D11 swap chain.
//   build.bat smoke "<path>\TekkenGame-Win64-Shipping.exe"   (prints PASS, exit 0; details in obj\rematch_mod.log)
#include <windows.h>
static HMODULE g_image;
#define GetModuleHandleA(x) g_image  // PatchThread's "main module" = the mapped game exe
#include "dinput8.cpp"
#undef GetModuleHandleA

#define CHECK(c) do { if (!(c)) { printf("FAIL: %s\n", #c); return 1; } } while (0)

int main(int argc, char** argv) {
    CHECK(argc == 2);
    InitializeCriticalSection(&g_logLock);
    g_image = LoadLibraryExA(argv[1], NULL, DONT_RESOLVE_DLL_REFERENCES);
    CHECK(g_image);
    PatchThread(NULL);

    CHECK(g_inplaceReady);  // every anchor verified + thunk built
    for (auto& s : g_sites) CHECK(s.orig);
    MEMORY_BASIC_INFORMATION mbi;
    CHECK(VirtualQuery(g_slots, &mbi, sizeof mbi) && mbi.Protect == PAGE_EXECUTE_READ);  // never left RWX
    // match_loop call site -> slot -> jmp [rip] -> Wrap<0>
    uint8_t* site = g_base + g_sites[0].rva;
    uint8_t* slot = site + 5 + *(int32_t*)(site + 1);
    CHECK(slot[0] == 0xFF && slot[1] == 0x25 && *(void**)(slot + 6) == (void*)g_wraps[0]);
    CHECK(*(uint8_t**)((uint8_t*)g_retryReset + 59) == g_base + RVA_RETRY_RESET);  // thunk written through WriteCode
    // Present call site -> call slot; nop
    site = g_base + 0xb35bdc;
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
