# BUGS

Severity: **sev-1** nausea, crash, or blocks play · **sev-2** feature broken · **sev-3** works but wrong · **sev-4** polish or performance note.
Intakes: in-game logger, in-VR bug trigger (`docs/playtests/reports/`), and the user's own words, which Claude turns into entries here.

### BUG-001 — Log file can't be read while the game runs ✅ fixed
Sev-3 · Stage 0 · found PLAYTEST-0 run 3 (2026-10-26)
What: `SCCTVR.log` was opened without read sharing, so Claude couldn't read it mid-session. Live log reading is needed for later playtests.
Fix: open with `_wfsopen(..., _SH_DENYWR)`. Unit check `log: readable while open (BUG-001)`. **Confirmed in game** in PLAYTEST-1a.

### BUG-002 — Broken user.json during hot reload dropped the player's profile ✅ fixed
Sev-3 · Stage 0 · found PLAYTEST-0 run 3 (2026-10-26)
What: an empty user.json (a half-saved file) made hot reload fall back to the shipped comfort defaults: snap turn, vignette, teleport.
Fix: a broken user.json now flags the load and hot reload keeps the previous settings. Unit checks `broken user.json: ...`. Confirm in game at the next playtest.

### BUG-003 — No "process exiting" line in the log
Sev-4 · Stage 0 · PLAYTEST-0 runs 1–3
What: the game appears to exit without calling our DLL_PROCESS_DETACH (probably a hard exit). Harmless now; matters later for releasing the OpenXR session cleanly.
Plan: in Stage 3, end the XR session on the game's own shutdown path (window close / engine exit), not on DLL detach.

### BUG-004 — In first person, shots don't land on the reticle
Sev-3 · Stage 1 · found PLAYTEST-1c (2026-10-26)
What: with `first_person_aim`, aiming feels right but bullets miss the on-screen reticle.
Cause (expected): only the rendered view moved. The game still traces shots from its own third-person camera (behind the shoulder) and draws the reticle for that camera, so they diverge.
Plan: Stage 6 reroutes the game's aim to the weapon muzzle (hand) and removes the screen reticle. Interim option if it blocks testing: feed the eye position into the game's own aim trace.

### BUG-005 — Game nearly freezes while the headset isn't worn ✅ fixed (SYNCHRONIZED path lightly exercised)
Sev-2 · Stage 1 · found PLAYTEST-1 (2026-10-26)
What: 9.4 fps for 48 s during level load before the headset went on, and 1.8 fps for ~56 s after it came off (session state SYNCHRONIZED). Flat play and loading become unusable whenever VR is idle.
Cause: `xrWaitFrame` is called inside Present every frame; while the HMD is idle, SteamVR throttles or blocks it, and the game thread waits.
Plan: only run the frame loop (wait/begin/end) while the session is VISIBLE or FOCUSED; in SYNCHRONIZED, call it at most every ~250 ms so the runtime can still progress, and let the game run at its own rate in between.
Fix (2026-10-26): the frame loop has two drivers. Present drives it only while VISIBLE/FOCUSED; otherwise a detached idle thread submits empty frames at the runtime's pace, so the game runs at its own rate. A mutex serialises the two, and a frame begun in Present is always ended in Present. Confirm in PLAYTEST-1 run 2.

### BUG-006 — Crouch/stand snaps the view ~27 cm instantly ✅ fixed
Sev-2 (comfort) · Stage 1 · found PLAYTEST-1 (2026-10-26)
What: "When I crouched and stood up it suddenly went up and down." SCCT switches EyeHeight 64 ↔ 36.5 instantly.
Fix: the eye's world Z eases towards its target with a frame-rate independent exponential (`comfort.eye_height_smoothing_ms`, default 120 ms, 0 = off). Jumps > 1.5 m or pawn changes snap. The tracked head offset is never smoothed. Confirm in PLAYTEST-1 run 2.

### BUG-007 — Stereo made the user cross-eyed; mono jittered ✅ fixed (PLAYTEST-2 run 2)
Sev-1 (eye strain) · Stage 2 · found PLAYTEST-2 (2026-10-26)
What: "bad eye strain and cross eyed" in stereo; in mono, "some jittering". Clip `2026-10-26_21-44-04.mp4`.
Cause: UGameEngine::Draw presents the **previous** frame near its start (0x10A3E581, before every scene-drawing call at 0x10A3E5AD–0x10A3E93A). Capturing at Present therefore took the last Draw's image: in stereo each eye got the other eye's image from one tick earlier (swapped plus temporally offset); in mono every image was one tick older than the pose it was submitted with.
Fix: the headset frame loop moved to the Draw hook. `TickBegin` → Draw (per eye) → `CaptureEye` right after each pass (rendered, not yet presented) → `TickEnd` submits and begins the next frame. The Present inside the right pass (which shows the left image) is skipped, so the monitor shows right eyes only. Confirm in PLAYTEST-2 run 2 (mono first, then stereo).
Lesson: never assume Present shows the frame just drawn; check the call order inside the frame function.

