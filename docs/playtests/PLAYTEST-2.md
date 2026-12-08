# PLAYTEST-2 — First 3D (about 15 minutes, headset)

**Comfort rules as before:** stop at the first sign of feeling warm, sweaty, dizzy or queasy. Stereo that's slightly wrong (eyes swapped, wrong separation) is a classic eye-strain cause. **If anything looks doubled or makes your eyes work hard, take it off and tell Claude.** That's a bug, not something to push through.

## What's new
- Each eye gets its own picture, from its own position (your IPD: 69.7 mm). Things should have **depth**: near objects pop out, far ones sit back.
- The image is much wider (118° across). Top and bottom are still cut off (black), because the game draws in 16:9 (Q-008).
- The monitor shows the right eye only.
- The HUD (bars, ammo) is the same in both eyes, so it'll look "at infinity", possibly odd against near walls. Proper HUD placement is Stage 8.

## Steps
1. Claude installs the build. SteamVR running, Steam Frame connected.
2. Launch, load the Lighthouse level. Headset on, F8 to recenter.
3. **First impression, 10 seconds, standing still:** does the world look 3D and single (not doubled)? Is your eyes' focus comfortable?
4. Claude can switch to `mono` and back while you watch. A big difference in depth = stereo works.
5. Look at a nearby object (a crate, rock or door) close up, then far away. Does its size feel right? (A door should be door-sized, not dollhouse or giant.)
6. Night vision and thermal (goggle key): do they look right in **both** eyes? Close one eye at a time.
7. Lights and shadows: anything that looks different between the eyes (close one eye at a time)?
8. **Carried from Stage 1:** shoulder swap (if your key does it), and an interrogation if a guard is handy.
9. Walk around a bit. Watch for flicker, swimming or stutter.

## Pass if
- [ ] Log: `UGameEngine::Draw hooked`, `first stereo tick`, `now submitting STEREO frames`
- [ ] The world looks 3D, single, comfortable
- [ ] Sizes feel right
- [ ] Goggles, lights and shadows correct in both eyes
- [ ] No doubling, flicker or eye strain
- [ ] Frame rate holds (log ~60 per eye)

## Results
### Run 1 — 2026-10-26: FAILED → BUG-007
- Log: Draw hooked, stereo ticks at 60/eye (120 presents/s), FOV 118
- User: stereo → "bad eye strain and cross eyed"; switched live to mono → no strain, "some jittering"
- Single-eye mirror frames look normal (`build/clip3`), so the fault was in the pairing → root cause: capture one Draw late (BUG-007)

### Run 2 plan
1. Mono first (already set): jitter gone?
2. Claude switches to stereo live: single, comfortable 3D? **Stop immediately at any strain.**
3. Then the original checklist above.

### Run 2 — 2026-10-26 (BUG-007/008 fixes)
- [x] Level loads (BUG-008 fix holds); crash reporter installed
- [x] Mono: "smooth, no jitter" → BUG-007 mono half confirmed fixed
- [x] Stereo live-switched: STEREO frames 21:57:32–21:58:28 at 60/eye. **"My eyes are comfortable and the stutters are gone"** → BUG-007 stereo half fixed (no more swapped or late images)
- [ ] **"The game doesn't really look 3 dimensional"**. Next: verify the eye separation reaches the renderer (log both passes' cameras) and A/B with `render.ipd_scale` (exaggerated depth at 3 = pipeline OK)
- Log: one `xrEndFrame: XR_ERROR_CALL_ORDER_INVALID` at the SYNCHRONIZED→FOCUSED transition (harmless once; watch)
- [x] **Eye separation verified**: log `separation 6.96 units` at ipd_scale 1 (= IPD 69.6 mm at 100 units/m)
- [x] `render.ipd_scale` 3 → "like a miniature model": the stereo pipeline drives depth. Back to 1
- [ ] Weak depth at 1×: likely causes are the night-vision grain and HUD as flat overlays at infinity in both eyes, 1920-wide images over ~118–137°, and a dark foggy scene. Next: compare with goggles off in a lit spot
- [ ] "Noticeable cut off ... towards the bottom of my fov" → D-008 (tilted, fitted frustum) built; retest

### Run 3 — 2026-10-26 (D-008 fitted frustum)
- [x] Log: `stereo frustum: 136.7 x 109.5 deg, tilted -5.3 deg (full, aspect 1.778)`; steady 60/eye
- [x] **"The bottom of my view is filled now"** (user): D-008 works
- [x] **"With night vision off in a lit spot the 3D looks better"** (user). Supports the night-vision overlay (flat, identical in both eyes) as the main cause of weak depth → goggles item below
- [ ] Remaining: thermal/EMF goggles per eye, shadows/lights per eye, object size (door), sharpness at 137°, shoulder swap, interrogation
- [ ] "Sharpness was definitely lost a little" (137° spread). Also found: copies were downscaled 2560×1440 → 1920×1080 (vr.max_copy_width 1920 since Stage 1). Default is now 2560 (no downscale) and applies live; watch the copy cost in fps. Next options: 4:3 game resolution (Q-008), then rung-1 asymmetric projection or a headset-sized render target

### Run 4 — 2026-10-26 (full-resolution copies)
- User: "Everything seems to work but the image still lacks depth. Feels kinda like fish eye lens." Goggles, shadows/lights, size, shoulder swap and interrogation reported as working ("everything seems to work"); individual items not detailed
- Hypothesis: the game draws a wider FOV than declared (e.g. FovAngle interpreted for 4:3 and widened to 16:9), which squeezes the image → fisheye, small, far, flat. The same mismatch would have existed in mono
- Next: measure the real projection (SetTransform hook, `[proj]` log) against the declared 136.7 × 109.5

### Run 5 — projection measurement (2026-10-27)
- SetTransform: 0 view and 0 projection calls. The renderer is all vertex shaders
- WVP in VS constants: **c8–c11: 146.8 × 124.2° (aspect 1.778)** while 136.7 × 109.5 was declared → BUG-009 (4:3-based FovAngle). Other blocks: c18–c21 156.5° square, c76–c79 91 × 90° (likely shadow/light projectors)

### Run 6 — BUG-009 FOV fix (2026-10-27): PASSED for depth and fisheye
- [x] Log: `horizontal FOV 136.7 -> game FovAngle 124.2`; probe c8–c11 now **136.7 × 109.5** = declared frustum (BUG-009 verified by measurement)
- [x] User: **"The fisheye look is gone and the depth feels right now."**
- [ ] Found: 7–28 fps while the headset was off → BUG-005 reopened (fixed in next build)
- [ ] User: cutscenes no longer display → BUG-010 (fixed in next build)

### Run 7 — 2026-10-27: PASSED → Stage 2 gate
- [x] "The cutscene shows in the headset now" (log: `frame presented outside Draw ... sent to the headset as mono`): BUG-010 fixed
- [x] "The game stayed smooth with the headset off": BUG-005 fixed; no CALL_ORDER_INVALID this run
