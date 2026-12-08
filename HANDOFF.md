# SCCT-VR — Project Handoff

Handoff from a Claude app chat (2026-10-26) to Claude Code. Read this whole file before doing anything.

## Workflow

This project follows the **VR Mod Vibecoding Wizard** workflow. Its full instructions are in `SKILL.md`, which the user dropped into this folder next to this file.

**First action:** move `SKILL.md` to `.claude/skills/vr-mod-vibecoding-wizard/SKILL.md`, creating the folders as needed, so it loads as a project skill. Then follow it.

## Where we are

- The setup wizard is done except for Screen 4. See below.
- **Next step:** confirm the Screen 4 answers, do "Research the game" and "Research what exists" properly, then the prerequisites check, then scaffold the project.
- **Mode:** agentic (Claude Code on the user's gaming PC).
- Claude Code was just installed. `C:\Users\slick\.local\bin` was added to the user PATH.
- Git for Windows status is unconfirmed. Ask the user, or check.

## User profile (confirmed by the user)

| Item | Value |
|---|---|
| Game | Tom Clancy's Splinter Cell: Chaos Theory, **Ubisoft Connect** version |
| Other mods | None installed. The user is happy for Claude to install any that are needed |
| Headset | **Steam Frame** with Steam Frame controllers |
| Connection | **Steam Link** → SteamVR is the runtime. Detect and log the active OpenXR runtime at startup anyway |
| OS | Windows 11 |
| GPU | RTX 4070 Ti Super. CPU and RAM not yet given; detect them with the user's OK |
| Code comfort | **None.** Full beginner: explain each step in one plain sentence, do all the technical work, always give a recommended default |
| Headset tolerance | Can wear it as long as needed and says they don't get motion sick. Still give the nausea protocol before the first session. Their personal profile can default to smooth turn and smooth locomotion; the shipped defaults stay comfort-first |
| Prior modding | Worked a little on a vibecoded *Among the Sleep* mod |
| Project folder | `C:\SCCT-VR` |

## Screen 4 (pending confirmation)

The recommended defaults were offered and the user's answer is still pending:

1. **Gate mode:** hard gate for Stages 0–4, soft gate afterwards.
2. **Exclusions:** none. Every feature is on and toggleable in the in-VR menu.
3. **Play style:** standing, with seated supported.
4. **Handedness:** right, with left fully supported.

## Research so far (preliminary; verify properly in the research step)

- **No existing VR mod** for Chaos Theory was found (searched 2026-10-26).
- **Engine:** heavily modified Unreal Engine 2.x with DirectX 9 shaders. Confirm from the install (System folder, .u packages, version strings).
- UEVR and other modern UE VR frameworks don't cover UE2, so the build is likely from scratch. Still evaluate the existing frameworks properly and record the evaluation in DECISIONS.md.
- **First-person mod:** "Mark B" on YouTube, also on ModDB. It's reportedly done purely with `.ini` tweaks, which suggests camera relocation may be possible through the game's own config or camera classes. This is a strong lead for Stage 1.
- **Widescreen Fix** (a ThirteenAG-style fix, updated in 2026) has already found the FOV and camera hooks. Study its approach, and check its license before reusing any code. It most likely loads through a d3d9 or dinput8 proxy DLL, which is the probable entry method for this mod as well.
- **Other related mods:** a Xidi controller-support mod, an XInput trigger fix, a raytracing mod, Multiplayer Redux and a glitched-levels patcher.
- **Multiplayer:** co-op and versus. The mod is **single-player only**, played offline.
- **DRM:** the Ubisoft Connect launcher. **Do not modify the executable and do not bypass DRM.** Use a proxy-DLL entry only, and stop if the only path forward requires touching DRM.
- **Mechanics for the coverage check:**
  - Third-person camera, plus shoulder-swap / aim mode.
  - Combat: SC-20K and its attachments (sniper, shotgun, foregrip, launcher with sticky shocker, airfoil round, camera, smoke and gas), the FN Five-seveN pistol with OCP, knife melee and lethal or non-lethal takedowns, grabs and interrogation, inverted-hang and split-jump attacks, and body carry.
  - Gadgets: thermal, night and EMF vision goggles.
  - Movement and traversal: pipes, ladders, ledges and hand-over-hand, ziplines, split jump, door bash, door peek and opticable, lockpicking, hacking, and swimming in some sections.
  - Presentation: cutscenes, the OPSAT menu, the light/sound meter HUD, and dialogue.

## Expectations already set with the user

- A full conversion takes weeks to months. Claude does the technical work, and the user does the headset testing.

## Conversation notes

- The user prefers a full motion-controlled VR conversion over a quick injector such as vorpX.
- One clear next action at the end of every message.