### BUG-008 — Game crashes while loading a level (after the BUG-007 fix) ✅ fixed (no crash in dozens of level loads since, PLAYTEST-2 to 3d)
Sev-1 (crash) · Stage 2 · found 2026-10-26 (three crashes, 21:51–21:52)
What: the game crashes ~0.5 s after it re-creates its D3D9 device during level load. Windows: 0xC0000005 at EIP 0 (twice) and once inside our d3d9.dll (+0x126B7).
Cause (by inspection): the BUG-007 fix captured eye images from a *remembered* device pointer. The game destroys and re-creates its device while loading, so the pointer could dangle; calling through a freed device's vtable jumps to garbage or null.
Fix: captures use only a device the game presented with during the same Draw pass (a Present counter), and the remembered device is cleared when CreateDevice starts. No present in a pass → no capture that tick.
Also added: a crash reporter (unhandled-exception filter, chained) that logs code, EIP as module+offset, registers, [esp] and the call chain; Release builds now produce d3d9.pdb/d3d9.map in build/ (not installed) to map offsets.

### BUG-009 — Headset image looks fisheye and flat: the game drew a wider FOV than declared ✅ fixed (measured + user, run 6)
Sev-2 (comfort, depth) · Stage 1–2 · found PLAYTEST-2 run 4 (2026-10-27)
What: "the image still lacks depth. Feels kinda like fish eye lens." Earlier symptoms with the same cause: mono felt "like looking at a screen"; stereo felt flat.
Measured (run 5, WVP from vertex-shader constants c8–c11, no SetTransform use at all): FovAngle 136.7 at 16:9 drew **146.8 × 124.2°** against a declared 136.7 × 109.5°.
Cause: SCCT's FovAngle is the horizontal FOV of a **4:3** frame, widened for wider images (Hor+): tan(H/2) = tan(FovAngle/2) · aspect / (4/3). The mod set FovAngle to the true horizontal FOV, so every 16:9 frame was ~10° too wide and ~15° too tall, squeezed into the declared frustum.
Fix: `xrmath::GameFovForHorizontal` (unit-tested against the measurement) converts the wanted horizontal FOV to FovAngle for the render aspect, in mono and stereo. Confirm with the probe (c8–c11 should read ~136.7 × 109.5) and in the headset.

### BUG-005 (reopened 2026-10-27) — game slowed to 7–28 fps with the headset off ✅ fixed (run 7)
Seen in PLAYTEST-2 run 6: 7.2 fps before the headset went on, 28.3 fps after it came off (session SYNCHRONIZED, idle thread driving).
Cause: since BUG-007, `TickBegin` took `g_loopMutex` every Draw, and the idle thread holds it through SteamVR's throttled `xrWaitFrame`, so the game queued behind it.
Fix: `TickBegin` checks visibility without the lock and only `try_lock`s; the idle thread never touches a frame the game began. Likely also explains the one-off `xrEndFrame: XR_ERROR_CALL_ORDER_INVALID` at the SYNCHRONIZED→FOCUSED transition.

### BUG-010 — Cutscenes stopped showing in the headset ✅ fixed (run 7)
Sev-2 · Stage 2 · reported 2026-10-27: "cutscenes stopped displaying but they were before"
Cause: BUG-007 moved image capture into the UGameEngine::Draw hook. Bink cutscenes and loading screens are presented outside Draw, so nothing new reached the headset.
Fix: a Present outside Draw (flagged by the Draw hook) runs its own mono headset frame: capture at Present, where the back buffer holds the frame being shown. A proper virtual screen for cutscenes remains Stage 8 (D-006).
User (2026-10-27): "working on the monitor but not on the headset", which matches the cause above.

