# PLAYTEST-3c — controller buttons (2026-10-28)

Build: 953456e (buttons hold the game's default keys via SendInput while held; watchdog releases in menus, without ticks, or unfocused).

Mapping tested (right = dominant): trigger Fire, grip AltFire, A Jump, B Interaction, stick click Duck; left X NightVision (hold: ThermalVision), Y Reload, trigger Scope, grip QuickInventory (hold), menu Pause.

Result (user): "All seemed to work."
Known: shots still miss the reticle (BUG-004, Stage 6). X-hold flicks night vision on before thermal (short + long press on one button).

User request: "at some point map out specific things to motion controls". Already planned as gestures in Stages 5–6 (goggle flip, door peek/bash, holsters, reload, melee/takedowns, throwing); ask the user for their own list at the start of Stage 5.

User detail (2026-10-28): "reach a little above your vision and pull down to pull down the night vision goggles instead of a button press". Fits the planned Stage 5 goggle-flip gesture.
