# Desktop simulator scripts

The simulator (`src/sim/`) stands in for the headset: the head, both hands and their buttons come from a script, through the same code the real controllers use (camera, movement, buttons, laser pointer). The monitor shows the mod's first-person view; nothing goes to the headset.

## Running one
1. Start the game and load into a level (any checkpoint). Keep the game window focused: buttons and the laser send real input.
2. In `SCCTVR\user.json` set `"sim.enabled": true`, then `"sim.script": "stage3"` (the name of a file here). It starts at once; set it back to `"off"` to run it again.
3. Results: `PASS`/`FAIL` lines in `SCCTVR.log` (`[sim]`) and `SCCTVR\sim\<name>.result.txt`.
4. Set `"sim.enabled": false` to go back to the headset.

`scripts/install.ps1` copies these files to `SCCTVR\sim\`. Each stage keeps one script; all of them run before every gate (regression suite).

## Format
```json
{ "name": "stage3",
  "steps": [
    { "t": 0.5, "note": "walk forward", "left": { "stick": [0, 1] }, "mark": true },
    { "t": 2.5, "check": { "moved_min_m": 0.5 } } ] }
```
- `t`: seconds from the start; steps run in order and each one keeps everything earlier steps set.
- `head`: `{ "pos": [x, y, z], "ypr": [yaw, pitch, roll] }`, metres and degrees in headset space (y up, −z forward; yaw left-positive).
- `left` / `right`: a pose like `head` (the hand points along its −z), plus `stick` [x, y], `trigger` and `grip` 0–1, `click` (stick), `a` (A/X), `b` (B/Y), `menu`.
- `mark`: remember the game state here; `moved_*` and `turned_*` measure from the last mark.
- `check` (all must pass):
  - `moved_min_m` / `moved_max_m`: how far Sam moved since the mark, metres
  - `turned_min_deg` / `turned_max_deg`: how far he turned since the mark
  - `eye_below` / `eye_above`: his eye height in game units (64 standing, 36.5 crouched)
  - `eye_changed_min`: eye height changed by at least this much since the mark (crouch or stand, from either pose)
  - `eye_changed_max`: eye height changed by at most this much since the mark (stance held, no bouncing)
  - `screen`: whether a menu or cinematic is on the floating screen
  - `goggles_down`: whether Sam's goggles are down (Stage 5a gesture)
  - `buttons_down` / `buttons_up`: actions whose game key is held, or not held
