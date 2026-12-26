# Tekken 7 Seamless Online Rematch

An ASI mod (`t7rematch.asi`) for **TEKKEN 7** (Steam, PC) that restarts an online player match **in place** after both players accept a rematch, the same way offline VS does. No stage or character unload/reload, no trip back through the lobby.

Includes a small in-game overlay (Dear ImGui) with an on/off switch, toggled with **F7**.

> **Both players need the mod for the fast rematch.** After a mutual accept the two mods check for each other over the existing Steam P2P connection; if the opponent has no mod (or another mod version), the game's normal rematch runs. No need to switch anything off.

## Compatibility

| | |
|---|---|
| Game | `TekkenGame-Win64-Shipping.exe`, Unreal Engine 4.13.2, Steam x64 |
| Exe build | No version pin. Every game address is found by a unique byte signature. Tested on the final Steam build (TimeDateStamp `0x63eb1c19`) |
| Other builds | Each feature whose signatures don't match (exactly once) stays off and logs why; the game then behaves normally for that part |

## Install

1. Download the zip from the [latest release](../../releases/latest). It has `t7rematch.asi` and `dinput8.dll`, which is [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader) (x64).
2. Copy both files to `TekkenGame\Binaries\Win64\` next to `TekkenGame-Win64-Shipping.exe`. Up to 1.1.0 the mod itself was `dinput8.dll`: replace it.
3. Launch the game. Press **F7** in game to open the menu.

Uninstall: delete `t7rematch.asi` (and `dinput8.dll` if no other `.asi` needs it). The game itself is never modified on disk.

Files the mod creates next to the exe:

| File | Purpose |
|---|---|
| `rematch_mod.ini` | Settings, written with defaults on first launch (see below) |
| `rematch_mod.log` | Status and error log |

**Mods page.** Main Menu > Options > Mods has an on/off row for each feature: Seamless Rematch, Simple Select on
Rematch, Skip Boot Screens and F7 Overlay. Left, right or confirm switches a row, and it is saved to the ini file at once. Skip Boot
Screens applies from the next start, and so does F7 Overlay if it was off when the game started. If a game build isn't
recognized, the page is left out and the ini file still works.

`rematch_mod.ini`:

```ini
[Rematch]
Seamless=1   ; 1 = fast in-place rematch when the opponent also runs the mod (the F7 overlay switch writes this)
SimpleSelect=1 ; 1 = "Simple Select" in the online rematch dialog (needs Seamless=1 and the mod on both sides)
[Overlay]
Enabled=1    ; 0 = no overlay at all; the rematch follows Seamless
[Boot]
SkipToMenu=1 ; 1 = skip the logos, opening movie and "press any button" title; boot lands on the main menu
```

**Simple Select after an online match.** The rematch dialog gets the game's own "Simple Select" entry (as in offline
VS). If either player picks it, both screens open the Simple Select panels over the live stage once the rematch is
agreed: you drive your panel, the opponent's panel mirrors theirs. When both confirm, the picks are exchanged and both
fighters reload in place with the stage kept; a cancel from either side keeps the same characters. If the opponent
switches to a different customized outfit there, you see the one they started the match with.

Upgrading from 1.0.x: an old `rematch_inplace.on` / `rematch_overlay.off` is converted into the ini once and deleted.

No runtime dependencies beyond Windows itself (static MSVC runtime; needs `d3d11.dll` and `D3DCOMPILER_47.dll`, which ship with Windows 10/11).

## How it works (short)

On mutual accept, the game's online post-match handler (`playermatch_revenge`) normally returns 0 and tears the battle down. The mod, like Tekken 8's rematch:

1. Sends each player's "accept" to the other over a private Steam P2P channel, so neither waits the 6-7 s it takes both to pass through the Steam lobby (still the fallback).
2. Checks that the opponent runs the mod too: a HELLO on a private Steam P2P channel over the existing connection (10 s timeout, then the normal rematch).
3. Shortcuts the session handshake: instead of a fixed 3 s delay and two Steam lobby-data round trips, the session owner's "ready" goes to the other side as a P2P message. The game's own code then reconnects the battle, and its fixed 2 s sync pause ends as soon as both sides report they are connected.
4. Calls the game's own `network_setup`, reusing the ping measured in the previous match (the game's own "keep samples" path) instead of re-measuring for ~6 s, and checking for the opponent's "ready" every frame instead of every half second.
5. Jumps into the offline "retry" reset block (stage reload included, so broken floors/walls are restored).
6. Dismisses the leftover "Connecting..." message box.

Accept to "Ready, Fight" went from about 25 s without the mod to about 11 s in 1.1.0. In 1.2.0 the two plain online rematches timed so far took 4.5 s and 6.4 s. Watching the character intros adds to that.

The in-game overlay draws from a 6-byte patch at the engine's `FD3D11Viewport::Present` call site. It does not touch DXGI vtables, so it coexists with the Steam overlay.

Full reverse-engineering notes, addresses and the crash post-mortems are in [REMATCH_RESEARCH.md](REMATCH_RESEARCH.md).

## Known limitations

- Remaining rematch time is mostly the stage reload, kept on purpose.
- Only the final Steam build has been tested; other builds rely on the signatures (see Compatibility).
- The latest overlay hook (engine call-site patch) was verified with synthetic tests against the Steam overlay DLL, not yet across many real online sessions. Please report problems with `rematch_mod.log` attached.

## Project structure

```
tekken7-seamless-rematch/
├── rematch.cpp             # t7rematch.asi: the whole rematch mod: patcher, rematch thunk, overlay
├── imgui_user_config.h     # routes ImGui asserts to the log; disables unused ImGui features
├── rematch.rc              # version info resource
├── smoke.cpp               # smoke test against the real game exe
├── modmenu.h               # Main Menu > Options > Mods, the in-game Mods page
├── CONTRIBUTING.md         # rules for changes (signatures only, no hardcoded addresses)
├── build.bat               # MSVC build (release / research / smoke)
├── tools/siggen.py         # byte-signature generator (capstone)
├── REMATCH_RESEARCH.md     # reverse-engineering notes, addresses, crash post-mortems
├── LICENSE                 # MIT (this project)
├── README.md
└── imgui/                  # vendored Dear ImGui v1.92.9b + DX11/Win32 backends (MIT, own LICENSE.txt)
```

`t7rematch.asi` is built into the repo root (git-ignored).

Installed layout (game folder):

```
TekkenGame/Binaries/Win64/
├── TekkenGame-Win64-Shipping.exe
├── dinput8.dll             # Ultimate ASI Loader, loads the .asi files
├── t7rematch.asi           # this mod
├── rematch_mod.ini         # settings, created by the mod
└── rematch_mod.log         # created by the mod
```

## Build

Requires Visual Studio 2022 Build Tools (C++ workload). Intermediate files go to `obj\`.

```
build.bat                     :: release build -> t7rematch.asi
build.bat research            :: adds full game-trace logging and UE ProcessEvent probe
build.bat smoke "<game>\TekkenGame-Win64-Shipping.exe"   :: smoke test, prints PASS
```

The smoke test patches a mapped copy of the game exe (never runs it), checks that every signature resolves to its known address, simulates the P2P handshake and the fast battle start between two peers, checks ping reuse and the ini, then draws the overlay menu through a real D3D11 swap chain.

**Antivirus.** v1.0.0 was built with MinGW and Windows Defender flagged it as `Trojan:Win32/Wacatac.B!ml`, a machine-learning false positive. The static winpthread runtime added `OpenProcess`/`Get/SetThreadContext`/`SuspendThread` imports that the mod never calls, and static MinGW DLLs score badly in general. v1.0.1 is built with MSVC, has no such imports (the release build fails if they come back) and carries version info. Microsoft Defender and Symantec report it clean. A few heuristic engines (ESET, Cynet, Bkav) may still flag it. The full source is here to build and check yourself.

## Credits

- **[Dear ImGui](https://github.com/ocornut/imgui)** by Omar Cornut and contributors, v1.92.9b, MIT license (`imgui/LICENSE.txt`).
- **TEKKEN 7** is a trademark and product of Bandai Namco Entertainment. This project is unofficial, unaffiliated, and contains no game code or assets.
- **[Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader)** by ThirteenAG, MIT license, included in the release as `dinput8.dll`.
- Mod and reverse engineering: RAZORRZR0.

## Disclaimer

Use at your own risk, in unranked/private matches with a friend who also runs the mod. Modifying game memory can be against the game's terms of service and may be flagged by anti-cheat; the author is not responsible for bans or any other consequences.

## License

MIT for this project's own code (see `LICENSE`). Dear ImGui is MIT (see `imgui/LICENSE.txt`).
