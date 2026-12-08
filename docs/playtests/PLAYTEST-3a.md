# PLAYTEST-3a — Controllers move Sam (about 10 minutes, headset)

**What's new:** the motion controllers are read (Meta Touch layout; SteamVR maps it to the Steam Frame) through the rebindable action map in `bindings.json`, with dominant/off hand.
- **Left stick moves Sam**, in the direction your left controller points (`comfort.move_direction = controller`; Claude can switch it to `head` live).
- **Right stick turns.** Your personal profile uses **smooth turning**; Claude can switch to snap turning live (45° steps with a small buzz).
- Keyboard and mouse still work at the same time.
- Buttons (crouch, jump, use, goggles) aren't mapped yet. That's the next step.

**Comfort:** smooth turning and smooth movement are the most nausea-prone VR settings. Stop at the first sign of feeling unwell, as always.

## Steps
1. Claude installs. Headset on, launch, start the level (menu on the virtual screen as before).
2. Get control of Sam, press F8.
3. Push the **left stick** forward: Sam walks where your left controller points. Try all directions; turn your hand and push forward again.
4. Push the **right stick** left/right: smooth turn. Then tell Claude, who switches to snap turning live; try again.
5. Ask Claude to switch movement to **head** direction; walk again (now forward = where you look).
6. Ask Claude to swap to **left-handed**: now the right stick moves and the left stick turns.

## Pass if
- [ ] Log: `bindings for /interaction_profiles/oculus/touch_controller: ok`, `controller actions attached`, `controller profile: ... -> family '...'`
- [ ] Left stick moves Sam smoothly in the controller's direction (and the head's, in head mode)
- [ ] Right stick turns smoothly; snap mode turns in clean 45° steps with a buzz
- [ ] Left-handed swap swaps the sticks
- [ ] Keyboard still works; no sickness

## Results
### Run 1 — 2026-10-27
- [x] Sticks move and turn Sam: **"Feels good"** (smooth turning, controller-direction movement)
- [ ] "When going in an opposite direction it takes a second ... it's playing the animation of Sam turning around" → BUG-013
- Not yet tried: snap turn, head-direction movement, left-handed swap
