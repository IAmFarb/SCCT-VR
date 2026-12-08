# PLAYTEST-5c — touch to interact (2026-10-28)

Build: grip near a door, keypad, switch or pickup → the nearest of the game's available interactions (PlayerController.IManager.Interactions) within `input.touch_reach_m` (0.45 m) of that hand becomes SelectedInteractions and Interaction is pressed; buzz. Nothing in reach → the grip keeps its own job. Hands holding the goggles are skipped. The log lists every interaction's distance on each grip (`[touch]`), to tune the reach.
Hand world position: camera::TrackingToWorld, the same mapping as the view (eye, roomscale anchor, body yaw, recenter).

To test: a door (grab the handle), a keypad or switch if near, a pickup; also gripping away from anything (quick inventory / alt-fire must still work).

## Result (2026-10-28)
"It works." Log: doors at 10–27 cm (EDoorInteraction, one interaction per door; Sam plays s_OpenDoor ~1.7 s), pickups 35–40 cm, medkit 10–31 cm, an NPC zone at 44 cm.
Requests:
1. "if you move your hand slowly when opening a door it activates opening a door stealthily and ... you can move your hand to move the door more open or more closed."
2. "when opening a door normally don't snap animation Sam to the door ... just start the door animation and let Sam move independent."
3. A marker using the user's logo (assets/markers/interact.png) "around interactable objects that aren't doors ... to make them more spottable in VR" → built: the level's interaction actors (scan on level change + every 30 s), nearest 8 within 8 m, the logo recoloured light green, billboarded, sized with distance. Doors, NPC zones, exits and co-op excluded.
Plan for 1–2: open doors through EBaseDoor's own functions (DoOpen/Close; params via memprobe func) instead of the interaction (which walks Sam to the door); stealth: drive the door's opening from the hand. Needs recon with the game running.
- v2 (user: "a marker for every object" — too far; "stayed around too long after the item was gone"): markers now come from the game's in-reach list (IManager.Interactions), ≤ 2 m from the head; taken items drop out of that list at once. Ships with the door update (user: "mix the update ... with the next one").

## Doors by hand — build (2026-10-28)
Recon (memprobe): EDoorInteraction.Owner = the knob (EKnob : EDoorOpener; LinkedActors empty), knob.Owner = the door (ESwingingDoor : EBaseDoor). Lighthouse door: ClosedRotation yaw 0, OpenedRotation yaw −16384, Rotation/TargetRotation follow; eStatus 1 while open; MoveTime 1 s; state s_Interpolating. EBaseDoor.DoOpen/DoClose/Close/StayOpen take no parameters. EPlayerController has s_OpenDoor and s_OpenDoorStealth; EInteractObject.CanUseOpenDoorType(openType).
Build: gripping a door interaction is taken over by src/interact/doors.cpp (not the interaction, so Sam isn't walked to the door):
- a quick push (12 cm within 0.35 s) or a tap → the door's own DoOpen / DoClose (first use of camera::CallFunction, the game's ProcessEvent);
- grip held 0.35 s without a quick push → stealth drag: the door yaw follows the hand around the hinge (door Location), clamped between closed and opened; Rotation and TargetRotation written together; released → stays.
Watch for: whether DoOpen runs via ProcessEvent (native vs script), which way the door swings, the door's sound/AI noise, and rooms behind a dragged door still rendering (eStatus isn't changed by the drag).

## Doors v1 in the headset → v2 (2026-10-28)
User: "Doors broken though, I'm only able to open the door and it tracks my arm. The door handle stays in its original spot though. Make it so if I click the interact button it opens the door normally and if I hold the interact button that activates the opening door slowly option." Also: markers worked; "a slight snapping to a point near the item when grabbing items — look into just letting the player pick up the items without snapping".
Log: the drag wrote the door's yaw directly (-3766 … -7897) while its status stayed 0 (closed), so the game's DoClose did nothing and the knob (a separate attached actor) wasn't moved.
v2: no drag. Interact button at a door (the game's selected interaction is an EDoorInteraction → knob → door): tap → DoOpen/DoClose at normal speed; hold ≥ 0.4 s → the same with MoveTime × `input.door_slow_factor` (3.5), restored after the swing. The button's own Interaction press is suppressed for that press. Grip on a handle → the quick swing. The engine moves the door, so the handle follows. DoOpen via ProcessEvent hasn't run yet (v1's log only reached DoClose).
Next: pickups without the walk-up snap.

