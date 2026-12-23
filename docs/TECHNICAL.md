# How DmC Practice Tool works

Technical notes for people who want to understand, check or extend the tool. Player documentation is in the
[README](../README.md).

## Overview

The game (`DMC-DevilMayCry.exe`, 32-bit, Unreal Engine 3) imports `DirectInput8Create` from `dinput8.dll`. There
is no `dinput8.dll` in the game folder, so Windows first looks next to the exe: the tool is a **proxy
`dinput8.dll`**. It forwards every DirectInput export to the real `System32\dinput8.dll` and starts its own code in
a background thread (nothing heavy runs under the loader lock).

Everything happens inside the game process. No files of the game are modified; the tool only writes its own files
next to the exe (see "Files" below).

## Startup

1. **Game build detection** (`src/version.cpp`) — reads the PE header of the main module: `TimeDateStamp` and
   `SizeOfImage` are compared with a table of known builds. No hashing at startup. Since v0.11 an unknown build
   locks nothing: the menu shows a yellow warning, and Unlock / Import ask for confirmation with a note.
2. **Hooks** — Win32 (`WndProc`, cursor), DirectInput (`GetDeviceState`/`GetDeviceData`, muted while the menu is
   open), XInput, and Direct3D 9.
3. **UE3 reflection** initialises in the background as soon as the game has loaded its names and objects.
4. **Steam achievements guard** — hooks a few `ISteamUserStats` methods so achievements and Steam stats are
   blocked after the first cheat (and while an unlock runs).

## Updates

`src/updater.cpp` and `src/update_net.cpp`. Once per game start a background thread sends one HTTPS request (WinHTTP) to
`api.github.com/repos/billymooreq/DmC-DevilMayCry-Practice-tool/releases/latest` and compares the tag with `kToolVersion`.
No answer within a few seconds, an error or GitHub's rate limit: nothing happens, one line in the log. The request
carries nothing but the tool's name and version (User-Agent). **Settings → Check for updates** (`check_updates`) turns it
off.

