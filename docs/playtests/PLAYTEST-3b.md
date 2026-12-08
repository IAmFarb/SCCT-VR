# PLAYTEST-3b — Laser pointer in the menus (about 10 minutes, headset)

**What's new:** a virtual mouse and keyboard inside the game (DirectInput hook), because the game ignores Windows cursor moves and outside input (tested: neither moved the menu cursor). On the floating menu screen:
- **Point your right controller** at the screen: the game's menu cursor moves to where you point.
- **Trigger = click** (with a small buzz). **B = back** (Escape).
- In gameplay, **left menu button = pause**.
- Also included, untested: the strafe fix for reversing direction (BUG-013).

The cursor's real position isn't readable, so the mod homes it to the top-left corner when a menu appears, then tracks it. If it lands beside your aim instead of under it, Claude adjusts `ui.pointer_gain` live until it lines up.

## Steps
1. Claude installs. Headset on, launch: the main menu on the floating screen.
2. Point at different menu items; tell Claude whether the cursor follows, and whether it lands under the aim, short of it, or past it.
3. Pull the trigger on a menu item; press B to go back.
4. Start or continue the mission. In the level: push forward and pull back (BUG-013).
5. Press the left menu button: the pause menu. Note whether it shows on the floating screen or across your whole view.

## Pass if
- [ ] Log: `game reads the MOUSE via ...`, `virtual mouse/keyboard ready`, `menu: homing the cursor`
- [ ] Cursor follows the beam and lands under it (after gain tuning)
- [ ] Trigger clicks menu items; B goes back
- [ ] Reversing with the stick is instant
- [ ] Left menu button pauses

## Results
### Run 1 — 2026-10-27
- Pointer maths and controls work: beam hits logged (e.g. `beam (0.475, 0.304)`), trigger read (`trigger 1.00`), deltas sent; profile `/interaction_profiles/oculus/touch_controller` on both hands (family touch)
- [ ] **No cursor in the headset.** The game's own menu pointer is visible on the monitor and moves with the real mouse, but never appears in the headset image
- Log: DirectInput hooks installed, but the game **never called GetDeviceState/GetDeviceData**, so the injected deltas were never consumed (tracked cursor stayed 0,0)
- Separately: while the user types to Claude, the game is minimized and unfocused (it stops reading input), so focus must be on the game during input tests
- Hypotheses: the menu pointer is a D3D hardware cursor (overlaid on the monitor after the frame, so never in our capture); the game reads the mouse through a user32 path (cursor position or raw input), not DirectInput state
- Next build logs D3D SetCursorPosition/ShowCursor/SetCursorProperties, user32 GetCursorPos/GetRawInputData/GetRawInputBuffer/RegisterRawInputDevices/GetAsyncKeyState counts, and focus
### Run 2 (recon) — 2026-10-27
- 5 s windows while moving the mouse over the main menu, game focused: **GetRawInputData 6426 / 5758 / 3066 ...**, GetCursorPos 0, GetRawInputBuffer 0, GetAsyncKeyState ~300; no D3D cursor calls at all
- → The menu pointer is the **Windows cursor**: drawn by the OS on the monitor, never in the game image (hence "no cursor" in the headset). The menu follows standard window mouse messages
- New approach: SetCursorPos to the beam hit (absolute, no tracking), clicks/keys by SendInput from inside the game (same process, focused), and the pointer is drawn into the headset image at the real cursor position
### Run 3 — 2026-10-27 (pointer v2)
- [x] "The mouse follows where I'm pointing and the trigger does work"
- [ ] "I can't hover over anything except the top option on each list": jumping the Windows cursor moves the arrow, but the menu keeps its own pointer built from raw mouse motion, which a SetCursorPos jump doesn't produce, so hover and clicks stay on the top item
- Next (v3): relative SendInput motion (arrives as raw input), closed loop on the game's own SetCursorPos if it uses it, else the Windows cursor; `ui.pointer_gain` = fraction of the gap closed per frame (0.5)
### Run 4 — 2026-10-27 (pointer v3)
- [x] "I can hover and click menu items" (relative raw motion reaches the menu's own pointer)
- [ ] "Sensitivity is waaaay too sensitive ... borderline unusable"
- Log: the game calls SetCursorPos ~60×/s, **always (1280, 720)**: it recentres the Windows cursor every frame (mouse capture). v3 used that as "the pointer", so the loop always saw it at the centre and kept pushing → runaway and overshoot
- Next (v4): dead reckoning. Home to the top-left on each menu moment, then pointer += raw mouse counts (summed in the GetRawInputData hook, real + ours) × `ui.pointer_scale`; send exactly the remaining counts, accounting for in-flight motion. The arrow is drawn in the headset at that estimate. Calibrate the scale live
### Run 5 — 2026-10-27 (pointer v4)
- "There's two mouses on the screen. One white one and a green one, both move at the same exact time but only the green one can click things."
  - Green = the game's own menu cursor (it's in the image when the game is focused); white = the mod's drawn estimate. Same motion, offset → `ui.pointer_scale` needs calibrating
