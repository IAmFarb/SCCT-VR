# PLAYTEST-1a — Find the camera (about 5 minutes, no headset)

**What we're testing:** a read-only scan that finds the game's internal list of objects and names, and then the camera, player and Sam while you're in a level. Nothing in the game changes; it should look and play exactly as normal. This also re-checks the two Stage 0 fixes (the log is readable while you play).

## Steps
1. Claude installs the build.
2. You: launch the game and **load into a level**. Start or continue the first mission, or use the training if it's quicker. The menu alone isn't enough.
3. Once you're standing in control of Sam: stand still for ~10 seconds, then walk a few steps and move the camera around.
4. Tell Claude "in level". Claude reads the log **while you're still in the game** (BUG-001 check).
5. Quit to the main menu and then to the desktop.

Pass if:
- [ ] Game ran normally, no hitches when the level loaded
- [ ] Log shows `GNames at ...` and `GObjObjects at ...` and a `UObject layout` line
- [ ] Log shows the `PlayerCalcView` / `CalcView` functions with their parameters
- [ ] Log shows `level loaded` with EPlayerCam, EPlayerController and ESam instances
- [ ] Claude could read the log while the game was running

## Results — 2026-10-26, PASSED (one gap)

- [x] Game ran normally (level 01_Lighthouse; 80–100 fps; game now at 2560×1440, no vsync)
- [x] GNames 0x1130DFC0 (ANSI), GObjObjects 0x11312084, layout Outer +0x18 / Name +0x20 / Class +0x24: H1 confirmed
- [x] `PlayerCalcView` and `EPlayerCam.CalcView` found with parameters (`ViewActor`, `CameraLocation`, `CameraRotation`)
- [x] `level loaded` with EPlayerCam1 and EPlayerController1 in 01_Lighthouse
- [ ] ESam not dumped in the mission: he spawned after the camera did, and recon only re-dumps when the camera changes. Fix in 1b
- [x] Log read while the game was running: **BUG-001 fix confirmed in game**