UPDATE! downloads the release files `dinput8.dll` and `dinput8.dll.sha256`. Only addresses of this repository's
releases are accepted, only over HTTPS, and a redirect may only end on GitHub's own hosts. The SHA-256 of the file must
match the published one (and the one GitHub's release list gives, if it does). The hash protects against broken
downloads; that the file is the author's rests on HTTPS and the GitHub account.

Windows does not let anybody overwrite a DLL that is in use, but it can be renamed: the new file is written as
`dinput8.new` and read back, `dinput8.dll` becomes `dinput8.old`, `dinput8.new` becomes `dinput8.dll`. If a step fails, the
old file goes back. The next start of the game deletes `dinput8.old`.

## Direct3D 9 and the menu

`src/d3d9_hook.cpp` creates a dummy D3D9 device to read the device vtable, then hooks `Present`, `Reset` and a few
state functions. The menu ([Dear ImGui](https://github.com/ocornut/imgui), win32 + dx9 backends) is drawn from
the **vtable slot of `Present`**, which runs before inline detours of capture software — this keeps the menu and
the "Practice Tool Active" label visible in OBS game capture. Other modes (`present`, `endscene`) can be chosen in
the config (`hooks.render`).

The game's DirectX 11 renderer is not supported (D3D9 is the game's default).

## UE3 reflection

`src/ue3/ue3.cpp` finds the engine globals and learns the object layouts **on live data**, so offsets are not
hardcoded per build:

- **GNames** (`TArray<FNameEntry*>`) and **GObjects** (`TArray<UObject*>`) are found by byte signatures of code
  that references them. If the signatures don't match (another build), a full scan of the writable sections looks
  for arrays whose contents look like names / objects.
- Field offsets of `UObject`, `UField`, `UStruct`, `UProperty`, `UFunction`, `UClass` are discovered with known
  objects (`Core.Object.Vector` with X/Y/Z, `Engine.Actor.Location`, functions whose friendly name equals their
  name, and so on).
- With that, the tool finds classes, properties and functions by name (`FindObject`, property offsets by name).

## Calling the game: ProcessEvent

`UObject::ProcessEvent` (found by signature) is hooked. The hook does three things:

- **Game-thread task queue.** Calling UnrealScript functions is only safe on the game thread. Tool code posts
  tasks; the outermost `ProcessEvent` call on the game thread runs them (`engine::Post`, `engine::OnGame`).
- **Per-frame callback.** The render thread counts frames in `Present`; the first top-level `ProcessEvent` after
  a new frame runs the features once per frame on the game thread.
- **Observers** of every call before and after the original (cheap pointer compares): used for damage, hitboxes,
  boss health bars.

## Damage

Every hit goes through the event `NTCombat_Nucleus.ContactInternal(Contact)` (`DVCombat_Nucleus` for Dante and the
enemies). The victim is the nucleus' `Owner`, the attacker is `Contact.OriginatorActor`. Damage multipliers and
one-hit kills change `Contact.DamageAmount` before the game processes the hit; the damage log reads the victim's
health right after the call returns.

## Features

- A **feature registry** (`src/features.cpp`): every feature has an id, a group, parameters (slider / toggle /
  choice), optional bind. A feature is on when it is on in the menu **or** in an active preset; it is applied
  once per frame and undone when turned off, when the map changes or when Dante is replaced.
- Examples: Infinite HP = `bGodMode` on the controller + health refill; speeds = `WorldInfo.TimeDilation` /
  `CustomTimeDilation` multiplied on top of the game's own value (hit-stops keep working); noclip = physics off +
  `ForcedSetLocation` + the game's own movement-denial tokens.
- Navigation (`src/nav.cpp`) uses the game's checkpoint system: `NTCheckpoint.SetCheckpointName` + reopening the
  map, so the level puts Dante at the checkpoint and runs its scripts. "Created" checkpoints are copies of the
  game's own checkpoint file, loaded back through the slot. The built-in catalog is `data/missions.json`
  (embedded as a resource; `DmCPT_missions.json` next to the exe overrides it).
- Visuals (`src/visuals.cpp`): body shapes from the skeletal mesh physics asset, attack zones from the active
  strike processes, Kismet touch triggers classified by walking their script links, blocking volumes. Lines can be
  hidden behind the level geometry using the scene depth buffer (drawn from the `Clear` hook just before the game
  clears it). Explosions and damage zones are drawn from the game's own explosion / radial damager parameters,
  level hazards from pain volumes. Loading zones are the level's `LevelStreamingVolume`s (labelled with the
  streaming levels they keep loaded) plus Kismet triggers that lead to a level streaming action. The engine
  streams levels by the player pawn's position, not by the camera.
- Freecam (`src/camera.cpp`): the view of the player controller (`GetPlayerViewPoint`) is replaced by our own camera
  and the game's keyboard / mouse input is muted while flying. Freecam (triggers) and the R / F keys move the
  (hidden or visible) pawn with physics off; when let go, it is held in place until the game moves it.
- Input display (`src/inputdisp.cpp`) reads the player's `DVInput` once per frame: the buttons the game uses this
  frame (`m_VirtualButtonsHeld`, one bit per `ENTButton`; two-button combos already merged by the game, e.g. Devil
  Trigger) and the left stick (`m_vLeftStick_Raw`; W/A/S/D go there too). Actions come from the game's own
  `DVButtonMap`, key and pad names from its `DMCKbdInputConfig.ini` / `DMCGamepadInputConfig.ini`. Button numbers
  differ between v1.3 and v1.0, so they are taken by name from the game's `ENTButton` enum. Frames are counted in
  game time without the world's slow-downs (hit stops), times Game speed; nothing counts while the game is paused.
- Super jump / dash timing (`src/tricktiming.cpp`), Vergil's super jump and super dash (the same with a direction held): releasing the shot starts the hover action; 0.233 s and 0.65 s later the
  game takes the pawn's current velocity as a new jump. Trick Up moves the pawn 500 units up in one step 0.2 s after
  the press, so if one of those two moments is the very next step, the huge velocity of that step becomes a jump. The
  windows are one step long at any FPS. The bar runs by the clock and stops at the key / button press itself (read
  every 1 ms). "Green always counts": 0.2 s and 0.65 s are whole numbers of frames at 60 and 120 FPS, so tiny jitter
  moves the window by a frame; the tool sets the `LiveExecuteTime` of the teleport and of the first window in the
  pawn's `m_Timeline.m_ScheduledItems`, and ends the hover action (`EndAction`) right after the teleport for the second
  one. Things move by 1-3 frames; the FPS is not changed. The sounds (`src/cuesound.cpp`) are played through WASAPI.
  The result comes from the frame in which the game took the press, not from the bar. The delay from the button to that
  frame is measured on every try (median of the last ones), and the bar and the sounds run ahead by it. Every try, a miss
  too, also tells where the window was against the bar: the mean of the last 30 is where the green stands in the next try
  (from the 4th one, at most 6 frames away). Both are kept in `DmCPracticeTool.json`.
- Demon evade timing (`src/evadetiming.cpp`): a Demon Evade counts when an attack touches the place the player left within
  0.18 s of the evade. The time of the next hit comes from the enemy's action schedule, for Mundus from measured times, for
  projectiles from how fast they come closer. The result comes from the contacts in the game, not from the countdown.
- Skip cutscenes calls the game's own cutscene cancel (the same path as its Skip button) while a cutscene plays.
  Skip hints & pop-ups presses the game's own OK callback of the item screen and hides tutorial hints.
- Timers (`src/timers.cpp`) sample the same two values the community LiveSplit autosplitter reads — the loading flag
  of the game's system UI and the map name (`DVGameEngine.TransitionDescription`) — every 1 ms, and apply the
  autosplitter's start / split / reset rules. The loading flag is found through the signature of the game function
  that reads it, so it works on v1.3 and v1.0. The run ends at Vergil's death (`DVPawn_Vergil.SetDead` in
  Mission 20).