- User request: "a laser pointer coming from my hand and I point it at the screen instead"
- Next: laser beam (thin quad layer from the dominant hand's aim pose to the screen hit, turned towards the eye, `BeamPose`, 3 unit checks) plus a hit dot; the drawn white arrow is off by default (`ui.pointer_draw_arrow`); calibrate the scale until the green cursor sits on the dot
### Run 6 — 2026-10-27 (laser beam), clip 2026-10-27_23-11-25.mp4
- [x] Laser beam and hit dot render and follow the hand (frames 10, 12, 14)
- [ ] The green menu cursor is off from the dot by a **varying** amount (on it in frame 12, just above in frame 10, far right and up in frame 14): dead-reckoning **drift**, not a constant scale. Log at 23:11:40: target x 2417 with estimate stuck at 1860 and raw (0, 0) while 400-count moves were sent, so motion is lost at the menu's edges
- Next: find the menu cursor's real position in memory (`memprobe hunt`) and close the loop on it
### Cursor hunt 1 — 2026-10-27 (memprobe hunt, real mouse)
- Writable floats in (0.0005, 4000) and ints in [1, 4000]: 3,591,016 → up 18,618 → down 2,070 → same 353 → up 25
- Live sampling of the 25 while the cursor moved: none tracked the cursor (fixed screen sizes 1440/3840, scratch memory, a 290–337 jitter). **Not found**
- Likely reasons: the menu (Ubisoft "magma", Flash-like) may keep positions in twips (×20, beyond 4000), 16-bit or double values, or the hand-moved positions weren't distinct enough
- Next hunt: wider ranges plus int16/double kinds; drive the menu cursor by exact counts from the mod (debug setting) instead of by hand; require matching deltas across rounds

## Cursor hunt 2 and pointer v5/v6 (2026-10-27)
- Hunt 2: the mod nudged the cursor by exact counts (`debug.nudge_*`); `memprobe raw` (exact 2-byte cells) and `memprobe lin` (linear fit, any type) found a 1:1 int pair. Two monitor photos showed the drawn cursor at 3 px/count.
- Run 7 (v5, write that pair): the scan missed it; it's a global in `SplinterCellChaosTheory.WidescreenFix.asi`, which is **installed** (ASI loader via dinput8.dll; `RawInputMouse = 1.0`).
- Run 8: found and written, but the menu didn't react. Run 9 (write + 1 count of motion): "drifted at the top".
- The Widescreen Fix source (MIT, ThirteenAG/WidescreenFixesPack) explains it: the pair is the fix's tally; the menu adds raw counts as aMouseX/Y, 1 unit per count in 640×480 space (h/480 px per unit).
- Run 10 (v6, dead reckoning at h/480 px per count): **"On the dot"**. BUG-014 fixed.
