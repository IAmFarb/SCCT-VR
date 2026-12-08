# PLAYTEST-5l: Sam's own hands (2026-10-30)

User: "giving the player Sam's gloves" (pulled forward from Stage 7); the animation pauses are a note for later.

## Recon (memprobe on the running game, flat)
- UFunction layout: Script TArray at +0x4C, FunctionFlags +0x6C (natives 0x00020401), iNative (low word) / NumParms
  (high byte) +0x70, ParmsSize (low word) / ReturnValueOffset +0x74, Func (exec code pointer) +0x78.
- Natives carry a Script of EX_NativeParm stubs (0x29 + the parameter's UProperty), e.g. SetAnimRate = 29 [Channel]
  29 [AnimRate] 0B: ProcessEvent DOES run natives with our parms. (v13's SetAnimRate ran; it just didn't do what we
  wanted.)
- Sam's skeleton (Biped): B Head, B Neck, B Spine/Spine1/Spine2, B L/R Clavicle, UpperArm, Forearm, Hand, Finger0..3
  (+ 01..31), B Pelvis, B L/R Thigh, Calf, Foot, Toe0, coat bones.
- Actor.SetBoneScale(int Slot, float BoneScale, name BoneName); SetBoneRotation(name, rotator, int Space, float FadeIn,
  FadeOut, Alpha); SetBoneLocation(name, vector, FadeIn, FadeOut, Alpha); SetBoneDirection(name, rotator, vector,
  float Alpha, int Flag); GetBoneCoords(name, bool ForceRefresh) -> Coords; GetBoneRotation(name, int Space) ->
  rotator; GetBoneLocation(name) -> vector; Pawn.SetBoneChainTarget(int in_chain, vector in_worldposdelta, vector
  in_worldpos, vector in_normal). FName is 4 bytes in parms.

## Experiment build (body.sam_hands, on in the slick profile)
Sam's pawn stays visible in first person; SetBoneScale slot 0 "B Head" 0, slots 1-2 thighs 0; every tick
SetBoneChainTarget(chain k, 0, controller k world position, up) for k = 0 (left), 1 (right) - a guess at the chain
numbering; the log compares each hand bone (GetBoneCoords) with its target every 2 s. Stand-in hands stay for now.

## Grab takedowns by hand (PLAYTEST-5m, pulled forward from Stage 6C)
User: "implement the left hand being forced where Sam's is during a grab and the knife on the right breast of the player
and when he's holding a guard the player can hold right grip and punch the head of the guard to trigger the knock out
or the knife to trigger a knife kill".
Build: SCCT's melee is Fire = lethal, Alt-fire = non-lethal (also while holding someone). In s_Grab (after the first
second) the right hand with its grip held, driven forward faster than input.strike_speed_mps (1.4 m/s) and out in front
of the face: Alt-fire (knock-out), or Fire (knife kill) when the knife is drawn. The knife: right grip pressed at the
right breast (head frame x 0.02..0.30, y -0.55..-0.15, z -0.28..0.14); letting go of the grip puts it away. No knife
model yet (a pulse on drawing). While holding, the left stand-in hand is drawn at Sam's left hand bone (GetBoneCoords ->
WorldToTracking -> xr::SetHandOverride), Sam's left arm IK is skipped (the game's grab pose), and the grips don't use
interactions. Same hands for left-handed players.

## Door bash, legs-up view (PLAYTEST-5n)
User: "make sure this build has the fix for the bash mechanic not working at all. I hold grip and punch a door and
nothing happens" (it had only been a plan note); "only require grip climbing for an item that Sam hangs from and has to
climb up. Anything he can't hang from just have him go up in a single jump press" (already so: only s_GrabbingHandOverHand
/ s_GrabbingLedge -> hang are checked; mantles, fences, ladders aren't); "when I hit jump when holding onto a pipe make
sure the view goes straight down and then from there let the player adjust their view".
Build: door bash = dominant hand, grip held, forward > input.strike_speed_mps, a door handle within 1 m, the game
offering that door: the interaction-menu replay with input.door_bash_notches (2, a guess) instead of 1. Legs up: at
the switch the head's yaw is recentred and the tilt is feet_up_pitch_deg + the head's pitch then (clamped 30..150), so
the view starts straight down whatever you looked at.

