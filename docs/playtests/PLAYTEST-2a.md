# PLAYTEST-2a — Map the frame (about 3 minutes)

**What we're testing:** nothing visible changes. This build only records information for stereo:
1. which of the game's functions draw one frame (logged when the camera is asked for and when the frame is shown), and
2. the Steam Frame's exact per-eye field of view, eye spacing (IPD) and recommended resolution.

## Steps
1. Steam Frame connected over Steam Link, SteamVR running.
2. Claude installs the build.
3. You: launch the game, wait at the main menu ~10 s, then load the Lighthouse level and get control of Sam.
4. Put the headset on for a few seconds (the eye measurements are taken on the first headset frame), then take it off.
5. Tell Claude "done". You can stay in the game or quit.

Pass if:
- [ ] Log: `engine object ... GameEngine` with its vtable
- [ ] Log: `stack` lines for `PlayerCalcView by EPlayerController0` (menu) and `...1` (level), and two `Present` lines
- [ ] Log: `eye 0` / `eye 1` FOV lines and an `IPD` line
- [ ] Game behaves exactly as in PLAYTEST-1

## Results
## Results — 2026-10-26: PASSED
- [x] Steam Frame per eye (left/right/up/down): eye 0 −59.0/50.6/49.3/−60.3°, eye 1 −50.5/59.0/49.6/−59.8°; **IPD 69.7 mm**; recommended **2644×2644** per eye; eye orientations identity (parallel)
- [x] Call chains (stack scan) at PlayerCalcView and Present share one frame function: it calls the PlayerCalcView event at 0x10A3E539 (`call 0x10A0CB00`) and reaches IDirect3DDevice9::Present via 0x10A3E581 (`call [eax+0x88]` on the viewport)
- [x] That function starts at **0x10A3E480** (`sub esp,0x274`), ends `ret 0x14` (thiscall + 5 args), and is called only virtually: **GameEngine vtable 0x110D61A0, slot 32** → UGameEngine::Draw. H1 has a concrete hook point
- [x] Game behaved as before
- Note: the menu-to-level load ran at 0.2 fps for 16 s with the headset off (session SYNCHRONIZED?). Check for BUG-005 recurrence in the next headset run