### BUG-011 — Main menu is "super zoomed in and hard to use" in the headset ✅ fixed
Sev-2 (usability) · Stage 1–2 · reported 2026-10-27
What: in the headset, the main menu fills the whole field of view and is hard to read and use.
Cause: the main menu is itself a level (`menu.EPlayerController0`, `menu.ESam0`, PLAYTEST-1a), so the VR camera override applies to it: first person from the menu's Sam and a 137° stereo frustum, with the menu's 2D UI stretched across that whole frustum.
Plan: the Stage 8 **virtual screen** (a flat quad layer a few metres ahead, at a readable size) for menus, loading screens and cutscenes (also replaces the BUG-010 interim), pulled forward before Stage 3 if the user agrees. Detect menu context by level (`menu.*` controller) and outside-Draw presents; no VR camera override there.
Fix (2026-10-27): virtual screen pulled forward from Stage 8. Screen moments = main menu (controller in level `menu`), in-engine cinematics (`EPlayerController.bInCinematic`) and Presents outside Draw (video/loading). In them the camera hook leaves the game camera and FOV alone and shows Sam, Draw renders once, and the frame goes to an OpenXR quad layer anchored in front of the head's facing direction (yaw only) at `ui.screen_distance_m` (2.5), `ui.screen_width_m` (2.6) wide. It re-anchors after a 0.5 s gap or on F8. Feature `stage2.virtual_screen`. Supersedes the BUG-010 interim (mono at the head).
Confirmed 2026-10-27: "The menu is readable on the floating screen, the cutscene played on it, and starting the level switched back to 3D."

### BUG-012 — Climbing onto objects moves the view up/down abruptly (like BUG-006 was) ✅ fixed (PLAYTEST-4a round 3)
Sev-2 (comfort) · Stage 1–2 · reported 2026-10-27: "climbing objects is like that" (comparing it to the crouch snap before BUG-006) · moved to Stage 4 (traversal comfort: "Ladders, pipes, ledges... comfort fade or tether") at the Stage 3 gate, 2026-10-28
Hypotheses: (a) the climb raises Sam's Location by more than the 150-unit (1.5 m) snap threshold in `SmoothedEyeZ` in one step, so it snaps on purpose; (b) the climb animation moves Location in fast steps that a 120 ms ease can't hide; (c) the climb uses a scripted camera or root motion that bypasses EyeHeight.
Next: log the eye Z per frame whenever it changes faster than a threshold, during a ledge/crate climb; then pick between a longer ease for vertical traversal, a comfort fade (as Stage 4 plans for climbs), or keeping the head level through the animation.

Fix (Stage 4a): the climb-up runs in s_HoistingAboveLedge; during grab/pull-up and climbing states the camera glides to the new eye position and facing (`comfort.traversal_glide_ms` 180) under a tunnel vignette (`comfort.climb_tunnel`). User, round 3: getting onto ladders and crates "worked".

### BUG-013 — Reversing direction with the stick lags while Sam turns around ✅ fixed (quick reverse, PLAYTEST-3d: "Instant now")
Sev-3 · Stage 3 · found PLAYTEST-3a run 1 (2026-10-27)
What: moving opposite to the body's facing takes about a second; Sam plays his turn-around animation first.
Cause: third-person movement rotates the pawn toward the move direction before walking.
Fix: while the stick moves Sam, hold the game's own Strafe button (`PlayerController.bStrafe`), so he keeps facing forward and sidesteps or backpedals directly. Setting `input.strafe_mode` (default on, live). Only while the stick moves, because bStrafe also turns mouse X into strafing.
Real cause (PLAYTEST-3d, measured): Sam's body turns 180° at a fixed native rate (~0.4 s) and walks an arc; bStrafe doesn't stop it. Final fix: `input.quick_reverse` turns the hidden body instantly on >120° reversals while walking.

