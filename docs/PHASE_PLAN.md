# PHASE_PLAN — Splinter Cell: Chaos Theory VR

Mode: agentic
Gate: hard for Stages 0–4, soft from Stage 5

## Status — SCCT-VR — 2026-10-28
Mode: agentic | Gate: hard (Stages 0–4) → soft from Stage 5 | Stage 4 of 10 ✅ gate passed — Stage 5 next

✅ Built and tested   Stage 0 (mod loads, version check, safe mode, live settings, SteamVR reachable, clean uninstall) · 1a: engine object/name tables found, camera code located · 1b: **mod controls the game camera** · 1c: first-person view at Sam's eyes, body hidden, aim-driven turning, world scale 97 units/m · 1d: **headset drives the view 1:1** (mono preview), crouch glides, takedown/ledge/pipe/death don't yank the view · **Stage 2: real 3D** (each eye drawn separately, full field of view, measured-correct FOV, correct depth), cutscenes in the headset · log readable while playing (BUG-001) · **Stage 3: motion controllers** (sticks move where you look, snap/smooth turn, instant reverse, buttons press the game's actions, laser pointer on every menu incl. pause/briefing/loadout, left-handed swap, desktop simulator 13/13) · **Stage 4: comfort** (tunnel vignette on climbs and grabs, motion vignette, height offset, recenter on the stick, physical crouch, instant ladder direction, glide onto ladders and crates, roomscale walking with walls respected, seated play)
🔧 Built, not yet tested   Broken-settings protection (BUG-002, unit-tested)
🚧 In progress   Nothing — Stage 5 (physics hands and grabbing) is next
⬜ Not started   Stages 5–10
❌ Won't be in Phase 1   Multiplayer and co-op (single-player only, by choice) · Physically climbing with your hands: you trigger the game's own climb, ledge and pipe moves instead (tentative, revisit after Stage 4) · Teleport locomotion (breaks stealth triggers; D-012)
❓ Need from you   Go-ahead for Stage 5 (soft gate from here: I keep building and mark untested work)
🐞 Open bugs   2 sev-3 (BUG-004 shots vs reticle → Stage 6; BUG-016 inventory stick stopgap → floating HUD), 1 sev-4 (BUG-003)
▶ Next   Me: Stage 5 brief — hands in the world, grabbing, doors, the goggle pull-down gesture you asked for, and the floating hand-select inventory if it fits. Parked: faster ladder mount (Q-009). Carried: HUD depth and goggle grain (Stage 8), sharpness (Q-008).

## Coverage check (game mechanics vs. stages)

**Covered by the standard stages**
- First-person view through Sam's eyes, head tracking, 3D stereo → Stages 1–2
- Motion controllers, left/right hand swap → Stage 3
- Walking, crouching, smooth/snap turn, comfort vignette → Stage 4
- Grabbing and carrying objects and bodies → Stage 5
- SC-20K and pistol aimed with your hand, reloading → Stage 6
- Sam's body visible when you look down → Stage 7
- Light/sound meter, objectives, subtitles, Bink cutscenes on a virtual screen → Stage 8
- In-VR settings menu → Stage 9

**Needs a game-specific addition** (added to that stage's exit criteria below)
- Stage 1: third-person and over-the-shoulder camera, shoulder swap and scripted cameras all handed over to the head
- Stage 2: night, thermal and EMF goggles render correctly in both eyes
- Stage 4: ladders, pipes, ledges, hand-over-hand, ziplines, split jump, inverted hang, swimming
- Stage 5: door peek and bash by hand, grab and interrogate, hand-to-head goggle flip
- Stage 6: every SC-20K attachment and launcher ammo, pistol OCP, knife and lethal/non-lethal takedowns by gesture, thrown objects
- Stage 8: OPSAT wrist screen, sticky-camera and optic-cable handheld screen, lockpicking and hacking minigames

**Can't be supported in Phase 1**
- Multiplayer and co-op (excluded by choice)
- Climbing by physically grabbing every ledge (animation-driven; Phase 1 triggers the moves)

## Stages

### Stage 0 — Recon and entry *(small)* — hard gate

#### Stage 0 brief
Goal: our code running inside `splintercell3.exe`, writing a log, with safe mode and the exe-hash check, and the game restorable to stock.
Unknowns: does the Ubisoft Connect launch path load a `d3d9.dll` proxy from `System\`? (The 0.1 prototype tried but left no log.) Does SteamVR's 32-bit OpenXR runtime initialise inside the 32-bit game, or do we need the 64-bit helper?
Hypotheses: H1 the exe imports `d3d9.dll` by name, so a proxy in `System\` loads before device creation (rung 3: proxy library the game already loads). H2 `steamxr_win32.json` lets us create an OpenXR instance in-process.
Plan: build a 32-bit `d3d9.dll` proxy that forwards every export to the system d3d9 → log process, exe hash, active OpenXR runtime, D3D device creation → add safe mode (`SCCTVR_SAFE` flag file or `core.safe_mode`) and config validation → try an OpenXR instance (no session yet) and log the result → install/uninstall scripts with a restore check against the D drive backup → decompile `Echelon*.u` and dump the camera/player/HUD class names into TARGET_PROFILE.
Verify: PLAYTEST-0 (flat screen, no headset needed except the runtime check): game launches with the mod, log appears, safe mode launches flat, uninstall restores stock.
Risk: Ubisoft Connect or the exe might verify `System\` contents → if the proxy is refused, stop and record it (no DRM work, per D-rule).

Exit criteria:
- [x] Engine claim verified against evidence (all 14 packages parsed: UE2 v100 / licensee 124)
- [x] Mod loads via `d3d9.dll` proxy, logs to `SCCTVR.log` (PLAYTEST-0 run 1)
- [x] Exe SHA-256 checked; match confirmed in game (mismatch path unit-level only)
- [x] Safe mode: flag file → game runs flat (PLAYTEST-0 run 2)
- [x] Config validation: bad value → warning + default, no crash (unit checks; in game, run 3)
- [x] Config hot-reload (PLAYTEST-0 run 3)
- [x] Active OpenXR runtime detected and logged; 32-bit OpenXR in-process works with the headset connected (H2 confirmed, run 3)
- [x] Feature-flag system reads `config/schema.json`
- [x] Install and uninstall scripts; uninstall restores stock (run 4: whole install, 961 files, matches backup)
- [x] UnrealScript class dump: camera, player, HUD, input candidates recorded (`docs/recon/classes.md`, TARGET_PROFILE)

### Stage 1 — Camera ownership *(medium, high risk)* — hard gate

#### Stage 1 brief
Goal: the game's view comes from Sam's head, with the headset as the only thing that rotates it. Third-person orbit, smoothing, shake and scripted camera moves get neutralised or faded.
Unknowns: where the final view location/rotation is produced each frame (script `PlayerCalcView` vs. native); UObject/UFunction memory layout in this licensee build; the `ProcessEvent` address and vtable slot; Sam's head bone name.
Hypotheses:
- H1 the UE2 globals `GObjObjects` and `GNames` are TArrays in the exe's `.data`, findable by shape: `{ptr, num, max}` where `obj->Index == i` and `names[0] == "None"`.
- H2 the native renderer asks script for the view via the `PlayerCalcView` event (`ProcessEvent`), and `EPlayerController` forwards it to `EPlayerCam.CalcView`. Overriding the out parameters there moves the rendered view and audio, but not aim.
- H3 `ProcessEvent` is UObject vtable slot 1, as in UT2004 headers.
Plan: **1a** read-only reflection: find GNames/GObjects at runtime, log layout, find the camera classes, functions and instances, dump UFunction memory and parameter lists (PLAYTEST-1a, flat, ~5 min) → **1b** hook ProcessEvent (MinHook, D-002), log PlayerCalcView calls and params, then prove the hook by forcing a fixed rotation for one frame → **1c** relocate to the head (first-person `.ini` tweaks for the offset plus head bone), hide the head mesh, kill shake/tilt/hit roll and damping → **1d** OpenXR session + headset pose drives rotation (desktop mirror only; stereo is Stage 2).
Verify: PLAYTEST-1a (flat), PLAYTEST-1 (headset): look around 1:1, no roll, no smoothing, through the cases in the exit list.
Risk: licensee changes to the UObject layout (handled by measuring, not assuming); the camera may be native-side (`CppText` present on EPlayerCam), and then we hook the native function instead.

- [x] View relocated to Sam's eye height (first person); whole body hidden for now (`body.hide_player`; head-only hiding comes with Stage 7) — PLAYTEST-1c
- [x] Over-the-shoulder aim mode, shoulder swap and camera smoothing neutralised: the final rotation is body yaw + head only, so the orbit camera never reaches the view (aim mode seen in PLAYTEST-1 clip 1; shoulder swap not separately tested)
- [x] Head pose applied last (after the game's PlayerCalcView), no roll from game code, no smoothing of head motion. Only the game's stance-height change is eased (BUG-006) — PLAYTEST-1
- [x] Scripted cameras never yank the head: takedown, ledge climb, pipe and death OK in the headset (PLAYTEST-1 runs 1–2). Interrogation not tested. **Cutscene transitions carried to Stage 8** (D-006)
- [x] Mouse acceleration and camera-follow logic decoupled from head orientation (mouse = body yaw only; pitch from the head)
- [x] Looking around is 1:1 at correct world scale (~100 units/m, from Sam's collision height): "tracks the movement good", "the world stays put" (PLAYTEST-1)

### Stage 2 — Stereo rendering *(large, high risk)* — hard gate

#### Stage 2 brief
Goal: each eye gets its own image, rendered from that eye's pose with a frustum that covers that eye's field of view, at a frame rate the headset can hold.
Unknowns: which native function drives one full frame (calls PlayerCalcView, renders, then Presents), and whether it can be called twice per tick; the Steam Frame's per-eye FOV, IPD and recommended resolution; how UE2 builds the projection (FovAngle + viewport aspect, symmetric) and whether an asymmetric frustum is reachable; whether the CPU copy (D-005) can carry 2 images per frame.
Hypotheses:
- H1 a single native "draw the viewport" call (UGameEngine::Draw → UViewport → renderer) runs PlayerCalcView then the scene. Calling it twice per tick, with the eye selected in between, gives true synchronous stereo (ladder rung 3: dual full-scene passes, with per-eye pose).
- H2 a symmetric frustum wide enough to contain each eye's asymmetric FOV, declared as such to the runtime, is geometrically correct (only wastes some pixels). That lets UE2's own symmetric projection stand in for rung 1's per-eye projection until it can be hooked.
- H3 AFR (alternate eyes on alternate frames) is the fallback if H1 fails: the game easily exceeds 2× the headset rate flat (100–170 fps).
Plan: **2a** recon: call chains at PlayerCalcView and Present (stack scan), the GameEngine instance and vtable, per-eye FOV, IPD and resolution from the runtime → **2b** per-eye pose (eye offset applied in PlayerCalcView), image capture per eye, layer with both views; prove with a flat check that left/right differ by the IPD → **2c** double-draw per tick (H1) or AFR (H3), frustum per H2 → **2d** goggles, post-effects and shadows per eye; size check against a door.
Verify: PLAYTEST-2a (flat + log), PLAYTEST-2 (headset): depth, scale, no eye-locked effects; first item: death camera check (carried), then interrogation and shoulder swap (D-006).
Risk: the double draw may advance game time or animation twice (it must render only); the CPU copy may not hold 2× at 60–90 Hz (then D3D9Ex shared surfaces or dgVoodoo2, see D-005).

- [x] Per-eye rendering from the runtime's eye poses: rung 3 (Draw twice per tick, D-007) with a tilted, fitted symmetric frustum (D-008) and the 4:3 FovAngle conversion (BUG-009); the drawn frustum is measured equal to the declared one (136.7 × 109.5°). Rung 1 (asymmetric projection) deferred, see D-009
- [x] Culling is per pass with each pass's own frustum (engine-side); shadows and lights look the same in both eyes (PLAYTEST-2 run 4: "everything seems to work")
- [x] Night, thermal and EMF goggle effects render in both eyes (run 4). Their full-screen grain overlay is identical in both eyes (reads as a pane at infinity, weakens depth) → Stage 8 ambient-effect treatment (D-009)
- [x] No doubled UI or post effects, no eye-swap (BUG-007 fixed). HUD at infinite depth (identical in both eyes) → Stage 8 (D-009)
- [x] Objects feel the right size: eye separation measured 6.96 units = IPD 69.6 mm at 100 units/m; ipd_scale 3 → "miniature model"; after BUG-009 "the depth feels right now"

### Stage 3 — XR runtime, input, desktop simulator *(medium)* — hard gate

#### Stage 3 brief
Goal: both Steam Frame controllers tracked; every game action driven through a named, rebindable action map with dominant/off hand; thumbsticks move and turn Sam; a desktop simulator drives the same code paths.
Unknowns: the Steam Frame's OpenXR interaction-profile path (SteamVR lists `XR_VALVE_frame_controller_interaction`, but it isn't in the vendored OpenXR 1.1.63 headers); how to fire the game's button actions (crouch, jump, use, goggles, weapon select) without faking OS keys; whether "Meta compatibility mode" changes which profile SteamVR reports.
Hypotheses:
- H1 movement and looking go straight into the PlayerController input axes `aForward`, `aStrafe`, `aTurn`, `aLookUp` (and `aFire`/`aAltFire`), set just before the game's PlayerTick each tick, so no OS input is faked.
- H2 the game's button actions are UE2 exec commands bound to keys (User.ini); the engine's own input-event path (or calling the exec functions by name through ProcessEvent) can fire them per action.
- H3 Touch-profile bindings work on the Steam Frame through SteamVR's automatic remap; `xrGetCurrentInteractionProfile` reveals the native path for direct bindings.
Plan: **3a** action set + action spaces (grip/aim pose per hand), suggested bindings for Touch, generic and (guessed) Valve Frame paths; log the current interaction profile and every action's state; hands drawn nowhere yet (Stage 5), just logged → **3b** locomotion axes into `aForward`/`aStrafe`, turning (snap/smooth per comfort settings) into body yaw; dominant/off hand swap → **3c** button actions via the game's exec path (recon: User.ini bindings, exec function names) → **3d** desktop simulator (`src/sim/`): keyboard/mouse drive head and hand poses through the same code → **3e** haptics `pulse(hand, strength, duration)`.
Verify: PLAYTEST-3a (log only), PLAYTEST-3 (headset): walk, turn and crouch with the sticks, swap hands, rebind one action.
Risk: Steam Frame quirks (no documented profile path, Meta compatibility mode); the game's own input still running alongside (mouse and keyboard must keep working as a fallback).

- [x] OpenXR session on SteamVR; Steam Frame controllers detected and bound (Touch profile via SteamVR, PLAYTEST-3a)
- [x] Action map with defaults for all families in `config/bindings.json`; all rebindable (sticks PLAYTEST-3a, menu laser PLAYTEST-3b run 10, buttons PLAYTEST-3c)
- [x] Dominant/off hand abstraction; left-handed swap works end to end (PLAYTEST-3d)
- [x] Desktop simulator drives the same code paths (`src/sim/`, scripted runs `docs/playtests/sim/`; stage3 13/13, run 3)
- [x] Haptics `pulse(hand, strength, duration)` (built; used on snap turn and menu clicks)

### Stage 4 — Locomotion and comfort *(medium)* — hard gate

#### Stage 4 brief
Goal: every way Sam moves is comfortable in the headset; comfort options work live; seated and standing both playable.
Known: stick locomotion, head/controller direction, snap/smooth turn and instant reverse are done (Stage 3). The camera is Sam's eye plus the tracked head offset from the recenter point, so seated vs standing is already relative. EPlayerController's script state names every traversal move (recon: s_PlayerWalking, s_Ledge, s_GrabbingLedge, s_HoistingAboveLedge, s_Pipe, s_GrabbingPipe, s_PipeSlideDown, s_HandOverHand(+FeetUp), s_NarrowLadder(+SlideDown), s_ZipLine, s_Split, s_Rappelling, s_Fence, s_Roll, s_Poutre, s_NarrowGap, s_SideToWall, s_Carry…); it's readable live (StateFrame +0xC → StateNode +0x1C). **No swimming state exists** in this game → swimming is N/A.
Unknowns: which states actually cause the climb snap (BUG-012) and other sudden view moves; whether a teleport can move Sam safely in a stealth game; how the roomscale head offset should interact with walls (today the head can lean through geometry).
Hypotheses:
- H1 short scripted transitions (Grabbing*, HoistingAboveLedge, Roll, Fence) are where the view jumps; a quick dim during exactly those states (comfort.animation_fade) hides them, and sustained states keep normal head tracking.
- H2 physical crouch: when the head drops > ~0.3 m below the standing recenter height, tapping the game's Duck and holding the camera at the standing eye height (so the real head drop is the only drop) feels natural.
- H3 a view-space quad layer (black, alpha by angle) gives a vignette and a fade with no cost to the game's frame.
Plan: **4a** controller-state tracking and logging, comfort overlay (vignette scaled by stick motion/turning; fade during transitions), height offset, recenter on the controller (left stick long-click), physical crouch (standing mode) → PLAYTEST-4a traversal tour → **4b** tune per-state handling from the log (BUG-012), teleport decision, roomscale/wall handling → **4c** simulator script stage4, all toggles live, gate. **4b also**: quicker ladder mount (user: "make it happen as soon as you walk over to the ladder"; grab anim 0.8–2.1 s).
Verify: PLAYTEST-4a (headset): a ledge, a pipe, a ladder, a zipline if reachable, a crate climb; vignette on/off; physical crouch; recenter. Simulator stage4 runs the toggles.
Risk: fades during frequent moves feel worse than the snap (keep it per-state and switchable); physical crouch double-triggering with the stick-click crouch.
- [x] Smooth locomotion (head or controller direction), snap and smooth turn (Stage 3); teleport deliberately left out (D-012)
- [x] Physical crouch drives Sam's crouch (PLAYTEST-4a: "Steady, works"); walking speed maps to the game's sneak speeds (stick deflection, the game's own analog walk/run)
- [x] Ladders, pipes, ledges, hand-over-hand, ziplines, split jump, inverted hang: the game's animation plays under a tunnel vignette with a camera glide onto and off it (D-011). Headset-tested: ladder, ledge, hand-over-hand, crate climb-up. Pipes, ziplines, split jump, inverted hang share the state-based handling but aren't individually tested yet (not near the test spot) → watch for them in later playtests. Faster ladder mount: Q-009.
- [x] Swimming: N/A — the game has no swimming state (recon, Stage 4 brief)
- [x] Vignette, height offset, recenter, seated and standing all work live (PLAYTEST-4a, 4b)
- [x] Roomscale/collision mismatch handled and documented: view = world anchor + tracked head, Sam walks after it, view held within 0.35 m of his body so it never enters walls (PLAYTEST-4b: "Smooth now"; walls and seated fine)

### Stage 5 — Physics hands and grabbing *(medium)* — soft gate

#### Stage 5 brief
Goal: your hands act in the world: gestures for gear, touching doors/switches, picking things up; plus the user's own motion-control list.
Known: both hands' grip/aim poses arrive every frame (Stage 3); the game's actions are reachable as keys (Stage 3c); EGoggle has states GoggleUp/GoggleDown and CurrentMode (recon); Sam's body is hidden, so there are no in-world hands yet.
Unknowns: whether the mod can call the engine's native functions (line traces, spawning an actor for a visible hand) through ProcessEvent without crashing; how SCCT's doors, switches and pickups are triggered (they're "Interaction" prompts on objects, probably EInteractObj subclasses); whether grabbing can move objects or only trigger the game's own pickup.
Hypotheses:
- H1 gestures that only need hand-vs-head geometry and a key press (goggles) are safe and immediate.
- H2 doors/switches/keypads can be triggered "by touch" by detecting the hand near the interaction prompt's object and pressing the game's Interaction, keeping the game's own animation (no physics needed).
- H3 native calls via ProcessEvent work in UE2 for simple natives (FastTrace); verify with one guarded call before building on it.
Plan: **5a** goggle pull-down / push-up gesture (user request) → **5b** recon: native call test, interaction objects, what a "hand" can be in the world → **5c** touch-to-interact (doors, switches, keypads) → **5d** floating hand-select inventory (user request; replaces BUG-016's stick stopgap) → **5e** grab/carry/throw where the game allows → **5f** hand traversal (user, 2026-10-29; before Stage 6).
Verify: PLAYTEST-5a (goggle gesture in the headset); simulator scripts per item.
Risk: false gesture triggers when reaching up (mitigated by state-aware direction, a zone close in front of the face, and a cooldown); native calls crashing the game (guarded, behind a feature flag).
- [ ] Hands collide with the world, recover when stuck
- [ ] Pick up and throw objects (bottles, cans) with tracked velocity
- [ ] Grab and carry bodies; grab and interrogate NPCs
- [ ] Doors, switches and keypads by touch; door peek and door bash by hand. **Door bash** (user, 2026-10-29): make a fist (hold grip on the dominant hand) and punch the door = the game's door bash (recon its interaction menu entry / state first; needs a punch speed threshold so a slow push isn't a bash, and the gripped hand isn't taken by touch-to-interact)
- [ ] Goggle flip gesture (hand to forehead); cycles night/thermal/EMF
- [ ] User (2026-10-28) wants specific actions mapped to motions: collect their list at the start of this stage. First one: **night vision by reaching just above your view and pulling down** (like lowering the goggles), instead of a button
- [ ] **5f hand traversal** (user, 2026-10-29: "shouldn't we have stuff like ladders, pipes, hugging walls, and just climbing with hands and shimmying?"). The game's moves stay its own animations; the hands replace the stick: ladders = grip a rung and pull down hand over hand (push up to descend; fold in Q-009 ladder speed); ledges and hanging pipes = grip and pull sideways to shimmy, both hands pull down to climb over; vertical pipes = hand-over-hand pull; wall hugging = flat hand on the wall to press against it, slide along, let go to step off; zip lines = grip overhead to hang, release to drop.
- [ ] **Pipe takedowns in VR** (user, 2026-10-29: "when working on pipes there are specific take downs Sam can do when hanging from a pipe and I wanna work on that to have some kinda takedown in VR"). Hanging from a pipe above a guard, Sam has his own takedowns (drop on him, grab him from above). Give them a VR motion, e.g. reach down and grab the guard, or let go and drop onto him: recon the game's states and interactions for these first. Ties in with Stage 6C takedown gestures.
- [ ] **Later: cut the animation pauses** (user, 2026-10-30: "make this a note for later"; see PLAYTEST-5g/5h). Speed up (or skip into) the grab animations so they feel snappy: the guard grab (both Sam and the guard, kept in sync), ladder mounts (2.1 s from the top), pipe and ledge grabs, pull-ups, turn-rounds on pipes/walls. v13 tried Actor.SetAnimRate through ProcessEvent and the game ignored it; it needs the native-call bridge built for Sam's gloves (a crafted bytecode frame to the exec function). Speed-up first (keeps everything in order), skip-ahead if needed.
- [ ] **Sam's gloves on the player's hands** (user, 2026-10-30: "giving the player Sam's gloves"; pulled forward from Stage 7). Sam's own model through the engine's bone controls (SetBoneScale / SetBoneLocation / SetBoneRotation / SetBoneChainTarget, GetBoneCoords): show his body in first person with the head scaled away, arms reaching to the controllers. Needs the native-call bridge first.

### Stage 6 — Weapons and combat *(large)* — soft gate
- [ ] 6A holsters: SC-20K shoulder, pistol hip, knife chest, gadgets belt; calibrated in menu. **Started (v22, 2026-11-02, user: "make a model of sams guns that I can grab off my body and actually work and are designed with manual reloads in mind ... separate models for when these hands are holding the guns ... SC-20K support 2 handed handling")**: the mod's own models (render/gun_models: SC pistol with suppressor, SC-20K bullpup with scope; magazines separate), pistol on the dominant thigh, SC-20K across the back (grip over the dominant shoulder), grip to draw, let go to holster; holding poses on the gloves; SC-20K two-handed by its front module (weapons/). Untested.
- [ ] 6A-next: the game's own weapon follows (select the pistol / SC-20K when drawn, holster when put back): recon of how Sam's inventory selects them.
- [ ] 6B guns: aim from hand, recoil in hands, two-handed SC-20K, manual and arcade reload, OCP on pistol
  - Firing where the gun points: the shot follows the controller's rotation; recon whether the game traces from Sam's view or his weapon, then aim the controller (Sam's aim) along the held gun's barrel while it's drawn.
  - Manual reload (designed in: the magazines are separate parts): eject (button), pull a fresh one from a belt pouch, seat it in the grip (pistol) or behind the grip (SC-20K), the game's reload with its ammo count.
- [ ] SC-20K attachments: sniper (scope view), shotgun, foregrip, launcher with airfoil, sticky shocker, sticky camera, smoke, gas, EMP
- [ ] 6C knife melee by swing; lethal/non-lethal takedown gestures (pipe takedowns: see Stage 5f); thrown grenades and objects
- [ ] **Grab takedowns by hand** (user, 2026-10-29: "when you grab people your left hand gets forced where Sam's hand is during grab animations but your right hand is free and you hold grip and either punch them in the head to knock them out or you can grab your knife and stab them to kill them"). While holding a guard (s_Grab...): the left hand shows locked to Sam's grabbing hand, the right is free. Same for left-handed players, not mirrored (user: the guard's position would make the mirror "way too awkward"); an exception to "everything works with either hand". Grip + punch to the guard's head = the game's non-lethal knockout; draw the knife (6A chest holster) and stab = the lethal takedown. Recon the game's grab takedown options (likely the interaction menu entries in s_Grab) first; the locked hand needs Sam's hand bone position (Stage 7 IK work).
- [ ] 6D gadgets: OCP, optic cable, lockpick, hacking, flares/chemlights
- [ ] Everything works with either hand

### Stage 7 — Full-body IK *(large)* — soft gate
- [ ] Sam's skeleton retargeted to head and hands; legs blend with the game's locomotion
- [ ] Calibration flow (height, arm span); mirror/body view
- [ ] Inverted hang, split jump and climbing poses don't break the body

### Stage 8 — HUD, UI, cutscenes, audio *(medium)* — soft gate
- [ ] UI inventory in `config/manifest.json`, every element typed
- [ ] Light/sound meter and ammo body- or weapon-anchored; objectives and subtitles readable
- [ ] OPSAT as a wrist screen; sticky-camera and optic-cable feeds as a handheld screen
- [ ] Quick inventory as a 3D wheel standing out in front of you: hold a button, it floats in the world, your hand touches an icon to select the weapon or gadget (user, 2026-10-28; replaces the BUG-016 stick stopgap; can be pulled forward to Stage 5 once hands are tracked in the world)
- [ ] Lockpicking and hacking minigames playable in front of you with controllers
- [ ] Bink cutscenes and loading screens on a virtual screen
- [ ] Controller-matched prompts (text substitution in all shipped languages)
- [ ] Audio listener follows the head
- [ ] Layout mode moves and saves every anchored element

### Stage 9 — In-VR settings menu *(medium)* — soft gate
- [ ] **9a VR SETTINGS on the main menu** (user, 2026-11-15: "in the style of the rest of the interactable options in the
  main menu. Same font and colors and sounds ... comfort settings, an option to reset height, and ... where the HUD
  elements are on your wrists and what wrists they're on"). Built: the mod draws an entry onto the game's main-menu frame
  (the menu is Magma/Flash, nothing can be added to it) in the game's titre_*_integration.pcx lettering and pause-menu
  colours; pages Comfort / Height / Wrist HUD; the game's own menu sounds learnt from its DirectSound buffers
  (SCCTVR\menu_sounds). Headset check pending: entry position against the real main menu (menu_dump*.bmp saved for
  lining it up), whether the sounds are learnt, height reset, wrist switching.
  9b: the entry is a sixth button under EXIT in the game's own column (the menu is a 4:3 picture in the middle of the
  screen - menu_dump.bmp; the entry had been in the black beside it) and the pages sit inside that picture; also on the
  in-mission (pause) menu (placed low in the same column; pause_dump.bmp saved to line it up). The first headset run
  learnt no menu sounds (0 DirectSound plays on the main menu - DARE likely mixes into one stream): open.
- [ ] Every schema entry in the menu; every feature flag toggleable; changes live and persistent
- [ ] Profiles (comfort-first default + the user's smooth-turn profile)
- [x] Reachable by binding and a "VR SETTINGS" entry on the game's pause menu (9b)
- [ ] Reset per section and reset all
- [ ] **Hand placement on held items** (user, 2026-11-07: "when we're doing the VR settings in the game ... have something so
  the player can freely adjust where their hands should be on weapons like I can"). The in-game adjustment already exists
  (hold the off hand's X with an item in hand: it freezes; place the hand; tap X: saved - pistol, SC-20K and its front grip
  (weapons.adjust_*, weapons.foregrip_*_cm), knife (body.knife_*)). The settings menu should present it to every player:
  a "Hand placement" page that names the item in hand, walks through freeze / place / save, and has a reset per item.

### Stage 10 — Sweep and package *(medium)* — soft gate
- [ ] Opening missions played end to end; bug log cleared to sev-3 or better
- [ ] Left-handed and seated play confirmed across Stages 4–9
- [ ] Simulator regression suite green
- [ ] `dist/`: installer, uninstall that restores stock, README with controls per controller family, credits and licenses
- [ ] **Bullets out of the barrel** (user, 2026-11-03: "adding it so bullets come out of where the barrel is pointing"; "where the red dot is aimed your bullet lands"). Recon next, with the game running: EchelonIngredient/Echelon script functions GetFireStart and GetFireDirection (owners, parameters, bytecode, what they read: controller rotation, camera, target). Then redirect them to the held gun's muzzle and barrel line (the red dot already marks it). The SCCT Versus VR mod steers the game's aim toward the controller ray, a fallback.
- [ ] **Manual reload with a hip pouch** (user, 2026-11-03: "having a button drop the magazine from the pistol and the rifle and an ammo pouch on the players left hip that gives them more clips"). Design:
  - A button on the gun hand ejects the magazine: the gun's clip ammo goes to 0 (the rounds return to the reserve, like the game's own reload), and a magazine model drops and falls.
  - Grip at the left hip pouch draws a fresh magazine in that hand (only if reserve ammo remains).
  - Bring it to the magazine well (the pistol grip's bottom; the SC-20K's well behind the grip, its bone tagF2000Mag) to seat it: then the game's own reload (ammo bookkeeping, sounds) runs, with its animation pause cut.
  - Recon with the game running, in the same session as the bullets:
    - EFn7 / EF2000 ammo fields (clip, reserve);
    - the reload function or state;
    - whether the magazine is a separate mesh or bone (tagF2000Mag, tagF2000MagSwitch, tagF2000MagRight are bones on Sam);
    - a magazine static mesh to draw (else the game's ammo pickup mesh).
  - Reference: the SCCT Versus VR mod's reload gesture (off hand to the magazine zone, 1.4x radius to re-arm, 1 s apart).
  - Sounds (user, 2026-11-03: "note the sounds that play when Sam reloads, try syncing those up with the actions the player is performing"): find the reload sound cues the game plays (likely separate mag-out / mag-in / slide or bolt sounds, triggered by animation notifies during Sam's reload). Play each one at the matching hand action instead of on the animation's timing:
    - mag-out when the eject button drops it;
    - mag-in when the fresh magazine seats;
    - the slide or charging handle when the gun is readied, if the game has that sound.
    Recon: the reload animation's notifies, or the sound objects and the function that plays them (e.g. PlaySound on the weapon).
- [ ] **Later: zero-copy frames to the headset** (user, 2026-11-03: "lets maybe try that later").
  - Measured cost of the current path, per eye: GetRenderTargetData read-back about 3 ms, upload 0.6 ms. That's about
    7 ms of the 16.7 ms frame at 60 fps, and about 13 ms at the headset's 2644x2644.
  - Overlapping the copies within a frame gained nothing; the cost is the transfer itself.
  - The mod's own game logic costs 0.04 ms.
  - The fix: a D3D9Ex device, with the game's render targets shared with the D3D11/OpenXR side.
  - What that needs: the D3DPOOL_MANAGED resources the game creates (Sam's body vertex buffer is one) converted to
    DEFAULT plus re-uploads, since D3D9Ex refuses MANAGED.
  - Unlocks: headset resolution and 100 fps together.
