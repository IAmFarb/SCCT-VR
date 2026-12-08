# DECISIONS (append-only)

### D-001 — Remove the earlier SCCT-VR 0.1 prototype from the game folder
Date: 2026-10-26  Stage: pre-0
Chose: back up `d3d9.dll`, `openvr_api.dll`, `SCCTVR.ini` and `SCCTVR_README.txt` to `archive/scctvr-0.1/` (SHA-256 verified), then delete them from `System\`. The user confirmed they came from an earlier attempt.
Rejected: building on it. It has no source, it uses OpenVR rather than OpenXR, it shows a flat virtual screen rather than stereo, and its head-look steers the camera with fake mouse counts. That approach fights the game's camera smoothing and acceleration.
Cost: none; the files are kept for reference.

### D-002 — Framework evaluation (decision pending with the user)
Date: 2026-10-26  Stage: pre-0

| Candidate | Provides | License | Status | Fit |
|---|---|---|---|---|
| UEVR (praydog) | Full stereo, input, UObject hooks | MIT | Active | **No**: UE4.8+/UE5 only. UE2 isn't supported |
| vorpX | Z3D stereo, head tracking | Commercial, closed | Active | **No**: can't build on it. Not 6DoF motion-controlled |
| SCCT-VR 0.1 (earlier attempt) | OpenVR virtual screen | No source | Abandoned | **No**: see D-001 |
| F.E.A.R. VR (DR-89/fear-vr) | d3d9 proxy, engine renders each eye, 64-bit OpenXR host over shared memory, motion controls | MIT (own code) | Active | Different engine, but the **D3D9 → OpenXR bridge architecture** is reusable with attribution |
| Outlast VR (jrush64/outlast-vr-mod) | d3d9 proxy, engine-side double render, OpenXR, controllers as virtual gamepad | GPL-3.0 | New | UE3, so ideas only. GPL would force our mod to be GPL too |
| ThirteenAG WidescreenFixesPack | SCCT FOV/aspect hooks, Ultimate ASI Loader | MIT | Active | Reuse hook-finding and the FOV patch with attribution |
| MinHook | Function hooking | BSD-2 | Stable | Vendor |
| dgVoodoo2 | D3D9 → D3D11/12 translation | Freeware, closed | Active | Fallback only, if direct D3D9 stereo fails |

No maintained VR framework covers Unreal Engine 2, so "build on top" isn't available.
Recommendation: **Hybrid**. Build our own mod, and borrow permissively licensed parts: MinHook, Ultimate ASI Loader as the loader, and the fear-vr 32→64-bit OpenXR bridge pattern.
Chose (user, 2026-10-26): **Hybrid**. Our own mod, vendoring MinHook (BSD-2) and Ultimate ASI Loader (MIT) and adapting the fear-vr bridge pattern (MIT) where it fits. Every borrowed piece is credited in the README. GPL code (Outlast VR) is studied for ideas only, never copied.

### D-003 — Stage 0 entry and plumbing
Date: 2026-10-26  Stage: 0
Chose: entry rung 3 (a proxy for a library the game already loads by name): `System\d3d9.dll`, exports and ordinals mirrored from SysWOW64 `d3d9.dll`. All start-up work is deferred to the game's first `Direct3DCreate9` call, so nothing heavy runs under the loader lock. Our own small JSON reader and an OpenXR probe that talks to the runtime through the loader-negotiation interface, so no third-party downloads are needed in Stage 0. The OpenXR loader and MinHook get vendored when Stage 1/3 needs them.
Rejected: Ultimate ASI Loader for now. It's a second DLL with no benefit until another `.asi` mod has to coexist. Revisit if the user adds the Widescreen Fix.
Safety rails: exe SHA-256 must match v1.05 or the mod forwards only; `SAFE_MODE` flag file or `core.safe_mode` → flat; `core.enabled=false` → flat; a broken schema → flat; bad user values → warning + default.

### D-004 — In-process OpenXR; no 64-bit bridge
Date: 2026-10-26  Stage: 0 (gate)
Chose: run OpenXR inside the 32-bit game process against SteamVR's `steamxr_win32.json` runtime. PLAYTEST-0 run 3 created an instance and found the Steam Frame with full tracking.
Rejected: the fear-vr style 64-bit host process with shared-memory bridge. It isn't needed on this setup, and it would add a process, IPC and a texture copy per eye.
Cost: depends on SteamVR keeping its 32-bit runtime. The probe stays in every launch's log, so a future SteamVR update that drops it is caught on the first launch; the bridge pattern remains the documented fallback.
Note: SteamVR runs us in "Meta compatibility mode". Check the controller-profile implications in Stage 3.

### D-005 — Stage 1d: mono preview via CPU copy into a D3D11 swapchain
Date: 2026-10-26  Stage: 1
Chose: OpenXR session with `XR_KHR_D3D11_enable` on the runtime's GPU (by LUID). Each Present: StretchRect the back buffer to a ≤1920-wide render target, `GetRenderTargetData` to system memory, `UpdateSubresource` into the swapchain image, submitted as a projection layer. Both eyes get the same image and the head-centre pose, with a symmetric frustum matching the game's `FovAngle` (default 100°). Frame pacing comes from `xrWaitFrame` inside Present (the game runs at the headset's rate). Head orientation and position come from `xrLocateSpace(VIEW, LOCAL)` at the predicted display time and drive the next frame's PlayerCalcView.
Rejected for now: converting the game to D3D9Ex for shared textures (UE2 relies on D3DPOOL_MANAGED, which D3D9Ex forbids), and dgVoodoo2 translation (an extra dependency before we know we need it). Both are candidates for Stage 2.
Cost: one GPU→CPU→GPU copy per frame (~8 MB at 1920×1080) plus a pipeline stall in GetRenderTargetData. The image is mono (no depth) and only covers the declared FOV (black outside it). Stage 2 replaces all of this with per-eye rendering.
Also: the OpenXR SDK 1.1.63 headers are vendored and the loader isn't (direct negotiation, as the Stage 0 probe proved). The `stage0.openxr_probe` default is now off, because the session itself logs the runtime.

### D-006 — Stage 1 gate closed with cutscene transitions carried to Stage 8
Date: 2026-10-26  Stage: 1 (gate)
Chose: close the Stage 1 hard gate. The headset owns the view 1:1, and takedown, ledge, pipe, crouch and death were confirmed in the headset without yanks (PLAYTEST-1 runs 1–2).
Carried forward, not dropped: (a) **cutscene transitions** go to Stage 8, where in-engine and Bink cutscenes get the virtual-screen treatment; until then a cutscene may look head-locked or odd. (b) **Interrogation** and **shoulder swap** were not tested; they're added to PLAYTEST-2's checklist. (c) BUG-005's SYNCHRONIZED path was only lightly exercised; watch it in every headset session.
Why: all three need either Stage 8 machinery or are already structurally covered (the final rotation never includes the game camera). Holding the gate for them would block stereo, which is the user's main complaint ("feels like looking at a screen").
User agreement: user reported death "seemed fine" and the gate was offered with this carry-forward.

### D-007 — Stereo by drawing each tick twice (ladder rung 3), symmetric covering frustum
Date: 2026-10-26  Stage: 2
Chose: hook UGameEngine::Draw (0x10A3E480; checked against the vtable slot and its prologue bytes before hooking). While the headset is VISIBLE/FOCUSED and eye poses are valid, call it twice per tick: pass 0 = left eye, whose Present is swallowed and copied to the left swapchain; pass 1 = right eye, copied to the right swapchain, then the headset frame ends and the monitor shows it. PlayerCalcView renders each pass from that eye's pose (`xrLocateViews` in LOCAL space, IPD from the runtime). Both passes use a symmetric horizontal FOV equal to twice the widest outward half-angle (Steam Frame: 2 × 59° = 118°), with the vertical FOV following the image aspect; each projection view is declared with exactly that frustum, so geometry is correct and only edge pixels are wasted.
Rejected: rung 1 per-eye asymmetric projections (needs a projection-matrix hook in the D3D renderer; revisit if the wasted pixels matter); rung 2 instanced/multiview (not available in D3D9 UE2); AFR (kept as the fallback if double drawing breaks something).
Cost: 2× scene rendering plus 2 CPU copies per tick (D-005). The image is 16:9, so the vertical coverage is about ±43°, short of the Steam Frame's ±49–60° (black at top and bottom). A 4:3 or 5:4 game resolution would cover ±51–53° (Q-008). The HUD is drawn identically in both eyes, so it appears at infinite depth until Stage 8.
Risk to watch: anything the engine advances inside Draw (particles, HUD timers) now advances twice per tick.

### D-008 — Tilted, fitted symmetric frustum (fills the whole eye FOV)
Date: 2026-10-26  Stage: 2
Context: PLAYTEST-2 run 2: "a noticeable cut off ... towards the bottom of my fov". D-007's frustum covered the horizontal FOV only: at 16:9 that's ±43° vertically, against the Steam Frame's +49°/−60°.
Chose (`vr.fov_fit = full`, default): tilt each eye's render axis to the middle of its vertical FOV ((up+down)/2 ≈ −5.5° on the Steam Frame), then widen the symmetric frustum until, at the game's image aspect, it contains the whole eye FOV (`xrmath::FitSymmetric`, unit-tested). The game renders with that pitch offset (composed in the eye's own frame, so head roll is respected) and FovAngle = 2 × halfH. Each projection view is declared with the same tilted orientation and symmetric FOV, so geometry stays exact. Results: 16:9 → ~137° × 110°; 4:3 → ~124° × 110°.
Alternative kept: `width_only` (no tilt, D-007 behaviour): sharper, with top and bottom cut.
Cost: more pixels spent outside the visible area, so a lower angular resolution at a fixed copy width. A 4:3 game resolution (Q-008) and a higher `vr.max_copy_width` both win it back; the real fix is rung-1 asymmetric projection (later).

### D-009 — Stage 2 gate closed; quality items carried forward
Date: 2026-10-27  Stage: 2 (gate)
Chose: close the Stage 2 hard gate. Stereo is correct and comfortable: per-eye images from the right poses, captured after each pass (BUG-007); full eye FOV covered (D-008); the drawn FOV matches the declared FOV by measurement (BUG-009); the user reports correct depth and no fisheye; cutscenes reach the headset (BUG-010); no stall with the headset off (BUG-005).
Carried forward (not dropped):
- **HUD and goggle grain drawn identically in both eyes** (they appear at infinity). Stage 8: re-place the HUD (UI inventory) and rebuild or attenuate screen-space ambient effects.
- **Sharpness**: 2560×1440 spread over 137° (~19 px/deg). Options, in order: 4:3 game resolution (Q-008), rung-1 asymmetric projection (no wasted pixels), rendering at headset resolution. These belong with the Stage 10 performance and quality pass, or earlier if the user asks.
- **Copy cost**: two GPU→CPU→GPU copies per tick (D-005). 60 per eye holds at 120 Hz Steam Link; revisit with D3D9Ex shared surfaces or dgVoodoo2 if the headset rate goes up or frames drop.
- **Cutscenes** show mono and head-placed (BUG-010 interim); the proper virtual screen is Stage 8 (D-006).

## D-010 — The Widescreen Fix is part of the target setup (2026-10-27)
Found during BUG-014: ThirteenAG's `SplinterCellChaosTheory.WidescreenFix.asi` is installed (Ultimate ASI Loader as `dinput8.dll`), with `RawInputMouse = 1.0`. It owns the menu mouse (raw counts → aMouseX/Y, 1 menu unit per count in 640×480 space), pillarboxes menus to 4:3, and hooks FOV/HUD.
Decision: treat it as part of the supported setup (the earlier note "rejected ASI loader until the user adds the Widescreen Fix" is moot). The pointer's auto scale (h/480 px per count) depends on its RawInputMouse path; without the fix the menu mouse path is untested. Its source (MIT) is the first place to look for anything input-, HUD- or FOV-related. Revisit if its interplay with our FOV/camera hooks causes trouble.

## D-011 — Tunnel, not fade, for traversal comfort (2026-10-28)
PLAYTEST-4a: a full dim during grabs and pull-ups worked but the user preferred to "ditch the whole vision dimming and keep the tunnel vision as a comfort option".
Decision: shipped default is the tunnel vignette (`comfort.climb_tunnel` 0.8) for sustained climbing and for the short transitions; the full dim (`comfort.animation_fade`) stays as an opt-in. Still comfort-first: the tunnel is on by default for everyone and is what reduces vection; it's one slider to 0 for veterans.

## D-012 — No teleport in SCCT-VR (2026-10-28)
The skill's Stage 4 lists a teleport option; this game doesn't get one.
Why: SCCT's missions run on touch triggers (alarms, scripted events, checkpoints, objectives) and on guards reacting to Sam's sight and noise. Moving Sam by setting his location skips the trigger volumes in between and the noise/visibility the game expects, which can break missions or bypass stealth. The comfort a teleport offers is covered by snap turn, the motion and climb tunnels, the traversal glide and roomscale walking.
Chose (user, 2026-10-28): "Leave teleport out". `comfort.teleport` stays in the schema as a no-op so the settings menu (Stage 9) doesn't offer it; listed as a known gap in the README.
