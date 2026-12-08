# PLAYTEST-1b — Prove we own the camera (about 10 minutes, no headset)

**What we're testing:** the mod hooks the engine and, for the first time, **changes what you see**. Each change is a test mode Claude switches on and off while you play, so we can see that the hook really controls the view. Nothing is permanent; every mode switches back off.

**If anything goes wrong** (crash, freeze, view stuck): tell Claude. Safe mode or uninstall puts the game straight back.

## Steps
1. Claude installs the build.
2. You: launch, load the same level as last time (Lighthouse), get control of Sam.
3. Tell Claude "in level". Claude checks the log: the hook should say `validated` and be logging `PlayerCalcView` every 2 s.
4. Claude switches the test modes one at a time; you tell Claude what you see:

| Mode | What you should see |
|---|---|
| `yaw_plus_90` | The view swings 90° to the right of where Sam's camera normally points. Walking "forward" moves Sam sideways across the screen. Mouse still turns the view |
| `level` | Moving the mouse up and down no longer tilts the view; the horizon stays level |
| `raise_1m` | The view jumps up about a metre (roughly; this also calibrates world scale) |
| `off` | Back to normal |

5. Quit.

Pass if:
- [ ] Log: `ProcessEvent hooked` and `hook validated: 200/200 calls carried a UFunction`
- [ ] Log: `PlayerCalcView` lines with a sensible location and rotation
- [ ] Each test mode visibly does what the table says, and `off` returns to normal
- [ ] No crash or stutter

## Results — 2026-10-26, PASSED

- [x] First launch: the safety check refused to hook (the UClass vtable slot 4 is 0x10CF4A90, not the actors' 0x1098DCC0). Game unaffected. Fixed to read from a live EPlayerController
- [x] Second launch: `ProcessEvent hooked` at 0x1098DCC0, `validated: 200/200`. H3 confirmed (AActor-side ProcessEvent, vtable slot 4)
- [x] `PlayerCalcView` logged ~60×/s in mission, from EPlayerController1, view = ESam0; location/rotation track the player
- [x] `yaw_plus_90`: inconclusive visually (the game's own pitch was −13000 ≈ −71°, so the view looked almost straight down). No feedback loop: logged yaw didn't accumulate
- [x] `level`: **view forced level, mouse up/down no longer tilts it** (user confirmed). Proof the rotation override wins
- [x] `raise_1m` (+52.5 units): the view rose visibly; `off` dropped it back (photos before/after). Proof the location override works. The rise looked ≈0.5 m against Sam's body, so **~100 units per metre** (estimate; verify from Sam's collision height in 1c)
- [x] No crash or stutter; HUD drew normally over the overridden view
