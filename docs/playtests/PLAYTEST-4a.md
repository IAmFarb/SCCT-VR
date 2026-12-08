# PLAYTEST-4a — comfort basics and a traversal tour

Build: Stage 4a (comfort overlay, state logging, physical crouch, height offset, controller recenter).
Headset on, standing. Any mission with a ledge, a pipe and a ladder nearby (Lighthouse has all three near the start).

1. **Recenter**: stand straight, look ahead, **long-click the left stick** (hold ~1 s). Small buzz on the left hand; the view should settle with you at Sam's eye height.
2. **Physical crouch**: crouch down for real (knees bent, ~30 cm lower). Sam should crouch; your view goes down only as much as you did. Stand up: Sam stands. A small dip shouldn't trigger it.
3. **Traversal tour** — do each and remember how the view felt:
   - climb onto a crate/low wall (the old BUG-012 snap): the view should dim briefly during the climb-up
   - grab a ledge, shimmy, pull up
   - grab a pipe, shimmy / climb, drop off
   - a ladder up and down
   - a zipline or hand-over-hand if you find one
4. **Vignette** (Claude switches it on for this step; your profile has it off): walk and turn; the edges should darken while moving and clear when you stop.
5. **Height offset** (Claude sets +0.1 m then back): the view should rise 10 cm.

Report: what dimmed, what jumped, anything that felt bad. The log records every move's state.

## Simulator (2026-10-28, headset off)
- Run 1: Sam started crouched (missions start crouched; physical crouch only acts from standing) → crouch checks couldn't apply; walk passed.
- Run 2 (Sam standing): **4/4 PASS** — 40 cm head drop crouched him (64 → 36.5), standing up stood him, a 15 cm dip did nothing, walking with the overlay fine (`docs/playtests/sim/stage4.run1.result.txt`).

## Headset tour (2026-10-28) — results
User: "When going up and down the ladder it only dims for a fraction of the time going up and down. Crouching and standing in real life works but shouldn't need a dimming because someone isn't going to get sick from crouching and standing in real life."
Log (state transitions):
- Crate/wall climb: s_PlayerJumping → **s_HoistingAboveLedge** (0.7–2 s, faded) → walking. This is the BUG-012 snap; no complaint about it this time.
- Ledge: s_GrabbingLedge (0.6 s, faded) → s_Ledge → s_HoistingAboveLedge (2.1 s, faded).
- Ladder: s_GrabbingNarrowLadder (0.8–2.2 s, faded) → **s_NarrowLadder (2–4 s, not faded)** → s_NarrowLadderSlideDown (0.6 s, faded) — hence "a fraction of the time".
- Hand-over-hand: s_GrabbingHandOverHand (faded) → s_HandOverHand / s_HandOverHandFeetUp.
- Physical crouch/stand works (thresholds hit at 0.30 m); each crouch/stand passes through **s_Roll** (~100 ms), which was on the fade list → the unwanted dim.
- Also seen: s_FirstPersonTargeting (aiming), s_PlayerJumping.
Changes: s_Roll off the fade list; sustained climbing (s_NarrowLadder, s_Pipe, s_ZipLine, s_HandOverHand(+FeetUp), s_Rappelling, s_SBRopeClimb) gets a **tunnel vignette** for its whole length (`comfort.climb_tunnel`, 0.8: clear centre, dark edges), not a full fade.
- Vignette (set to 0.7 live for the test): "Edges are darkening" ✓. Height offset +0.1 m live (toggled 4×): "it rose higher" ✓. Both reverted to the slick profile (vignette 0, offset 0).
- Recenter on the left stick (long click) used during the tour (log: two recenters) ✓.

## After the s_Roll/tunnel fix (2026-10-28, clips 2026-10-28_01-24-58 and 01-25-25)
User: "The standing has no dimming but there's a little bit of a jitter when I stand. The ladders get the dimming and the tunnel but honestly might be best to just ditch the whole vision dimming and keep the tunnel vision as a comfort option."
- Stand jitter (cause, by code): at the stand tap the standing-eye hold ended at once, so for the moment Sam was still crouched the camera dipped to his crouched eye, then rose. Fix: the hold lasts until he's up (≤1.5 s).
- Dimming: `comfort.animation_fade` now **off by default**; the short grab/pull-up moves get the tunnel instead (same `comfort.climb_tunnel`, 0.8), so the BUG-012 climb-up is still softened.