## v18 (PLAYTEST-5o, 2026-10-31)
User (clip 2026-10-31_01-32-20): ladders, climbing, pipe takedowns "feel better"; ladder mount "a slight jitter cause it
moves you to one spot then puts you in the correct spot"; "Sam's model is entirely visible and that's very annoying. His
hand model didn't work at all"; the punch worked, no knife visible; level 1 rock: head clips, "pull his head down";
door bash doesn't work: "allow the player to punch any part of the door as long as they're holding down the grip first";
pipe takedowns "still no indicator like for grabbing guards".
Log: SetBoneScale (head/legs) ran with no visible effect; hand bones 20-60 units off the targets (IK not demonstrably
working) -> body.sam_hands off again (profile), recon later. Bash: the 2-notch wheel event chose stealth
(s_OpenDoorStealth) - one double-size event = one step. The pipe takedown (EProMoveInteraction) was offered.
v18: ladder mount = yaw only (no position target, no room recentre); door bash = a punch within 30 cm of the door slab
(hinge -> handle x1.15, at handle height +-110), fist made 150 ms before, each menu notch its own wheel event; stand-in
knife (two crossed quads in the right fist) while drawn; pipe takedown marker on the interaction's Owner (+60);
crouched view at most 10 cm BELOW Sam's crouched eye (comfort.crouch_head_room_m -0.10), lean 8 cm.

