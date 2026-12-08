# PLAYTEST-1 — First time in the headset (about 15 minutes)

## Read this first: comfort rules (the nausea protocol)
- **Stop the moment you feel warm, sweaty, dizzy or queasy.** Take the headset off and tell Claude. Don't push through; it only gets worse and can make you more sensitive for days.
- After stopping, wait **at least an hour** before trying again.
- An early stop is a **sev-1 bug** against whatever was being tested, not a failure on your part. Claude logs it with your description.
- Sit or stand somewhere clear. Keep the mouse and keyboard within reach: in this build you still turn and move with them.

## What you'll see (and what's expected)
- **Flat, not 3D yet.** Both eyes get the same picture. Proper 3D is Stage 2.
- **A window, not full vision.** The game image covers about 100° × 68° in front of you, with black around it. That's this preview's limit; Stage 2 fills your view.
- **The world should stay put when you turn your head.** Looking around should match your real head 1:1, with no lag, swimming or wobble. That's the main thing being tested.
- Sam's body is hidden; you're a floating camera at his eye height.
- **F8 recenters**: press it if "forward" feels off to the side.
- The mouse still turns Sam (your body). Up/down mouse no longer tilts the view; your head does.
- Shots still won't land on the reticle (BUG-004, Stage 6).

## Steps
1. SteamVR running, Steam Frame on and connected over Steam Link.
2. Claude installs the build.
3. Launch the game from the desktop (or from inside SteamVR's desktop view), load the Lighthouse level, get control of Sam.
4. Put the headset on. Press F8 once while looking straight ahead.
5. Try each, and say what you notice:
   1. Stand still; look slowly left/right, up/down; tilt your head side to side.
   2. Look around quickly.
   3. Lean forward/sideways a little (position tracking).
   4. Walk Sam around with the keyboard; turn with the mouse.
   5. Crouch (keyboard).
   6. If convenient: climb something, use a ledge or pipe, do a takedown. Note anything that yanks the view.
6. Take the headset off and quit when done, or as soon as anything feels bad.

## Pass if
- [ ] Log: `session created`, `xrBeginSession: XR_SUCCESS`, `first frame shown in the headset`, `VR view on`
- [ ] Looking around is 1:1: no lag, swimming, drift or wobble
- [ ] Tilting your head tilts the view; nothing else rolls it
- [ ] Leaning moves the view the right amount (scale feels right-ish; flat image makes this approximate)
- [ ] Walking, turning and crouching don't jerk the view
- [ ] No sickness (or, if any, logged with what you were doing)

## Results
_Filled in after the run._

### Results — 2026-10-26 (partial, run 1)
Tester: slick, Steam Frame over Steam Link, SteamVR 2.18.4. Clip: `C:\Users\slick\Videos\framecorder\clips\2026-10-26_21-09-26.mp4` (31 s); frames in `reports/1-headset-*.jpg`.
- [x] Session up: states 4 → 5 (VISIBLE → FOCUSED), back buffer 2560×1440 copied at 1920×1080, `VR recentered`
- [x] **Looking around tracks 1:1 and the world stays put** (user). No lag, swimming or wobble reported
- [x] Game paced at a steady 60 fps while worn (SteamVR rate; sev-4 note: the preferred refresh is 120 Hz)
- [x] HUD, night vision and aim-mode overlay all reach the headset (mono, screen-space)
- [x] No sickness. User: "tracks the movement good but it feels like I'm looking at a screen in the VR headset and not actually there". Expected for a mono, windowed preview → Stage 2 (per-eye render, full FOV)
- Pink vertical stripes: SteamVR play-area boundary (user confirmed), not the mod
- SteamVR draws its own controller models (no action manifest yet → Stage 3)
- [ ] **BUG-005**: the game crawls (1.8–9 fps) while the headset isn't worn or the session isn't VISIBLE. Fix before the next headset session
- [ ] Not yet tested: head tilt, lean, crouch, ledge/pipe/takedown, cutscene, death

### Results — run 1, second clip (2026-10-26_21-16-25.mp4, 31 s)
- [x] **Head tilt**: the horizon tilts with the head (`reports/1-headset-tilt-crouch.jpg`); nothing else rolls the view
- [x] **Crouch and crawling under obstacles**: the view drops to the crouched eye height (EyeHeight 36.5 crouched vs 64 standing, from the log) and stays with Sam under low geometry, with no clipping or yanks seen in the frames
- [x] Steady 60 fps, no warnings or errors in the log
- [ ] Whether the stand↔crouch height change is gradual or a sudden ~27 cm drop: asked the user
- [x] **Ledge climb**: done, no problem reported (user)
- [x] Crouch/stand: "suddenly went up and down" → **BUG-006**
- [ ] Pipe, takedown: not tried; carried to run 2

## Run 2 checklist (after BUG-005/006 fixes)
1. Launch and load the level **before** putting the headset on. The game should run at normal speed on the monitor (BUG-005).
2. Put the headset on: the view takes over within a second or two. F8 to recenter.
3. Crouch and stand a few times: the height should glide, not snap (BUG-006).
4. Take the headset off for ~10 s, then put it back on: the game keeps running normally meanwhile, and the view resumes.
5. A pipe (hand-over-hand or shimmy), and a takedown on a guard (grab from behind, or knock out). Note anything that yanks or spins the view.
6. If convenient: die once (e.g. a fall), and watch a cutscene. Note what the view does.

## Results — run 2, 2026-10-26: PASSED (death and cutscene not tested)
- [x] Game normal on the monitor before the headset went on and while it was off (user). Log: steady 60 fps worn, 78–100 fps while the view was off
- [x] Crouch/stand **glides smoothly** (user): BUG-006 confirmed fixed
- [x] Headset off ~10 s and back on: the game kept running; the view resumed (user). Note: SteamVR stayed VISIBLE (state 4) this time, so the idle-thread path only ran briefly at exit. BUG-005 is fixed but the SYNCHRONIZED case is only lightly exercised
- [x] **Pipe and takedown didn't yank the view** (user)
- [x] No errors or warnings in the log; no discomfort reported
- [ ] Death camera: not tested
- [ ] Cutscene transition: not tested