- Save states (`src/savestate*.cpp`): a slot is a copy of the game's own memory (the exe's writable data and
  allocations, the CRT and physics heaps), taken at the start of `FEngineLoop::Tick` while every game thread is
  stopped at its usual wait. Everything a slot points to is kept alive while the slot exists: freed address ranges
  stay reserved (VirtualFree and the heaps' own NtFreeVirtualMemory), D3D9 resources keep a reference, game files,
  Bink videos, kernel objects and the game's ended threads (parked) stay open. A load writes back only the pages
  that changed (hash per page, 9 threads), puts the threads back into their waits and restarts the rendering thread
  if the game replaced it. Slots are packed in the background (zero pages dropped, pages shared between slots,
  XPRESS per page). Hooks are installed in `DllMain` only when save states are enabled.
- The "Practice Tool Active" label can be limited to loading screens: the loading flag above (1 = loading screen)
  or the game's in-game UI showing `DVGFxContainer_MissionRankScreen` / `DVGFxContainer_MissionStartScreen`.
- Window mode (`src/window_mode.cpp`): in `DllMain`, before the game creates its window, a few imports of the exe are
  redirected (`Direct3DCreate9`, `ChangeDisplaySettingsW`, `SetWindowPos`, `SetWindowLongW`, `ShowWindow`) so the
  device is created windowed. Picking a mode restarts the game through a hidden helper process.

## Unlocks

`src/unlock.cpp` works on the live profile object (`DVGamerProfile`), mostly through the game's own functions
(`UnlockAllMissions`, `UnlockAllSecretMissions`, `UnlockUpgrade`, stat counters…), then saves with the game's own
`NTGamerProfile.SaveProfile`. The game's anti-cheat function `NTWorldInfo.NTStripUnlockingHacks` is disabled only
for the duration of the unlock. Before any change the save files are copied to `DmCPT_backups\`. Counters are only
raised, never lowered; ranks and scores are not touched (except by the separate "Set all ranks SSS").

## Save files and the `.dmcpt` package

DmC keeps three files per slot in Steam Cloud (`DMC5_SAVE_<nn>_PROFILE`, `_INFO`, `_CHECKPNT`). They are encrypted
with Blowfish-ECB. After decryption: `u32 1 | SHA1(payload) | u32 size | u32 Steam account id | u32 0x01100001 |
payload`. The account id binds a save to a Steam account.

A **`.dmcpt`** file is a zip (stored, no compression) with:

- `PROFILE`, `INFO`, `CHECKPNT` — decrypted, with the Steam account id set to 0 (so anyone can import it);
- `manifest.json` — `format: "dmcpt"`, `format_version`, `name`, `notes`, `tool_version`, `game_version`,
  `exported_at`, `source_slot`, per-file `size` + `sha256`, and a `summary` (mission, difficulty, checkpoint,
  progress) for the menu.

Import encrypts the files again with the importing player's account id and writes them through Steam's remote
storage API, so Steam Cloud stays consistent.

## The `.dmcptset` checkpoint set

A zip with `manifest.json` (`format: "dmcpt-checkpoint-set"`, `version`, `name`, `created`, `tool_version`,
`game_version`), `missions.json` (the checkpoint list in the same format as `data/missions.json`) and
`checkpoints/<map>/<name>.chk` (created checkpoints).

## Unknown game builds and the compatibility report

On an unknown build everything works (with a yellow warning in the menu header), and the Dev tab is shown. Settings
→ **Create report** writes `DmCPT_compat_report.txt` (read-only, no personal data): exe size, SHA-256,
FileVersion, TimeDateStamp, SizeOfImage, sections; every signature with its number of matches (counted in the exe
file on disk); whether GNames/GObjects and the layout were found; and the classes / functions the features use.
That is what's needed to add a build to the table in `src/version.cpp`.

## Supported game builds

| Shown as | Internal name | TimeDateStamp | SizeOfImage | FileVersion | Status |
|---|---|---|---|---|---|
| v1.3 | `latest_2025` | `0x682EAB06` | `0x02DA8000` | 1.0.8916.1 | supported (current Steam build, 2025 patch) |
| v1.0 | `release_2013` | `0x50C2491C` | `0x02D93000` | — (no version resource) | supported (January 2013 release, exe built 2012-12-07) |

| Shown as | exe size | SHA-256 |
|---|---|---|
| v1.3 | 45 903 440 | `C36516FDFC927A062DE6676745D6419DEFD20F0E1453D30512C944A62ED5B409` |
| v1.0 | 45 808 128 | `02F12DDB71FFCA869A4EE4603CD9EBA887A14A06BF9FFF69D9A48418B36156F6` |

### What differs between v1.0 and v1.3 (and how the tool handles it)

- **Addresses:** GNames RVA `0x26F7BA8` / `0x270AC38`, GObjects `0x26F7BD8` / `0x270AC68`, ProcessEvent
  `0x7B010` / `0x7B7B0` (v1.0 / v1.3). The tool never hardcodes them: the same three byte signatures are unique
  in both exes.
- **UE3 object layout** (UObject, UField, UStruct, UProperty, UFunction incl. `Func` +0xA8, UClass CDO) is
  identical; it is calibrated at start anyway.
- **Class layout:** 2847 of 2879 dumped `DV*`/`NT*`/engine classes are identical. `PlayerController` and its
  subclasses are 0x10 bytes smaller in v1.0 (e.g. `DVPlayerController_Player.m_UnlockAllUpgrades` is +0x7FC
  instead of +0x80C), `NTInput` 4 bytes smaller. All fields are looked up by name through reflection, so
  nothing changes for the tool. `DVGamerProfile` and the save classes are identical.
- **UnrealScript:** the functions the tool calls or relies on (`UnlockAllMissions`, `UnlockAllSecretMissions`,
  `UnlockForQA`, `UpdateAchievement`, `SaveProfile`, `SaveUpgrades`, `DVGameInfo.UnlockUpgrade`,
  `NTStripUnlockingHacks`, `LoadSaveSlot`, `EnumerateContent`, exec cheats) have identical bytecode
  (object/name operands compared by name). Differences are in menus, leaderboards, shop and the save slot
  screen.
- **Steam:** both versions ship the same `steam_api.dll` (same interfaces); the save key is the same.
- **Saves:** same Steam App ID 220440, same folder, same PROFILE format (profile data version 34). The INFO
  file (save slot screen text; three tables of ints / floats / strings keyed by a name hash, written through
  `DVSaveManager.SaveSlot_Write*`) differs: v1.3 writes and shows 9 ints (version, play time, highest mission and
  difficulty, date); v1.0's `DVGamerProfile.WriteSaveSlotMetadata` writes and shows only 3 English strings
  ("Time played : 01:02:03", "Highest mission unlocked : Mission 20 (DMD)", "Last played: 06:37 - 28/10/2026",
  keys `TimePlayed` / `HighestMission` / `LastPlayed`) and keeps the ints an earlier v1.3 save left in the file.
  So a slot written by v1.3 is "NEW SAVE" in v1.0, and a slot last saved by v1.0 shows stale ints in v1.3; both
  load fine. On **Import** the tool rebuilds INFO (both the ints and the strings) when the package comes from the
  other version or the running version can't show its INFO; such an INFO is shown correctly by both versions.

## Files the tool writes (in `Binaries\Win32`)

| File / folder | What |
|---|---|
| `DmCPracticeTool.json` | settings, binds, presets, window position |
| `DmCPracticeTool.log` | log of the last game start |
| `DmCPT_missions.json` | your edited checkpoint list (only if you edit it) |
| `DmCPT_checkpoints\` | created checkpoints |
| `DmCPT_sets\` | checkpoint lists to share |
| `DmCPT_saves\import\`, `DmCPT_saves\export\` | save packages |
| `DmCPT_backups\` | save backups before Unlock / Import |
| `DmCPT_logs\` | damage log CSV files |
| `DmCPT_dumps\` | Dev tab dumps |
| `DmCPT_compat_report.txt` | compatibility report |