## v19 (PLAYTEST-5p, 2026-10-31)
User (clips 01-53-29 bash, 01-54-31 ladder, 01-55-39 crawl; the clips' codec didn't play in the built-in browser):
bash works but "locks you into Sam's animation ... let this happen while letting the player have freedom to move";
ladder top "noticeable pause ... trying to play the animation of Sam climbing ... speed up those animations in VR but
without changing any of the physics"; crawling: "my head is going through the rock"; Sam's hands still not working,
"give me Sam's hands and the knife model from the actual game"; render at SteamVR's resolution.
Log/recon: the bash = s_OpenDoor ~2 s; the rock crawl = s_Vent (not a crouch, so the crouch cap didn't apply); eyes
render 2560x1440 (the game's window) vs SteamVR's recommended 2644x2644; door MoveTime 1.0; EKnife1 (Knife_SAM_01)
based on Sam, AttachmentBone "tagKnifeAway"; Actor.SetLocation(vector, bool NoCheck), SetRotation(rotator),
AttachToBone(actor, name, ...), DetachFromBone(actor).
v19: door bash "free" (default): the door's MoveTime 0.15 s for one swing, opened from Sam (no Sam animation),
input.door_bash_mode "game" keeps the old one; ladder top: pushing up at the top (stick or hands) -> the view goes to
where Sam will stand (m_NLOutTopAnimOffset + BaseEyeHeight) at once, SetAnimRate x comfort.ladder_exit_speed (3) on
channels 0-11 (experiment, logs the climb-off time); the view stays below the top of Sam's collision - 8 in ground and
crawl states (s_Vent, s_NarrowGap), lean 5 cm in crawls; the game's knife (EKnife) detached into the right fist while
drawn and re-attached to tagKnifeAway after (stand-in only if none). Sam's hands: next, live tests by editing user.json
while the user is in the game (config hot-reloads). Resolution: next (the game renders at its window size).

## v20 (PLAYTEST-5q, 2026-10-31)
User (clips 02-21-12 climb pause, 02-19-52 ladder on/off): no knife seen; pipe takedown failed this time, "make the
indicator ... appear on guards who you can do takedowns from on the pipe"; bash works, "both hands"; whistle "about an
inch and a half down from where the headset is ... too easy to accidentally whistle when trying to grab the knife";
the rock is fixed; speed up the climbing pauses "without changing the game physics"; ladder on/off "feels like the
player is being locked in place"; hands not changed.
Log: SetAnimRate on all channels: ladder climb-off 1625 ms (was ~1700): no effect. EProMoveInteraction's Owner is the
player's controller (the marker went on Sam); offers last only moments. Whistle fired on every knife draw.
Recon: animwatch (MeshInstance +0xA4 array, 0x9C entries) = blend weights, no play clock. animhunt over every pointer
in the MeshInstance during three hoists: 391B6E0C rose -0.03 -> 0.87 at 0.53/s = the channel play position. Sam's
SkeletalMeshInstance: channels TArray at +0x94 (count +0x98, 18), 0x80 each: +0x00 sequence FName, +0x0C play position
(0..1), +0x48 its copy, +0x08 0.5, +0x10 0.967, +0x14 0.167, +0x2C -1, +0x30 blend.
v20: BoostAnimation adds each channel's advance again x(speed-1) per tick (to 1.0): hoists, ledge/pipe grabs
x comfort.climb_anim_speed (2), ladder mounts x2.5, ladder top climb-off x comfort.ladder_exit_speed (3); whistle zone
6-13 cm under the eyes, 12 cm ahead, 6 cm across; door bash with either hand; pipe takedown marker on the nearest guard
below (ControllerList) for 1 s after each offer, a lunge or thrust counts an offer from the last 0.6 s; stand-in knife
always shown when drawn (the game knife is moved too and logged); Sam's hands: live knobs body.bone_hide_scale (0.01,
re-applied every 2 s, head axis length logged), body.ik_chain_left/right.

## Sam's hands at the graphics level (PLAYTEST-5r)
User: "Try to isolate just his hands for right now if possible"; "And see if you can do the same with his knife".
Live test: body.sam_hands on = "just a mess and hard to see pretty much anything" (head scale still 1.0) -> off.
Draw recon (diag.draw_capture, hot): 609 draws/frame without Sam, ~760 with him. His ~60 extra draws = 10 vertex
buffers (stride 28, 10-360 vertices each, ~1500 in all) x several shader passes (VS 17D078E0, 18747160, 17E80720,
17E7FF80, 17E82060), each with its own texture in the colour pass; constants per draw c8+4 (WVP), c96+3, c99+3, c20+:
no bone palette -> CPU-skinned. So: no bone collapse on the GPU, but sections can be drawn or skipped.
Knife: detached (base none), not hidden, but SetLocation never moved it (stayed where it came off Sam) -> now its
Location/Rotation are written directly as well.
Build: diag.sam_sections (bit mask, hot): with body.sam_hands on, the stride-28 buffers that appear only then are Sam's
(first-drawn order); only the masked ones are drawn. Next: find the glove section(s) live, then draw only them, moved
to the controllers (an extra world transform per hand, clip planes if both hands share a section).
- Section hunt (live, body.sam_hands on, diag.sam_sections masks): 9 sections (120, 32, 97, 169, 120, 360, 107, 62,
  342 verts); 0-4, 5-6, 7 and 8 each "no gloves" (hard to judge in the headset). User: "you can't scan the models ...
  and find the hand?" -> scan: vertex buffer Lock/Unlock hooked, Sam's buffers copied at Unlock; diag.sam_scan logs per
  section the vertices within 12 units of each hand bone (bones recorded at the gameplay tick, positions through the
  draw's c96-c98). The game knife now lands at the hand (written directly) but its angle is off (to fix).

## Debug menu (PLAYTEST-5s, 2026-11-02)
User: "Add debug menu on main menu and pause screen that lets me start any level and enable god mode or enemies not
noticing me. Look into the game's own physical engine for bodies and seeing about using grip to grab a body and drag it.
Dragging it will activate the ragdoll physics and ... player speed automatically goes to the default speed when carrying
a body ... toggleable ... in the debug menu".
Recon (package names): ConsoleCommand (Engine/Echelon), bInvincible (Echelon/EchelonCharacter), the game's cheat binds
I = Invincible, J = Invisible, F6 = open ?restart; Havok: PHYS_Havok, PHYS_HavokRagdoll, HavokRagDoll, ApplyHavokImpulse,
ApplyHavokSpasm, getHavokRigidBodyPtr, HavokReturnSkeletalActorToAnimationSystem. Maps: 17 single-player .scl + menu.
Build (debug.menu, on in the slick profile): a GDI-drawn panel right of the virtual screen in menus (rebuilt when a
toggle changes; a bar on the row under the laser; the trigger clicks rows, not the game's menu): God mode (Sam's
bInvincible bit kept set), Enemies ignore me (console "Invisible", the game's cheat), Grab-drag bodies (toggle only so
far), Start level (console "open <map>"). Actions run on the game thread (every ProcessEvent, cheap when idle).
Next: body dragging (recon: a knocked-out guard's physics, ApplyHavokImpulse's parameters, the carry speed).

## v21 (PLAYTEST-5t, 2026-11-02)
User: debug toggles "aren't really working", drag bodies not working ("disable the body pickup function and implement
the physics engine the game comes with so the player can drag bodies but still have it slow the player down"); grip
opened doors that need lock picking; "work on implementing the lock pick system. Make it a floating screen on the door";
choke-out: "the head of the player went through the head of a guard"; physical crouch "jitter when I crouch and
stand"; pipe: "I can't move that same hand back to move in the opposite direction"; work on Sam's hands; "find a model
of Sam's hand holding a knife" (none in the game: his hands are part of the body mesh, PLAYTEST-5r).
Log: "god mode on" but no bInvincible found (EPawn/ESam/Pawn don't declare it); ESwingingDoor3 (eLocked) opened by a
grip because the game offered its door interaction (the lock check only ran for doors it didn't offer).
v21: god mode finds bInvincible on Sam's class chain (else the game's "Invincible" cheat), console commands log the
game's reply; locked doors (eLocked any side) are left to the game for grips, the interact button and bashes;
s_PickLock shows the game's lock close-up on a floating screen 0.75 m ahead, 0.8 m wide (ui.lockpick_screen*), gameplay
input kept (no pointer); while holding (and 3 s after) the view stays comfort.guard_head_room_m (0.35) from any other
character's head; the collision-top cap only in crawls/squeezes (it jolted crouch/stand); pipe turn-round x
comfort.pipe_turn_speed (3) while Sam's facing swings. Next: body dragging recon (a knocked-out guard), Sam's gloves.

## Body dragging (PLAYTEST-5u)
Recon (memprobe pawns, a knocked-out guard): EPeoplesVoiceSoldier10 / EAIController16 in s_Unconscious, Physics 11 =
PHYS_HavokRagdoll (Actor.EPhysics: ... 10 PHYS_Havok, 11 PHYS_HavokRagdoll). EPawn.ApplyHavokImpulse(int havokIndex,
vector Impulse); EPawn.HavokReturnSkeletalActorToAnimationSystem; EPlayerController speeds: m_speedWalk 105, m_speedRun
400, m_speedCarry 130, m_speedGrab 80 (Pawn.GroundSpeed reads 0). Interactions: ENpcZoneInteraction (grab / carry),
EPickupInteraction, EPickLockInteraction.
Build (debug menu "Grab-drag bodies"): grip within input.drag_reach_m of a ragdoll's head/neck/hands/feet/pelvis/spine
grabs it; while held, ApplyHavokImpulse(body.drag_havok_index) on a damped spring pulls the grabbed bone toward the hand
(body.drag_gain 2, damping 1, cap 400; all live, logged); the move stick is capped at m_speedCarry/m_speedRun; the
interact button doesn't pick up a body (ENpcZoneInteraction whose owner, or its controller's pawn, is a ragdoll).

## Body dragging, working (PLAYTEST-5v to 6b)
- Nothing moved at first because ProcessEvent skips functions with a native number (ApplyHavokImpulse is iNative 0x3EE).
  The native is a thunk that calls pawn virtual +0x32C (read from its `FF 92` call). The mod calls that directly, and
  the push lands in the mesh instance's queue (+0x238 {part, impulse}, 16 bytes each) for the next Havok step.
- Part numbers come from the game's hit reaction (memprobe `callers 109EE4A0`: a switch on the P_ body-part enum):
  - 0-4: pelvis, spine, spine1, spine2, head.
  - 5/6: R/L thigh. 7/8: R/L calf. 9/10: R/L foot.
  - 11/12: R/L upper arm. 13/14: R/L forearm. 15/16: R/L hand.
  - A nudge-and-measure calibration (5w-5z) only ever found the feet.
- Killed guards lose their controller (no ControllerList entry), so pawns are remembered and objects scanned per level.
- Control:
  - The held part's speed is matched to the speed that closes the gap in 5 steps, capped at 6 cm per step.
  - Impulse = drag_part_mass 300 x the speed change, x drag_gain 0.45, capped at 380.
  - The torso (parts 0-3) gets the same wanted speed from the pelvis motion, x drag_body_gain 0.3, capped at 300.
  - One push per Havok step (queue empty), with a smoothed hand, 3 cm slack, and a leash release at 80 cm.
- User (2026-11-02): "Ok that's probably the best we're gonna get it" — still a bit heavy, with slight spasms. Accepted.

## Sam's hands, 6c-6d (2026-11-02)
- Engine route:
  - SetBoneChainTarget (iNative 0x45A) and SetAnimRate (0x488) were silently skipped by ProcessEvent. The native
    bridge (CallFunction: an exec thunk on a crafted FFrame, Script data at UStruct +0x50) now runs them.
  - The IK still left the hand bones where the animation put them, and SetBoneScale (iNative 0) still doesn't shrink
    the head. Dead end for now; body.sam_hands stays off.
- Graphics route (diag.sam_scan dump, one frame):
  - The 9 stride-28 "sections" that appear with his body share one shadow-pass shader (VS 0DF8C280).
  - Their WVP rotations fall into 3 groups (sections 0-4, 5-7, 8), so they are rigid pieces, likely his gear
    (goggles, pouches, weapon) rather than his skinned body.
  - Only section 0 had a camera pass. The buffers were never copied (filled before the Lock hook, or larger than 16 KB).
  - Next, if this route continues: find where his skinned body is drawn (not stride 28).

## Sam's real hands, 6h-6u (2026-11-02, paused by the user: "save this for another time")
- How it works now (body.sam_hands, off in the user's settings for now):
  - The body is a static stride-36 buffer, GPU-skinned (vs_1_1, disassembled): bone palette from c36 (3 registers a slot,
    19 slots per chunk), then oPos = skinned * c8..c11.
  - The palette -> world transform is solved per draw from c8..c11 and the recorded eye camera. On a captured frame it put
    the left hand within one unit of its probe.
  - The probes (SetBoneScale 0.5, comparing frames) find each hand's slot per chunk.
  - Each draw, the hand slots move to the controller (orientation from his wrist -> middle finger and thumb bones onto
    grip -Z and +Y). In a chunk holding a hand, every other slot shrinks onto that hand's moved wrist; other chunks
    shrink onto one point.
- Result: no stretching any more. Both hands show at the controllers.
- Finding: his hands are rigid gloved fists in this mesh. The right finger bones aren't in any palette; the left ones
  only move a 4-vertex chunk. So the blocks are his actual hand model, not a bug.
- Not checked yet: whether the fists sit right in the hand (orientation and offset; live settings body.hand_back_cm etc.).
- Next, the user decides between:
  - Sam's real fists, lined up with the hands;
  - carefully modelled gloves in his style, with fingers that move.
- Also pending:
  - guns firing where they point (the SCCT Versus VR mod steers the game's aim toward the controller ray);
  - manual reload (Versus VR: the off hand at the magazine);
  - the gun following Sam's hand once hands are settled.
- Lessons:
  - ProcessEvent skips functions with a native number (bridge in CallFunction).
  - Freed objects pass class checks (ue::IsLive).
  - SetBoneScale applies a few frames late.

## Weapons recon (2026-11-03, live, flat screen)
- **Guns:**
  - EF2000 "EF" (SC-20K) and EFn7 "EFn" (pistol), both EWeapon.
  - AmmoPool +0x434 (stAmmoPool): ClipAmmo +0, ClipCapacity +4, TotalAmmo +8, BulletType +0xC.
    - SC-20K: 30 / 30 / 49.
    - Pistol: 18 / 20 / 34, reloaded to 20 / 20 / 38.
  - Magazine +0x4A8: an EWeaponAttachment actor (EWeaponAttachment8 on the SC-20K, 9 on the pistol). It's among the
    gun's attachments the mod carries.
  - MagazineMesh +0x4AC: StaticMesh FN2000_SAM_Mag / FN57_SAM_Mag.
  - MagazineOffset +0x4B0; MagazineTag +0x4D0 (tagF2000Mag on Sam).
  - MuzzleOffset +0x490: SC-20K (34, 0, 5.4); pistol 0.
  - ReloadSound +0x464 = none (the reload sounds come from the animation).
  - Functions: Reload, ReloadAmmo, ForceReload, StepReload, ReloadAttach, AddAmmo, FireWeapon. States: s_Reloading,
    s_Firing.
- **Aim:**
  - EPlayerController.m_targetLocation +0x7CC (vector) and m_targetActor +0x7D8 are updated live: the point being aimed
    at (a beach rock about 6 m away during recon).
  - Also GetTargetPosition, GetFireStart(offset, startPos) -> vector, AdjustFirePos, ProcessFire.
  - Plan: set m_targetLocation (and GetFireStart's start) to the held gun's barrel line just before the shot; check that
    shots follow it.
- **Sounds:** Sound objects, played with Actor.PlaySound(Sound, Slot, Fade, FadeType, dbValue, Mask, UseLipSynch).
  - SC-20K (SCX_FisherGadget): Play_Sfx_FN2000_M4_Out, _In, _Rel_1, _Rel_2, _Rel_3 (RT20 variants for another
    attachment).
  - Pistol: no separate magazine sounds. Sam's foley Play_Fol_ReloStSpFd1/2 (SCX_FisherFoleyFinal),
    Play_FNPistolEmpty, Play_FisherEquipPistol, Play_FisherPistolSingleShot.
