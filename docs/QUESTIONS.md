# QUESTIONS (unknowns waiting on the human)

### Q-001 — Where did the SCCT-VR 0.1 files come from? ✅ answered
Answer (2026-10-26): from an earlier attempt. Backed up and removed (D-001).

### Q-002 — Does SteamVR give a 32-bit game access to OpenXR on this PC? ✅ answered (detected)
Answer: SteamVR registers a 32-bit runtime (`steamxr_win32.json`), but the **active** runtime is Virtual Desktop. See Q-005.

### Q-003 — CPU and RAM? ✅ answered (detected)
Answer: Ryzen 7 7800X3D, 31 GB RAM.

### Q-004 — Build approach? ✅ answered
Answer (2026-10-26): hybrid (D-002).

### Q-005 — Which VR software should the mod talk to? ✅ answered
Answer (2026-10-26): SteamVR. Registry confirmed: 64-bit `steamxr_win64.json`, 32-bit `steamxr_win32.json`. Virtual Desktop Streamer can take the setting back when it starts, so the mod logs the runtime on every launch.

Why: Windows has one "active" OpenXR runtime, and right now it's Virtual Desktop, not SteamVR. The handoff says you connect with Steam Link, which goes through SteamVR. If the active runtime doesn't match how you connect, the mod can't reach the headset.
Options: (a) make SteamVR the active OpenXR runtime (SteamVR → Settings → OpenXR → "Set SteamVR as OpenXR runtime"); you can switch back any time. (b) Keep Virtual Desktop, if that's how you actually stream to the Steam Frame.
Default if unanswered: (a), SteamVR. Either way the mod logs which runtime it reached.

### Q-006 — OK to install Microsoft's free C++ build tools? ✅ answered
Answer (2026-10-26): yes. Installed and verified (see TARGET_PROFILE).

Why: the mod is a C++ DLL, and nothing on this PC can compile it yet.
What: Visual Studio 2022 Build Tools with the "Desktop development with C++" workload (MSVC, Windows SDK, CMake). About 6–8 GB on C: (63 GB free), installed with `winget`. It's Microsoft's official installer.
Default if unanswered: wait. Nothing gets installed without a yes.

### Q-007 — Ubisoft Connect auto-updates
Why: a surprise game update would break every hook. Patch 1.05 is final, so this is low-risk, but the mod still checks the exe hash on startup and refuses to hook a different file.
Ask: nothing needed unless you see Ubisoft Connect update Chaos Theory. Tell Claude if it does.

### Q-008 — Try a squarer game resolution for VR?
Why: each Steam Frame eye sees ~118° × 120°, but the game renders 16:9, so the stereo image covers only about ±43° vertically (black at top and bottom). In-game 1920×1440 (4:3) or 1280×1024 (5:4) would cover about ±51° or ±53°. The monitor then shows black side bars.
Default: stay at 2560×1440 for the first stereo test, then try 1920×1440.

### Q-009 — Speed up Sam's ladder grab and top exit animations?
Asked 2026-10-28 (user: "find and make that faster"). The pause getting on/off ladders (0.85 s standing, ~2 s from a crouch or from the top) is the game's own animation; no tuning value or time dilation controls it (PLAYTEST-4a findings). Option: native recon of Sam's animation channels to raise their rate during ladder moves only (~1 session). Recommendation: do it as Stage 4 polish once the gate items are done, or with Stage 7 (body/animation work), where the same channel access is needed anyway.