## Second headset round (2026-10-28) — results and fixes
User: "When I crouch in real life the view just goes up and down constantly making it unplayable. ... when I get on a ladder it seems to only go up and down the ladder depending if I'm looking at a specific angle. ... no matter what direction I'm facing up goes up the ladder and down goes down ... a weird amount of jerkyness to the animation that pulls me off and on ... Feels like I'm being snapped on and off. Same with climbing onto crates. But the comfort settings did work."
1. **Crouch bounce (sev-1)**: log shows "physical crouch" every 0.5 s. Cause: the stance was judged by EyeHeight < 50, but this session Sam stood at **91.5** and crouched at **64** (earlier 64/36.5) → after each crouch the mod still saw "standing" and tapped Duck again. Fix: `Pawn.bIsCrouched` (camera too); 800 ms settle; runaway guard (3 taps in 3 s pauses it 10 s). Simulator stage4 now checks the stance *holds* (`eye_changed_max`).
2. **Ladder direction**: head-direction steering rotated the stick on the ladder. Fix: steering only in ground states (`IsGroundState`); ladders/pipes/ledges get the raw stick (forward = up). bStrafe also ground-only.
3. **Snap on/off ladders and crates**: the game teleports and turns Sam in one tick. Fix: during grab/pull-up/climbing states (+0.4 s) the camera glides to the new eye position and facing (`comfort.traversal_glide_ms`, 180).
- Simulator stage4 after the fix: **7/7** — one crouch, held 3.5 s with the head down, one stand, held; small dip ignored (docs/playtests/sim/stage4.run2.result.txt).

## Third headset round (2026-10-28)
- Ladder direction (raw stick on ladders): **works**. Glide onto ladders/crates: **works**.
- Physical crouch in the headset: **not tested** (headset battery died) → test first next session.
- New request: "with the ladder it seems to play a sound cue and an animation before gliding onto the ladder. Look into a way to make it happen as soon as you walk over to the ladder."
  Log: s_GrabbingNarrowLadder lasts ~0.8 s from standing and ~2.1 s from crouched (Sam stands first). No reflected ladder-grab anim rate (EPlayerController only has m_BrakeTurn/Start180/End180 AnimRate). Options (4b): (1) speed up Sam's animation only during s_Grabbing* (find the mesh instance's channel rate with a memprobe hunt during a grab); (2) jump the controller to s_NarrowLadder once the grab has positioned him (riskier: alignment). Start with (1).
- **Physical crouch in the headset (2026-10-28, next session): "Steady, works"** — no bounce after the bIsCrouched fix.

## Faster ladder mount/dismount — findings (2026-10-28)
User: the bottom felt faster; "there's still a bit of a delay when I hit the top of the ladder to when I get sent off it"; then "the little pause when I'm getting on the ladder from the top and getting off the top of the ladder ... find and make that faster".
- The 3x game-speed grab never ran: the log says `LevelInfo.TimeDilation NOT found` (SCCT's LevelInfo has no TimeDilation). Reverted (a1c28f9).
- EchelonGameInfo holds traversal tuning (udump with LevelInfo/GameInfo focus): m_grabbingDelay 0.2, m_minInterpolSpeed 200, m_NLUpwardSpeed/DownwardSpeed ±120, m_NLStepSize 32, NL/P/HOH/LG/ZL grabbing speeds/distances/angles, m_RollSpeed, ... Live test with grabbingDelay 0 and minInterpolSpeed 800: **no change** (grab still 0.85 s standing, 2.0–2.1 s crouched or from the top). Restored to 0.2 / 200.
- So the pause is animation time (stand-up, turn-around at the top, grab, top exit inside s_NarrowLadder). The script plays them via EPawn.PlayAnimOnly/LoopAnimOnly/PlayBlend → native PlayAnim, which doesn't pass the ProcessEvent hook, and no anim-rate property is exposed.
- Remaining option: find Sam's skeletal mesh instance and the channel playing the grab/exit animation (EPawn.GetAnimName via ProcessEvent gives the FName to search for), then raise that channel's rate during the ladder moves. Roughly one session of native recon → parked as Stage 4 polish (Q-009).
