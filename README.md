# SCCT-VR

A motion-controlled VR conversion of *Tom Clancy's Splinter Cell: Chaos Theory* (PC, Ubisoft Connect, v1.05). Single-player only. Work in progress, released as-is under the MIT license.

**Status:** playable in stereo 6DoF through OpenXR (tested with SteamVR and a Steam Frame), with motion-controlled hands, weapons, locomotion, wrist HUD and an in-VR settings menu. Known open issues are tracked in `docs/`.

## How it works

A `d3d9.dll` proxy placed in the game's `System` folder loads the mod. The game executable and Ubisoft Connect's files are never modified, and no DRM is touched. Delete the mod's files to return to the stock game.

## Building

Requirements: Windows, Visual Studio 2022 Build Tools (C++ x86), CMake.

```
scripts\build.cmd
```

This builds `build\x86\Release\d3d9.dll` and runs the unit checks.

## Installing

You need your own copy of the game (Ubisoft Connect, v1.05). With the game closed:

```
powershell -ExecutionPolicy Bypass -File scripts\install.ps1
```

This copies `d3d9.dll` and the `SCCTVR` settings folder into the game's `System` folder (the path is set in `scripts\common.ps1`). `scripts\uninstall.ps1` removes them. Settings and logs live in `System\SCCTVR`.

## Project layout

- `docs/` — design notes, decisions, bugs, playtest reports
- `src/` — mod source, by subsystem
- `config/` — settings schema, defaults, controller bindings, game manifest
- `tests/` — unit checks and simulator runs
- `tools/` — helper tools (hand-pose tool, clip frame extractor, settings editor)
- `third_party/` — vendored libraries (see Credits)

## License

MIT, see `LICENSE`. Splinter Cell and all game content belong to Ubisoft; this repository contains no game files.

## Credits and licenses

- **MinHook** v1.3.4, Copyright (C) 2009-2017 Tsuda Kageyu. BSD-2-Clause, see `third_party/minhook/LICENSE.txt`. Used for function hooking.
- **OpenXR SDK** release 1.1.63 headers, Copyright The Khronos Group Inc. Apache-2.0, see `third_party/openxr/LICENSE`. Used to talk to the VR runtime.

Used for ideas: Ultimate ASI Loader (MIT), ThirteenAG's WidescreenFixesPack (MIT), F.E.A.R. VR (MIT).