## Doors v2 in the headset → v3 (2026-10-28)
User: "The tap B worked but hold B didn't open door slowly. Also gripping did nothing." Plus: markers on guards when a grab is possible, and "if the player thrust both of their hands forward it'll grab an enemy if they're close enough to trigger the indicator".
Log: the B presses went through the game's own interaction (Space → s_OpenDoor = the walk-up), so the door code never took the button (current-interaction lookup failed); grips called EBaseDoor.DoOpen via ProcessEvent repeatedly and the door never moved.
Recon: EGameplayObject.Trigger(Other, EventInstigator, EventID) and **s_Interpolating.Trigger** — the door's resting state handles a Trigger.
v3: doors are used by a Trigger event from Sam (the state's handler, else the class one); the current interaction falls back to the first when the selected index is invalid, with a debug line per press; the door's yaw/status are logged for 1.5 s after each trigger. Markers include ENpcZoneInteraction (grabbable guards). Two-hand thrust (both hands forward > 1.2 m/s, out in front, 1.5 s cooldown) selects the guard grab and presses Interaction.

## Doors v3 / guard grab in the headset → v4 (2026-10-29)
User: closing didn't work; "holding B ... I meant it would activate the open door stealth option Sam has. I want to be able to activate the open door stealth option if I hold grip. Let me move the door back and forth like Sam can and if I open the door by just clicking grip open the door normally." Guard grab works, but "when you use the stick ... the guard spins around ... Have the guard always facing forward for the player." Pause menu: "if I move my pointer slowly vertically the mouse stands still".
Log: a Trigger on an open door re-opened it (status 1 → 2 → 1, yaw stays −16384).
Recorder while the user held Space at a door and scrolled the top-right interaction menu: the controller entered **s_OpenDoorStealth** twice, with IManager.SelectedInteractions −1 and one interaction throughout — the menu's option isn't the manager index.
v4 (this build): open door + click → DoClose (then Close if it didn't start); holding states (s_Grab, s_GrabTargeting, s_Carry) are head-steered with Strafe and Sam's body faces the view (guard stays in front); menu pointer sends vertical motion ≥ 2 counts (`ui.pointer_min_step_y`).
Next: hold grip → the game's own stealth option via the same input as the player (hold Space, wheel to the stealth entry, release), then the hand drives the door in s_OpenDoorStealth. Needs the menu's wheel direction/position of "stealth".
- v4b (user: stealth is "1 notch down" in the interaction menu): hold grip / hold interact at a door → hold Space, wheel one notch down, release → s_OpenDoorStealth; while gripping, the hand's push/pull along the view (15 cm = full, 2 cm dead zone) is the forward input; click / tap = Swing (open via Trigger, close via DoClose → Close). The MoveTime slow swing is removed.

## Doors v4 / guard / pointer in the headset → v5 (2026-10-29)
User: pause pointer "had problems at the main menu but in game when I paused it was fine"; door click fine; stealth hold "snapped Sam to a specific position and turned the camera right, felt very unnatural. Plus it forced me to use the stick and I'd like to be able to guide the door position with my hand"; guard "became kind of detached. Try and keep him at a specific distance and position from the player so if they move their head they won't accidentally go through the guard's head."
Log: every hold entered s_OpenDoorStealth (the menu replay works).
v5: interaction states (s_OpenDoor/Stealth, S_Pickup, s_InteractWithObject, keypad/lock/computer/...) glide the camera into place and absorb the game's turn of Sam into the recenter yaw (view keeps its world heading); stealth door follows the hand's POSITION (35 cm forward = fully open from where the hand took over; P-control on the game's forward input; the input direction that opens the door is learned); holding states lean at most 10 cm and don't roomscale-walk; the vertical min step applies only to in-mission menus (not the main menu).

## v5 in the headset → v6 (2026-10-29)
User: markers (new logo), normal doors and the laser pointer (both menus) "work good". "Grabbing guards is broken now, whenever I grab them it just plays an animation of them walking in place and I have to reload a save because I can't move anymore. Moving my hand back and forth to move the door along with it isn't working at all."
Causes: (1) FaceViewWhileHolding wrote Sam's yaw every tick in s_Grab — fighting the game's grab (also the earlier "detached" guard); removed. Holding states keep head-steering + Strafe + the 10 cm lean. (2) doors::OnPlayerTick reset the hand drive after OnGrips had set it each tick, so the door never got the hand's input; the reset moved to OnGrips.

## v6 in the headset → v7 (2026-10-29)
User: "The guard spins when I push the stick different directions. The stealth door is working but ... it requires me to push my hands forward instead of with the trajectory of the door. Make me have to follow the door. Also ... when I try and interact with the handle I have to be at a specific angle to do it. Make it work from any angle."
v7: (1) holding states (s_Grab, s_GrabTargeting, s_Carry): stick forward/back = the game's forward input, stick left/right turns Sam (smooth-turn speed) instead of strafing, so the guard stays in front. (2) Stealth door: the hand's angle around the hinge (door Location) since it took over sets the door's target angle (`DragYaw`, clamped closed..opened); P-control on the forward input as before. (3) Handles from any angle: every EDoorInteraction of the level is found once (object scan), a grip within reach of the knob (interaction.Owner, the handle itself) takes that door even when the game doesn't list it. Click = Swing from anywhere. Hold = stealth only while the game offers the door (it goes through the game's menu), otherwise the door swings on release. Doors locked on either side (`eLocked`, eDoorSide: 0 None, 1 Front, 2 Back, 3 Both) are left to the game when it doesn't list them. Recon: memprobe `enums <Class>` (UEnum.Names at +0x34) and `doors <lockedOff> <statusOff>`; eLocked +0x400, eStatus +0x41C (DST_Closed/Opened/Opening/Closing).

## v7 in the headset → v8 (2026-10-29, PLAYTEST-5d)
User: "When standing still and moving the camera with the right thumbstick the guard doesn't move with the camera. Also try moving the guard like 4 inches forward so he's not as close. With the stealth door I'm not able to close the door completely no matter how close I pull it."
v8: (1) holding states turn through the game's own turn axis (PlayerController.aTurn), its scale learned live from the yaw change (log "turning via aTurn"); if the game never responds, the direct body-yaw write returns (log warning). Snap turn is smooth while holding. (2) The guard's place is the game's, so the view eases back `comfort.hold_pullback_m` (0.10 m) behind Sam's eye while holding. (3) Stealth door: pulled within 6% of shut → full closing input until the game shuts it; within 6% of open → full open; inputs below 0.35 are raised to 0.35 (small ones stalled).

## v8 in the headset → v9 (2026-10-29)
User: guard distance "was good but when I spin my view he doesn't change with my view. Now the stealth open doesn't work at all. The handle shakes but the door immediately closes."
Log: aTurn works (learned scale ~6000-8200 yaw units/s per unit, pinned at the 8192 cap); every stealth entry left s_OpenDoorStealth after ~1.1-1.5 s.
Causes: (1) only the stick turned Sam; the head turning didn't. (2) Stealth starts with the door ajar (~3%), which v8's shut assist read as "pulled nearly shut" and pushed closed at once.
v9: holding states: Sam and the guard face where you look. ViewYawLock also covers holding (the view keeps its world heading while Sam turns), the sticks turn the view (camera::TurnView), and Sam is steered after the head through aTurn (8° on / 2° off, 6/s proportional, ≤240°/s; not in the first 0.6 s of a grab). The aTurn scale starts at 8000 (cap 65536). Shut assist only after the hand has opened the door 15%+; the 0.35 minimum input is gone.

## v10 (2026-10-29): stealth door without moving the player
User: "when activating the stealth door open it no longer moves sam to the middle of the door? I want it so when I hold the grip on the door handle it won't move me".
The game's s_OpenDoorStealth walks Sam to the door's spot itself (its door drive needs him there). v10 keeps the VIEW where you stood instead: in s_OpenDoorStealth (`comfort::IsStayPutState`) the roomscale anchor isn't carried with Sam or held within head_radius_m; afterwards it isn't pulled to Sam either, roomscale walking brings Sam back to you (up to 4 s and 1.5 m, then the normal hold-back). Sam's body is hidden, the hands map through the same anchor, so you see nothing move. The heading was already kept (ViewYawLock).

## v11 (2026-10-29, PLAYTEST-5e): crawl spaces
User: "some interaction sections where you crawl under stuff need to be adjusted because the head is too high and clips through it like at the rocks at the beginning of level 1".
Cause: with physical crouch the view is the standing eye minus your real head drop, which can stop higher than Sam's crouched eye; the head may also lean 35 cm ahead of his body into the rock.
v11: while Sam is crouched (Pawn.bIsCrouched) the view may rise at most `comfort.crouch_head_room_m` (0.05 m) above his crouched eye (the cap eases in over 150 ms, never pushes the view up), and the lean radius is 15 cm. Lower is free (crouch deeper for real and you see lower). Untested at the level 1 rocks.
