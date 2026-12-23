# Building from source

## Requirements

- Windows 10/11.
- **Visual Studio 2022 Build Tools** (or Visual Studio 2022) with the workload *Desktop development with C++*:
  MSVC x86/x64 toolset and a Windows 10/11 SDK. CMake and Ninja come with it.
- No other dependencies: Dear ImGui, MinHook, nlohmann/json and the menu fonts are included in `third_party/`.

The game is 32-bit, so the DLL must be built for **x86**.

## Build

From PowerShell in the repository folder:

```powershell
.\tools\build.ps1 -Config Release
```

The result is `build\Release\dinput8.dll`. Other options: `-Config RelWithDebInfo` (with a PDB), `-Clean`
(fresh build folder), `-SimulateUnknown` (test build that treats every game build as unknown, output in
`build\Release-unknown\`), `-UpdateTest` (test build whose updater reads its source from `DmCPT_update_test.txt` next to
the exe, output in `build\Release-updtest\`; the normal build only knows this repository).

`.\tools\make_release.ps1` builds and packs a release into `build\dist\`: the zip for players, and `dinput8.dll` +
`dinput8.dll.sha256`, which the updater downloads. **A release needs all three files**: without the last two, the UPDATE!
button does not appear.

Without the script, from an *x86 Native Tools Command Prompt for VS 2022*:

```bat
cmake -S . -B build\Release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build\Release
```

The C runtime is linked statically, so the DLL needs no VC++ redistributable.

## Test without the game

`build\Release\test_host.exe [path\to\dinput8.dll]` opens a small D3D9 window, loads the DLL, checks the
DirectInput forwarding, renders a few frames, does a device reset and saves a screenshot (`test_shot.bmp`).
Results go to `test_result.txt`.

`build\Release\update_test.exe` checks the updater: comparing versions, reading the release list, refusing other
addresses, SHA-256 and replacing a DLL that is loaded. `update_test.exe get <url> <sha256>` does a real download.

## Project structure

| Path | What |
|---|---|
| `src/dllmain.cpp`, `src/proxy.cpp`, `src/dinput8.def` | DLL entry, proxy exports to the real `dinput8.dll`, DirectInput hooks |
| `src/version.*` | game build detection, tool version (`kToolVersion`) |
| `src/d3d9_hook.*`, `src/menu.*`, `src/input.*` | D3D9 hooks, ImGui menu and the key bindings window, keyboard / mouse / gamepad |
| `src/ui.*`, `src/resources.rc` | menu look: palette, fonts embedded in the DLL, list-row widgets, scaling |
| `src/devtools.*` | Dev room save protection, the game's debug menu |
| `src/cutscenes.*`, `src/popups.*` | Skip cutscenes, Skip hints & pop-ups |
| `src/camera.*` | Unlock camera, Freecam |
| `src/timers.*`, `src/speedrun.*` | Runs tab: LiveSplit-rule timers, Speedrun mode, Start / Restart run, PB and sum of best |
| `src/window_mode.*` | Fullscreen / Borderless / Window and the game restart |
| `src/inputdisp.*` | Input display |
| `src/tricktiming.*`, `src/cuesound.*` | Super jump / dash timing (Vergil) and the sounds |
| `src/evadetiming.*` | Demon evade timing |
| `src/trick.*` | test stand for it (only used by test scripts) |
| `src/savestate*` | Save states tab: memory snapshots, slot store (packing), the F5-F9 keys |
| `src/ue3/` | UE3 reflection (GNames, GObjects, layouts), ProcessEvent hook and calls, Dev dumps |
| `src/features.*`, `src/feature_list.cpp`, `src/hotkeys.*` | feature registry, Cheats features, binds and presets |
| `src/nav*`, `src/realcp.*`, `src/cpsets.*` | Practice tab: missions, checkpoints, positions, shared lists |
| `src/enemies.*`, `src/enemy_features.cpp`, `src/damagelog.*` | Enemies tab and the damage log |
| `src/visuals.*`, `src/visual_features.cpp` | Visuals tab |
| `src/unlock.*`, `src/steam_guard.*` | unlocks, save backups, Steam achievements guard |
| `src/savefile.*`, `src/saveslots.*` | save file format, `.dmcpt` packages, Saves tab |
| `src/compat.*` | compatibility report |
| `src/autorun.*` | test scripts (only run when a `DmCPT_autorun.txt` exists next to the exe) |
| `src/config.*` | `DmCPracticeTool.json` |
| `src/updater.*`, `src/update_net.*` | the check for a new version, the UPDATE! button, download and file swap |
| `data/missions.json`, `data/razium.png` | built-in checkpoint catalog and a picture for the About section (embedded into the DLL) |
| `tests/` | offline test host, save format test, save state store test, FLS layout test, updater test |
| `third_party/` | Dear ImGui 1.91.8, MinHook 1.3.4, nlohmann/json 3.11.3 (see `VERSIONS.txt`); fonts JetBrains Mono and Barlow Condensed (SIL OFL 1.1, `fonts/OFL_*.txt`) |

## Adding a game build

1. Run the tool on that build and create the compatibility report (Settings).
2. If the signatures and the UE3 layout were found, add the build's `TimeDateStamp` and `SizeOfImage` to
   `kBuilds` in `src/version.cpp` and test every tab.
3. If a signature is missing, find the code again for that build and add a second pattern.
