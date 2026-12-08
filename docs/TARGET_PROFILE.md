# TARGET_PROFILE — Splinter Cell: Chaos Theory VR

Every entry is marked **confirmed** (verified on this PC or by the user) or **assumed** (not yet verified).

## User and setup (from the setup wizard, 2026-10-26)

| Item | Value | Status |
|---|---|---|
| Game | Tom Clancy's Splinter Cell: Chaos Theory, Ubisoft Connect version | confirmed (user) |
| Exact game version | _TBD: prerequisites step_ | — |
| Other mods | None now. An earlier-attempt prototype, "SCCT-VR 0.1" (d3d9 proxy + OpenVR virtual screen, no source), was found in `System` on 2026-10-26. It was backed up to `archive/scctvr-0.1/` (hashes verified) and removed with the user's OK. See D-001 | confirmed |
| Install path | `C:\Program Files (x86)\Ubisoft\Ubisoft Game Launcher\games\Splinter Cell Chaos Theory` (Ubisoft Connect install id 95, 4.67 GB, exe `System\splintercell3.exe`) | confirmed (detected) |
| Headset | Steam Frame with Steam Frame controllers | confirmed (user) |
| Connection | Steam Link → SteamVR runtime. Detect and log the active OpenXR runtime at startup anyway | confirmed (user) |
| OS | Windows 11 Home 10.0.26200 | confirmed (detected) |
| GPU | RTX 4070 Ti Super | confirmed (user) |
| CPU / RAM | AMD Ryzen 7 7800X3D (8C/16T), 31 GB RAM. NVIDIA driver 32.0.16.1088 | confirmed (detected) |
| Active OpenXR runtime | **Virtual Desktop** (`virtualdesktop-openxr.json` 64-bit, `virtualdesktop-openxr-32.json` 32-bit), **not SteamVR**. Also installed: SteamVR (`steamxr_win64.json` + `steamxr_win32.json`) and Meta/Oculus runtimes (64+32). The mod must log the runtime it actually reaches | confirmed (detected) |
| 32-bit OpenXR | SteamVR's 32-bit runtime works in-process (see Engine and hooks). The fear-vr 64-bit bridge is not needed | confirmed |
| Saves/profiles | `C:\ProgramData\Ubisoft\Tom Clancy's Splinter Cell Chaos Theory` (4 files, 24 KB) | confirmed (detected) |
| Backups | Clean game v1.05 → `D:\SCCT-VR-backup\game-v1.05-clean-2026-10-26` (961 files, 4.67 GB, exe SHA-256 `78898D39…7B5905` matches). Saves → `backup\saves-2026-10-26` (git-ignored) | confirmed |
| Exe SHA-256 | `78898D3946381360BB0E14DC672E24F371624998C5E59E853CF44499AA7B5905`: hooks are built against this exact file | confirmed |
| Build toolchain | VS 2022 Build Tools (`C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools`), MSVC 19.44.35229 x86, CMake 3.31.6. Environment: `VC\Auxiliary\Build\vcvars32.bat` (harmless "vswhere not recognized" warning). Test 32-bit DLL built OK on 2026-10-26 | confirmed |
| Code comfort | None. Full beginner: explain each step in one plain sentence, Claude does all the technical work, always give a recommended default | confirmed (user) |
| Headset tolerance | As long as needed; doesn't get motion sick. Give the nausea protocol before the first session anyway | confirmed (user) |
| Personal comfort profile | Smooth turn and smooth locomotion. The shipped defaults stay comfort-first | confirmed (user) |
| Prior modding | A little: a vibecoded *Among the Sleep* mod | confirmed (user) |
| Mode | Agentic (Claude Code on the gaming PC) | confirmed |
| Git | Git for Windows 2.56.0 | confirmed (detected) |
| Project folder | `C:\SCCT-VR` | confirmed |
| Multiplayer | Out of scope. Single-player only, played offline | confirmed (user) |
| DRM rule | Ubisoft Connect. Never modify the exe or bypass DRM; proxy-DLL entry only. Stop if the only path needs DRM changes | confirmed (user) |

