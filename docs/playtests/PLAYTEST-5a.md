# PLAYTEST-5a — goggle gesture (2026-10-28)

v1 (reach above the eyes, pull down; push up to raise; 1 s cooldown): "It works pretty well, only thing we should probably do is make it so the player has to grip and have the controller vibrate to indicate he grabbed the goggles and then he can slide them down or up. Plus ... if you slide them down and back up there is a cool down before you can slide them back down which probably shouldn't be there."
v2: grip (either hand) at the goggles — around/just above eye level, close in front of the face — grabs them with a short buzz; while held, slide down 10 cm lowers, slide up 8 cm raises, measured from the last action, so down-then-up works in one grab; no cooldown. The holding grip doesn't also fire its own action (quick inventory / alt-fire). The game's goggle state lags the key by its animation, so the expected state counts for up to 1.5 s.

v3 (user, mid-build: "since there's more than just the night vision when you grip the goggles can you make it so you can twist like a dial to activate the other 2 modes?"): while holding the goggles, each ~35° twist of the hand about its pointing axis is one dial click — clockwise (as you see it) night → thermal → EMF (EEV) → night, counter-clockwise back — pressing the game's own key for the mode (O / P / 4) with a small buzz. Raising presses the current mode's key again. Untested in the headset; CurrentMode values are logged to confirm the mode mapping.
- v3 in the headset: "All is working"; dial "a little more sensitive" → 25° per click (was 35°).

## Stand-in hands (2026-10-28)
Glove quads at the grip poses (two crossed per hand), dark with a green rim: "Both good, hand wouldn't be good for a final release but for testing they're fine." Dial at 25°: good. Final hands: Stage 7 (Sam's body).
