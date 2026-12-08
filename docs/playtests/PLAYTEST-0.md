# PLAYTEST-0 — Does the mod load? (about 10 minutes, no headset)

**What we're testing:** that the mod gets inside the game, writes its log, steps aside when told to, and comes out cleanly. You won't see anything VR yet; the game should look and play exactly as normal.

**Before you start**
- SteamVR running, with SteamVR set as the OpenXR runtime (SteamVR → Settings → OpenXR → "Set SteamVR as OpenXR runtime"). If Virtual Desktop Streamer is open, close it first; it can take the setting back.
- The headset can stay off. If it's on and streaming, the log will also name it, which is a bonus.

Claude runs the install, reads the logs and does the uninstall. You only launch and close the game.

## Run 1 — mod on
1. Claude installs the mod (`scripts\install.ps1`).
2. You: launch Chaos Theory from Ubisoft Connect as usual.
3. You: wait at the main menu for ~20 seconds, then quit the game from its menu.
4. Claude reads `System\SCCTVR\SCCTVR.log`.

Pass if:
- [ ] The game started and reached the menu normally (tell Claude if anything looked or felt different)
- [ ] Log shows `game exe matches v1.05`
- [ ] Log shows `CreateDevice` with your resolution and `first Present`
- [ ] Log shows an `openxr` probe result, ideally `SteamVR (32-bit in-process OK)`
- [ ] Log has a `SMOKE stage0` line
- [ ] No `ERROR` lines

## Run 2 — safe mode
1. Claude turns safe mode on (`scripts\safemode.ps1 on`).
2. You: launch, reach the menu, quit.

Pass if:
- [ ] Game ran normally
- [ ] Log says `SAFE MODE` and nothing after it except d3d9 forwarding

## Run 3 — hot reload (optional, Claude does it while you sit at the menu)
1. Safe mode off; you launch and stay at the menu.
2. Claude edits `user.json` (`"diag.log_level": "trace"`).

Pass if:
- [ ] Log shows `hot reload: 1 change(s)` within ~2 seconds, while the game keeps running

## Run 4 — uninstall
1. Claude runs `scripts\uninstall.ps1 -Full`.

Pass if:
- [ ] Output ends with `STOCK: whole install matches the clean backup` (game-written `.ini` changes are listed separately and are fine)
- [ ] You: game still launches normally afterwards

## If something goes wrong
- Game won't start or crashes: tell Claude what you saw. Fastest fix is safe mode, or Claude uninstalls.
- Anything odd at all: say it in your own words; Claude turns it into a bug entry.

## Results — 2026-10-26, PASSED

Tester: slick (flat screen; Steam Frame connected over Steam Link for run 3). Logs: `docs/playtests/logs/2026-10-26_201322/` (local only; `*.log` is git-ignored).

| Run | Result | Evidence |
|---|---|---|
| 1 — mod on | ✅ | Loaded under Ubisoft Connect; `game exe matches v1.05`; 4× `CreateDevice` (1024×768 ×3, then 1920×1080); `first Present`; `SMOKE stage0` line; 100–170 fps at the menu; no ERROR lines. OpenXR: the 32-bit SteamVR runtime loaded and listed 41 extensions (D3D11 present), but `xrCreateInstance` failed because SteamVR refused the connection: `WirelessHmdNotConnected` (headset off) |
| 2 — safe mode | ✅ | `SAFE MODE ... game runs flat`; only `Direct3DCreate9` forwarding afterwards; game normal |
| 3 — hot reload + VR | ✅ | Headset on: `instance OK: runtime 'SteamVR/OpenXR in Meta compatibility mode' 2.18.4`, headset `'SteamVR/OpenXR : cv'`, vendor 0x28DE, rotation + position tracking. **H2 confirmed: no 64-bit helper needed.** Live edits picked up in under 1 s: an empty user.json gave a warning and no crash, and an invalid `snap_degrees: 500` was rejected and kept at 45 |
| 4 — uninstall | ✅ | `STOCK: whole install matches the clean backup (961 files compared)` |

Found during the run, fixed afterwards (unit-tested, not yet re-run in game):
- BUG-001: the log was locked while the game ran.
- An empty or broken user.json during hot reload reverted settings to the shipped defaults. Now the previous settings are kept.