## Preferences (Screen 4, confirmed 2026-10-26)

1. **Gate mode:** hard gate for Stages 0–4, soft gate afterwards.
2. **Exclusions:** none. Every feature is on and toggleable in the in-VR menu.
3. **Play style:** standing, with seated supported.
4. **Handedness:** right by default, with left fully supported.

**Summary:** The user wants a full motion-controlled VR conversion of the Ubisoft Connect version of Chaos Theory. They'll play single-player and offline on a Steam Frame streamed over Steam Link to SteamVR, from a Windows 11 PC with an RTX 4070 Ti Super. They're a coding beginner, so Claude does all the technical work and they do the headset testing. They want every feature available and switchable, standing play with seated support, and right-handed defaults with full left-handed support. The first five stages are hard-gated on their playtests.

## Game dossier (researched 2026-10-26)

### Engine and version

| Item | Value | Status |
|---|---|---|
| Engine | Unreal Engine 2, Ubisoft-modified. Packages `Core.u`, `Engine.u`, `Echelon*.u`; `[Engine.Engine]` uses `D3DDrv.D3DRenderDevice`, `WinDrv.WindowsClient` and `DareAudio` | confirmed (install) |
| Package version | 100, licensee 124 (from the `Core.u` header). Licensee-modified, so public UE2 headers (UT2004 SDK) are only a rough guide to class layouts | confirmed (install) |
| Executable | `System\splintercell3.exe`, 32-bit (x86), PE timestamp 2005-09-06, no version resource. The D3D/Win drivers are linked into the exe, not separate DLLs | confirmed (install) |
| Game patch level | v1.05, the final patch, per the Readme patch history. Ubisoft Connect may still push file updates → pin in prerequisites | assumed (Readme) |
| Graphics API | Direct3D 9 (`Direct3DCreate9`), shader models vs/ps 1.x–3.0 | confirmed (install) |
| Input API | DirectInput 8 (`DirectInput8Create`) plus Win32 messages; no XInput import. Controllers come from `Joysticks.ini` / `WinJoystickMgr` | confirmed (install) |
| Audio | DARE audio subsystem + EAX (`eax.dll`), DirectSound | confirmed (install) |
| Video | Bink (`binkw32.dll`) for the prerendered cutscenes | confirmed (install) |
| DRM | Ubisoft Connect (`uplay_r1_loader.dll`, `uplay32.dll`). We never touch the exe or these DLLs | confirmed (install) |
| Entry method | The exe imports `d3d9.dll` and `dinput8.dll`, so a proxy DLL in `System\` loads before the game creates its device. The earlier prototype used this path. Whether it ever ran under Ubisoft Connect is unknown (no log was left behind) | assumed: verify in Stage 0 |
| Gameplay code | UnrealScript in `Echelon*.u` (`Echelon.EPlayerCam`, `EchelonCharacter.ESam`, …) → decompilable for class and camera logic. Native side needs a disassembler | assumed |
| Config surface | `SplinterCell3Settings.ini` `[Echelon.EPlayerCam]` exposes camera tuning (e.g. `m_pitchSpeed`). A community first-person mod works purely by editing this file | confirmed (web) |
| OpenXR from a 32-bit game | SteamVR must expose a 32-bit OpenXR runtime, or we use a 64-bit helper process (the approach F.E.A.R. VR uses). Check in prerequisites (Q-002) | open |
| Multiplayer | Official servers shut down in 2016; Multiplayer Redux revives it. Out of scope | confirmed (web) |
| Anti-cheat | None in single-player | assumed |

### What the player's body and camera do (from the handoff + web)

- **Camera:** third-person by default, with an over-the-shoulder aim mode and shoulder swap. The community first-person `.ini` mod proves the camera offset can be pushed into Sam's head.
- **Combat:** SC-20K (5.56 rifle) with one attachment per loadout: sniper barrel, shotgun, foregrip, or 40 mm launcher. Launcher ammo: ring airfoil, sticky camera, sticky shocker, smoke, gas, EMP. FN Five-seveN pistol with OCP (temporarily disables lights and cameras). Knife melee and lethal/non-lethal takedowns, grab and interrogation, inverted-hang and split-jump attacks, body carry, thrown objects.
- **Vision and gadgets:** night, thermal and EMF goggles; optic cable under doors; camera jammer; OPSAT for remote sticky-camera feeds.
- **Traversal:** pipes, ladders, ledges and hand-over-hand, ziplines, split jump, door bash, door peek, lockpicking minigame, hacking minigame, swimming in a few sections.
- **Presentation:** Bink cutscenes plus in-engine scripted sequences, OPSAT menu, the light/sound meter HUD, objectives and dialogue/subtitles.

### Existing mods (modding landscape)

| Mod | What it tells us |
|---|---|
| First-person `.ini` mod (Mark B; ModDB, 2016 update) | The camera can be relocated through `[Echelon.EPlayerCam]` with no code at all. A strong Stage 1 lead. Reportedly needs a new profile |
| ThirteenAG Widescreen Fix (WidescreenFixesPack, **MIT**) | Already hooks FOV and aspect ratio in this exe. We can study its source and reuse it with attribution. Loads as an `.asi` through Ultimate ASI Loader |
| Chaos Theory Restored (Nexus): dgVoodoo2 + ReShade | dgVoodoo2 (D3D9 → D3D11/12) runs this game. A backup path if direct D3D9 stereo fights us |
| Xidi controller support | Proves input can be fed through a DirectInput shim. A model for our input bridge |
| Raytracing preset, Multiplayer Redux, glitched-levels patcher | Not relevant to VR. The game is incompatible with the current RTX Remix runtime |
| vorpX (commercial, closed) | A 2016 forum report: works in Z3D mode. Its mouse acceleration fights head tracking — note for Stage 1 |

### Known problems

- Over-the-shoulder camera smoothing and mouse acceleration fight head tracking (vorpX report). The camera must be owned outright, not steered with mouse input. That's the reason the 0.1 prototype's "head-look via mouse counts" approach won't scale.
- The first-person `.ini` mod may need a fresh profile, so save compatibility needs checking.
- Ubisoft Connect re-releases sometimes differ from the disc build, so mods written for the disc exe may not apply unchanged.

### Accessibility already present

Subtitles and key remapping. Preserve both.

## Engine and hooks

| Item | Value | Status / how found |
|---|---|---|
| Entry | `System\d3d9.dll` proxy, exports mirror SysWOW64 `d3d9.dll` (23 exports, same ordinals); loads the real one by full path. Mod files in `System\SCCTVR\` | **confirmed** PLAYTEST-0 (loads under Ubisoft Connect launch; no DRM interaction) |
| D3D9 device lifecycle | Game calls `Direct3DCreate9(31)` once, then **creates a new device 3–4 times** during start-up (1024×768 at first launch, then the saved resolution: 1920×1080 fullscreen, D3DFMT_X8R8G8B8, D24S8, vsync interval 1) and again on alt-tab or mode change. Behavior flags 0x50 (hardware vertex processing, FPU preserve). Every hook must survive device re-creation | confirmed (logs) |
| Frame rate (flat, menu) | 100–170 fps | confirmed (logs) |
| OpenXR from the game process | SteamVR's 32-bit runtime works **in-process**: instance created, HMD found ("SteamVR/OpenXR : cv", vendor 0x28DE, rotation + position tracking, max swapchain 8192²). Runtime reports itself as "SteamVR/OpenXR in Meta compatibility mode" 2.18.4. Extensions include `XR_KHR_D3D11_enable`, `XR_KHR_D3D12_enable`, `XR_VALVE_frame_controller_interaction`. **No 64-bit helper process needed (H2)** | **confirmed** PLAYTEST-0 run 3 |
| SteamVR when headset is off | `xrCreateInstance` → XR_ERROR_RUNTIME_FAILURE; vrserver.txt says `WirelessHmdNotConnected`. The mod must treat this as "VR unavailable, run flat", not crash | confirmed |
| Package format | UE2 v100, licensee 124. Differences from stock: one extra dword after package flags; name-table lengths exclude the null terminator (stored anyway). `tools/udump.cpp` handles both | confirmed (parsed all 14 packages) |
| UnrealScript source | **Stripped.** `ScriptText` exports exist but each holds a 1-character string (checked: EPlayerCam, EPlayerController, ESam, EPawn, PlayerController, Pawn, Actor, Camera, EGoggle, HUD, PlayerInput, Controller). Function parameters must come from runtime reflection or bytecode | confirmed (udump source extraction) |
| Exe exports | 150 exports, mostly the Ubisoft SND audio library plus a few `UGameEngine`/`AE*::PostBeginPlay` symbols. No `ProcessEvent`, `GNames` or `GObjects` exports | confirmed (dumpbin) |
| Exe layout | Image base 0x10900000, `.text` 0x10901000–0x110B6449, `.data` 0x1118E000 (1.6 MB) | confirmed (dumpbin) |
| Class count | ~1,500 classes; full list in `docs/recon/classes.md` | confirmed |
| GNames | TArray at **0x1130DFC0**: ~49.7k entries; `FNameEntry` text at +12, **ANSI** (not UTF-16). Entries start with their own index | **confirmed** PLAYTEST-1a (found by shape) |
| GObjObjects | TArray at **0x11312084**: 25,006 slots at the menu, 33,847 in 01_Lighthouse | **confirmed** PLAYTEST-1a |
| UObject layout | vtable +0, Index +4, Outer +24 (0x18), Name +32 (0x20, FName index), Class +36 (0x24). Measured from Core.Object | **confirmed** PLAYTEST-1a |
| ProcessEvent | Vtable slot 4. **Actors: 0x1098DCC0** (prologue `8B 41 78 F6 80 A4 04 00`, likely AActor::ProcessEvent); UClass/UObject: 0x10CF4A90 (prologue `55 8B EC 83 EC 1C`). `__thiscall(UFunction*, void* Parms, void* Result)`. Hooked at 0x1098DCC0 with MinHook; every PlayerController event passes through it | **confirmed** PLAYTEST-1b (200/200 validation, visible override) |
| PlayerCalcView parms | `{Actor* ViewActor @0; FVector CameraLocation @4; FRotator CameraRotation @16 (Pitch, Yaw, Roll ints, 65536 = 360°)}`. Overwriting them after the original call changes the rendered view (rotation and location both proven). Yaw is **not wrapped** (seen −39540 … 54472) | **confirmed** PLAYTEST-1b |
| Call rate | PlayerCalcView ~60×/s in mission (one per rendered frame from EPlayerController1); ViewActor = ESam0 | confirmed |
| UProperty layout | `+0x2C` Next, `+0x34` **packed** ArrayDim (low word) / ElementSize (high word), `+0x38` PropertyFlags, `+0x3C` Category, **`+0x44` Offset** | **confirmed** (memprobe, PLAYTEST-1c) |
| Actor/Pawn offsets | `Actor.Location` +0xE8, `Rotation` +0xF4, `DrawScale` +0x194, `CollisionRadius` +0x220, `CollisionHeight` +0x224; `Pawn.BaseEyeHeight` +0x30C, `EyeHeight` +0x310 | **confirmed** (memprobe) |
| FOV model | `Controller.FovAngle` = horizontal FOV of a **4:3** frame; wider images are Hor+ (tan(H/2) = tan(FovAngle/2)·aspect/(4/3)). The renderer uses no fixed-function transforms; WVP goes to vertex shader constants (scene: c8–c11) | **confirmed** (VS-constant probe, PLAYTEST-2 run 5) |
| Input path | The game **recentres the Windows cursor to the screen centre (1280,720) every frame** (SetCursorPos ~60/s); the menu keeps its own pointer from raw motion. Mouse via **raw input** (GetRawInputData ~1000 calls/s; re-registers raw devices on focus change). Never polls DirectInput GetDeviceState/GetDeviceData, never calls GetCursorPos; polls GetAsyncKeyState ~60/s. **The menu pointer is the Windows cursor** (game arrow image; not D3D SetCursorPosition/ShowCursor), so it isn't in the back buffer. The game stops reading input while unfocused | **confirmed** (user32 counters + D3D cursor hooks, PLAYTEST-3b run 2) |
| UGameEngine::Draw | **0x10A3E480**, GameEngine vtable 0x110D61A0 slot 32, `__thiscall` + 5 args (`ret 0x14`). Calls the PlayerCalcView event (0x10A3E539) and then Present through the viewport (0x10A3E581, vtable +0x88). Present itself is device vtable slot 17 (call site 0x10C87F13) | **confirmed** (stack scan + exe bytes, PLAYTEST-2a) |
| Steam Frame optics | Per eye L/R/U/D: −59.0/50.6/49.3/−60.3° (left), −50.5/59.0/49.6/−59.8° (right); IPD 69.7 mm; recommended 2644² per eye; canted 0° | **confirmed** (OpenXR, PLAYTEST-2a) |
| Actor.bHidden | Bitfield dword +0x30, bit 0x80 (UBoolProperty BitMask at property +0x54). No `bOwnerNoSee` property in this build. DrawType byte +0x4D, Owner +0x6C | **confirmed** (memprobe) |
| Sam (ESam0, standing) | CollisionRadius 35, CollisionHeight 87.5 (half → 175 units tall), Base/EyeHeight 64 (eye 151.5 units above feet), DrawScale 1.0. His Rotation carries a small Roll (−354) | **confirmed** (memprobe, Lighthouse) |
| World scale | **~100 units per metre (1 uu ≈ 1 cm)**: Sam 175 units for a ~1.75–1.8 m man; matches the PLAYTEST-1b visual estimate | **confirmed** (two independent methods) |
| `PlayerCalcView` | `Engine.PlayerController.PlayerCalcView(out Actor ViewActor, out vector CameraLocation, out rotator CameraRotation)`, overridden by `Echelon.EPlayerController.PlayerCalcView` (adds local `MainGun`). UFunction @0x0F904500 (address varies per boot) | confirmed (reflection) |
| `EPlayerCam.CalcView` | `CalcView(out ViewActor, out CameraLocation, out CameraRotation) → bool`, with a state override in `s_Following`; also `FollowingCalcView`, `UpdateRotation` (per state `s_Fixed`/`s_Offset`/`s_Following`), `UpdateView(Rot, relative)`, `Shake`, `Tilt`, `Hit`, `SetMode` | confirmed (reflection) |
| Live instances | The main menu is itself a level (`menu.EPlayerCam0`, `menu.EPlayerController0`, `menu.ESam0`); in mission: `01_Lighthouse.EPlayerCam1`, `01_Lighthouse.EPlayerController1` | confirmed |
| Player camera | `Echelon.EPlayerCam : Actor`: functions `CalcView`, `UpdateView`, `UpdateRotation`, `FollowingCalcView`, `Shake`, `Tilt`, `Hit`; states `s_Following`, `s_Offset`, `s_Fixed`; `m_camMode`, `m_pitchSpeed`/`m_yawSpeed`, `m_dampedTurn`/`m_dampedLookUp`, shake/tilt/hit roll ints | candidate (names only) |
| Player controller | `EPlayerController : PlayerController`: `bInCinematic`, `bHideSam`, `bLeftHandness`, `bPeeking`, `bInTransition`, `CamControllers` array | candidate |
| Player pawn | `ESam : EPawn : Pawn` | candidate |
| HUD / canvas | `ECanvas : Canvas`, Engine `HUD`, `Console`, `PlayerInput` | candidate |
| Goggles | `EGoggle : Actor` | candidate |
| Exe hash check | The mod refuses to hook unless the exe SHA-256 matches `78898D39…7B5905` | built |
