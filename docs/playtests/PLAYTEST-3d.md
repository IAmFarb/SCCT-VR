# PLAYTEST-3d — Stage 3 check run (2026-10-28)

Builds: 8db26bc (BUG-015 in-mission menus), settings switched live via user.json.

| Check | Result |
|---|---|
| In-mission menus (loadout, briefing, pause) on the floating screen with the laser | "All on the screen" (BUG-015 fixed) |
| Backpedal (strafe hold, BUG-013) | Slow pull-back: no pause. Fast forward→back flick: "a slight pause" → strafe now held 350 ms past the stick (built, not yet tested) |
| Movement follows the head (now the slick profile default, user request) | "HMD movement felt good" |
| Snap turn | Works |
| Left-handed swap (sticks, buttons, laser hand) | Works |

Measured for BUG-015 (memprobe `flags`): paused at a menu, LevelInfo.Pauser = player controller, bStopRenderWorld = 1, bStopInput = 1; in play all clear. Controller name changes per load (EPlayerController1, 2, ...).
Settings restored afterwards: smooth turn, right-handed.

## Simulator run 1 (2026-10-28, headset off)
`sim.script = stage3`: 8 passed, 2 failed (`docs/playtests/sim/stage3.run1.result.txt`). Walk 3.9 m, head-direction walk 3.6 m, turn 120°, night vision key held and released, pause menu opened on the floating screen and closed with B.
The 2 failures were the script's: Sam started crouched, so the first click stood him up (eye 64) and the second crouched him (36.5); crouch itself works. The checks now measure a change of eye height from a mark (`eye_changed_min`), which works from either pose.

## Fast-reverse pause, measured (2026-10-28)
User after the 350 ms Strafe grace: "Still a pause". Simulator `reverse` + `memprobe watch` (pawn position/yaw at 100 Hz; `docs/playtests/logs/reverse-watch-2026-10-28.txt`):
- On a full-speed flip, Sam's **body yaw turns 180° in ~0.4 s** (~470°/s, fixed native rate) and he walks an arc along his facing; the same at walking speed. bStrafe reads 1 but doesn't stop it (the game likely rebuilds it from the keyboard). Velocity in Actor.Velocity is not what moves him (constant 220).
- `RotationRate`/`DesiredRotation` aren't exposed in this build; EPlayerController.m_turnMul (0.5) doesn't change the rate (tested at 10).
- Controller script state while walking: `s_PlayerWalking` (UObject StateFrame +0xC → StateNode +0x1C).
Fix: `input.quick_reverse` (default on). On a >120° reversal while the controller is in `s_PlayerWalking` and the pawn is PHYS_Walking, the mod sets the pawn's yaw to the new direction at once (body hidden, view follows the head). Not yet tested.

## Quick reverse and simulator run 2 (2026-10-28, headset off)
- `reverse` + `memprobe watch` (`docs/playtests/logs/reverse-watch-quick-2026-10-28.txt`): on both flips (run and walk) the pawn's yaw switches 180° in one tick and he heads straight back at full speed; no arc. (The sideways drift just before the run flip is a wall slide.)
- `stage3`: **10 passed, 0 failed** (`docs/playtests/sim/stage3.run2.result.txt`).
- Still to confirm in the headset: quick reverse feels instant.