### BUG-014 — Menu laser: the game's cursor drifts away from the beam's dot ✅ fixed (run 10)
Sev-2 (usability) · Stage 3 · found PLAYTEST-3b runs 5–6 (2026-10-27)
What: the beam and dot work, but the game's green menu cursor sits on the dot only sometimes; elsewhere it's offset by varying amounts.
Cause: the mod can't read the menu cursor (the game recentres the Windows cursor every frame, and the menu keeps its own pointer from raw mouse motion), so it dead-reckons it from raw counts × `ui.pointer_scale`; motion is lost when the cursor meets the menu's bounds (likely a 4:3 area inside the 16:9 window), so the estimate drifts.
Plan: find the menu cursor's real position in memory (hunt 1 failed, see PLAYTEST-3b) and close the loop on it. Fallbacks: re-home when the beam leaves the screen; clamp targets to the menu's real bounds once measured.
Found (hunt 2, 2026-10-27, mod-driven exact nudges + `memprobe raw`/`lin`, confirmed by two monitor photos): the cursor is two int32s at +0xE8/+0xEC of a C++ object with vtable 0x10C86280 (v1.05 exe), in counts 1:1 with raw motion, clamped to 0..client w/h. The menu **draws it at 3 px per count from the client centre**: px = 3(x − w/2) + 50, py = 3(y − h/2) + 48 at 2560×1440 (3 = h/480; the drawn copies are NDC floats in vertex data). So only the middle third of its range is visible, and motion past the visible edge is stored, then has to be undone. The v4 model (1 px/count over the whole window) was wrong, hence the drift. Hunt 1 missed it because hand motion pinned the visible cursor, and its int range was fine but the values weren't sampled consistently.
Fix (pointer v5): a background scan finds the object (vtable match + coordinates in range, must be unique; re-validated every frame, re-scanned at most every 10 s), and the laser target is written into it directly each frame. Dead reckoning remains as the fallback until it's found.
Run 7 (2026-10-27): "Still off". The scan found 0 matches: the object is a **global inside `SplinterCellChaosTheory.WidescreenFix.asi`** (ThirteenAG's Widescreen Fix is installed via dinput8.dll; its `RawInputMouse = 1.0` replaces the menu mouse, which also explains the 4:3 pillarboxed menu and the 3 px/count draw), and the scan only looked at heap memory. Now it scans module data sections only.
Run 8: found and written every frame, but "not interacting at all with the main menu". A memprobe write showed the drawn cursor (NDC floats) doesn't follow a write: the fix forwards its cursor only on mouse motion. Now each new target is written one count short and that count is sent as real motion.
Run 9: "did not react to the pointer and just drifted at the top" (the +1 counts creeping it along). Root cause from the Widescreen Fix source (WinDrv.ixx, GUI.ixx, includes/rawinput.hpp): the number found is the fix's own tally `RawMouseCursorX/Y`, only resynced from the menu when the game sets the mouse position. The menu itself takes raw counts as aMouseX/aMouseY axis input (CauseInputEvent 228/229), **1 count = 1 menu unit** in 640×480 space drawn at h/480 px per unit (3 at 1440p), X clamped to the screen width, Y to 0..495 units. Writes can't move it; only motion can.
Fix (v6): pointer v5's writing is removed; dead reckoning stays, with scale = h/480 (`ui.pointer_scale` 0 = auto) and those bounds. v4's drift came from scale 1.0, a third of the real motion.
Confirmed run 10 (2026-10-27): "On the dot".
Lesson: before hunting memory, check what other mods are loaded and read their source; the Widescreen Fix owned the menu mouse the whole time.

### BUG-015 — In-mission menus (pause, briefing, loadout) are drawn in your face and ignore the controllers ✅ fixed
Sev-2 (usability) · Stage 2–3 · reported 2026-10-28: the pause menu is "so close it's completely unusable"; the mission briefing (DONE) and loadout screens are "very big in front of my face and none of my inputs continue".
Cause: only the main menu (`menu` level), in-engine cinematics and outside-Draw presents counted as screen moments, so in-level menus went through first-person stereo and the laser pointer stayed off.
Measured (memprobe `flags`): paused at a menu, `LevelInfo.Pauser` = the player controller and `PlayerController.bStopRenderWorld` = 1 (also bStopInput); in play all clear.
Fix: either flag makes a screen moment (floating screen, laser pointer, buttons released), checked at PlayerCalcView and live every frame (a paused game may skip PlayerCalcView).
Confirmed 2026-10-28: loadout, briefing and pause menu "All on the screen", laser working.

### BUG-016 — Quick inventory opens (grip) but nothing can be selected → sev-3, real fix in the floating-HUD work
Sev-3 (was 2) · Stage 3 · reported 2026-10-28: "I'm able to pull up the HUD to select a weapon but I can't actually select anything."
Cause: the grip holds the game's QuickInventory key (Ctrl); the game picks an item from mouse movement while it's held, and nothing in VR moves the mouse during play.
Plan: interim, while QuickInventory is held, the turn stick moves the selection (sent as mouse motion) instead of turning. Long term (Stage 8): a 3D wheel in front of you, selected by touching an icon.
Stopgap (2026-10-28): while the quick inventory is held, the dominant stick sends mouse motion (25 counts/tick at full tilt) and turning is suspended. Simulator stage3 checks the key is held and no turn happens.
User (2026-10-28): "Technically yes but it's very awkward, it just makes the right stick control a mouse... save this for when we have motion controls" and build the floating HUD where a held button shows the wheel in the world and the hand selects. Downgraded to sev-3 (works, awkward); doesn't block the Stage 3 gate. The stopgap stays until the hand-select wheel replaces it.
