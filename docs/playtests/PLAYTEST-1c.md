# PLAYTEST-1c — First person through Sam's eyes (about 10 minutes, no headset)

**What we're testing:** the camera placed at Sam's eye height instead of behind him, using his position and eye height read live from the game. This is a rough first pass: **you will probably see the inside of Sam's head or his body** around the edges, because hiding his head is the next step. That's expected, not a bug.

The log also measures Sam's size, which settles the world scale (how many game units make a metre).

## Steps
1. Claude installs the build.
2. You: launch, load the Lighthouse level, get control of Sam.
3. Tell Claude "in level". Claude checks the measurements in the log, then switches modes one at a time:

| Mode | What you should see |
|---|---|
| `first_person` | View from roughly Sam's eye height, looking where the normal camera looks. Walk around: the view should move with Sam, not trail behind him. Bits of Sam's head or body may block the view |
| `first_person_aim` | Same, but the view direction comes from the aim direction instead of the orbit camera. Should feel more direct: no camera lag or sway when you turn |
| `off` | Back to the normal third-person camera |

4. In each first-person mode, please try: walk, crouch, turn quickly, look up and down. Tell Claude what feels wrong (eye too high or low, view lagging, shaking, tilting).
5. Quit.

Pass if:
- [ ] Log: a `UProperty layout` line and an `offsets` line with all six offsets found
- [ ] Log: a `pawn ESam0: CollisionHeight ...` line (world scale)
- [ ] `first_person` puts the view at about Sam's eye height and it moves with him
- [ ] `first_person_aim` turns without lag or sway
- [ ] `off` restores the normal camera; no crash

## Results
_Filled in after the run._

## Results — run 1, 2026-10-26 (partial)
- First launch: property layout not found. SCCT packs ArrayDim/ElementSize into one dword (0x000C0001). Diagnosed live with `memprobe` (no restart); fixed.
- Second launch: `UProperty layout ... (packed 16-bit), Offset +0x44`; all six offsets found.
- [x] World scale: CollisionHeight 87.5 → **97 units/m** (log) — confirmed
- [x] `first_person`: view at Sam's eye height and moves with him (user). EyeHeight follows stance (36.5 crouched, 64 standing). Parts of Sam's head and body block the view (expected)
- [x] `first_person_aim`: "aiming feels snappy" (user). No lag or sway
- [ ] Shots don't land on the reticle → BUG-004 (expected; Stage 6)
- Next build hides Sam in first person (`body.hide_player`): retest

## Results — run 2, 2026-10-26: PASSED
- [x] `Actor.bHidden: word +0x30 bit 0x80` found
- [x] `first_person_aim` with `body.hide_player`: Sam hidden, view clear (user)
- [x] `off`: normal third-person camera, Sam visible again (user)
- Open: BUG-004 (reticle vs. shots) is deferred to Stage 6. Not yet exercised: ledges, pipes, takedowns, cutscenes and death in first person (Stage 1 exit list → PLAYTEST-1 with the headset)
