# PLAYTEST-5f: hand traversal, wall hug, whistle (2026-10-29)

## Request (user, verbatim summary)
Goggle button (X) -> wall hug; glide to the wall, face away from it, head can't go through it, stick moves along it.
Ledges out of reach: jump and grip the ledge to pull up; no jittery pull-ups or popping, constant smooth camera.
Pipes: climb across with the hands; Sam only grabs a pipe if the hand reaches out with grip; both grips the same; the
left stick click (unused) gets the left grip's old job (quick inventory). One hand on a pipe/ladder: a one-handed
weapon later (Stage 6). Let go of a pipe: drop. Two hands on a ceiling pipe + jump: legs up, the view faces down, head
free, hands free, the left stick moves; a guard in reach: lunge both arms to take him down. Grip at the mouth: whistle.
Ladders: climb with the hands, 1:1; let go with both: fall (fall damage). Plus: "look for moments that would pause the
player because Sam's animations would be playing and get rid of those".

## Recon (memprobe `states`, flat game, keyboard; level 1)
Keys (SplinterCell3User.ini): Q = SwitchHand (SwitchHandness | SideToWall), V = Whistle.
States and timing:
- Ladder: s_GrabbingNarrowLadder 0.8 s still -> s_NarrowLadder, 8-unit steps ~130 units/s; Jump lets go (falls);
  s_NarrowLadderSlideDown exists.
- Wall: s_SideToWall; Sam's Rotation points ALONG the wall and flips with the move direction (phys 7 turn, ~0.6 s pause
  each reversal).
- Pipe: s_GrabbingHandOverHand 0.8 s -> s_HandOverHand; reversing = a ~1 s turn-round pause; Jump -> s_HandOverHandFeetUp
  (pawn +85 units); Duck -> back down, Duck again drops.
- Ledge: s_GrabbingLedge 0.55 s -> s_Ledge -> s_HoistingAboveLedge: the body rises only ~15 units over 2.1 s, then jumps
  +57 forward / +195 up in one tick (the pop). Mantles from a jump go straight to s_HoistingAboveLedge (0.7-1.8 s).
- Also seen: s_NarrowGap, s_Vent, s_Roll.
Vectors (memprobe `states ... <states>`): EPlayerController.m_HoistAnimOffset = m_HoistCrOffset = (57, 0, 82),
EPawn.m_geoTopPoint (ledge top), EPawn.m_POutTopAnimOffset (85, 45.8, 192.1), m_NLOutTopAnimOffset (78, 0, 164).

## Build v12 (this patch)
- Bindings: X = wall hug (Q); both grips only grab (alt-fire unbound until Stage 6 weapons); left stick click = quick
  inventory; recenter moved to holding Y (the stick click's long press would fire while the inventory is held).
- Whistle: grip in front of the mouth (just under the goggle zone) taps V.
- Traversal module (stage5.traversal): gripping hands' world movement pulls Sam (opposite way): ladders/vertical pipes
  forward = up, pipes/ledges sideways in Sam's frame; capped 40 units ahead of him. Letting go with both hands (after
  holding) for 0.3 s: Jump on ladders, Duck on pipes/ledges. Pulling down 18 cm on a ledge: Jump (climb up; assumed).
  Grabbing a pipe or ledge needs a hand reached up with the grip held in the last 0.7 s, otherwise Duck as soon as the
  grab ends (logged). Legs-up: hands free.
- Camera: pull-up path (comfort.hoist_ms 1000: rise, then over the edge, to m_geoTopPoint + standing eye, 57 forward;
  logs the predicted-vs-real end); wall hug view faces away from the wall (perpendicular to Sam's along-wall yaw nearest
  the reverse of the approach), glided; head may lean back 10 cm (comfort.wall_head_room_m); pipes: the view keeps its
  heading when Sam turns round; legs-up: head frame pitched down comfort.feet_up_pitch_deg (90) over 0.5 s, eye 20 units
  below Sam's centre (estimate).
- Stick along walls, pipes, ledges: in the view's frame (camera::ViewYawRelative).
- Pauses: Strafe held on walls/pipes while moving (experiment: does it stop the turn-round? log "Sam turned round").
  The grab pauses (ladder 0.8 s, pipe 0.8 s, ledge 0.55 s) and the 2 s pull-up are the game's animations: not removed
  yet (the view no longer waits on the pull-up). Next: recon whether those states can be shortened.
- Two-hand thrust takes any *Npc* interaction and logs what's offered when there's none (pipe takedown recon).
Untested in the headset.
- v12b (user: "For the wall hug make it so you can move in either direction no matter what direction you're facing"):
  in s_SideToWall only movement along the wall counts: stick left/right = left/right with your back to the wall
  (whatever way you look); stick forward = along the wall the way you look (cosine of the look vs the wall axis).

## v12 in the headset -> v13 (2026-10-29, PLAYTEST-5g)
User: guard "right stick turns the view while the guard stays stationary"; "lock the distance the guard is in to where
the head is"; ladder from the top "plays a bit of an animation": put me on it at once, facing it, and move it exactly
with the hand (not through the floor at the bottom, straight off at the top); pipe: "trouble grabbing the pipe from
above make the radius bigger", Sam grabbed on a jump then let go at once: no jump grabs unless the player grabs, and move
exactly with the hands (not off the ends); "remove half the grab animation from guards"; comfort view off (profile).
Log: aTurn moved the controller only (learned ~27000 units/s) - Sam's body never turned standing still; every jump-grab
was refused (reach test: hand above eye height - too strict), then dropped; ladder top mount 2.1 s (bottom 0.8 s);
pull-up path end off by up to 1.4 m in Z on jump mantles (m_geoTopPoint isn't that ledge then).
Recon: Pawn.m_HandOverHandArmsRadius 16 at m_HandOverHandArmsZone (0, 0, 128) (local), NarrowLadder 15, Pipe 22; no
TimeDilation in SCCT; Actor.SetAnimRate(Channel, AnimRate) native.
v13: pipe grab zone = the reaching hand (shoulder height or up, grip held) with radius input.pipe_reach_m (0.40),
radius 0 otherwise (no jump grabs); SetAnimRate x comfort.anim_speed (2) on channel 0 during the guard grab (first
0.7 s), pipe/ledge grabs and pull-ups, x3 on ladder mounts (unverified: a native call through ProcessEvent); holding:
Sam is nudged (input.hold_turn_push 0.25) towards the view instead of aTurn; the head's forward offset at the grab is
locked (Sam walks the guard forward/back to keep it, view within 20 cm); slick profile: climb_tunnel 0, animation_fade off.
Next (after recon): ladders and pipes moved exactly by the hand (custom position, clamped to the ends).
- v13b recon (memprobe states with vectors, VR session): EPawn.m_geoTopPoint/m_geoBottomPoint = the current pipe's ends
  ((7682.5..7895, -4403.8, 1172.2); Sam hangs 128 below, ~22 from the ends) or ladder's ends (z -297.9 .. 22.1; Sam's
  centre from bottom + CollisionHeight (-208.4) to top - m_NarrowLadderArmsZone.Z 102.5 (-80.4)); m_geoNormal = the
  ladder's outward normal; Pawn.m_locationEnd = where a mount ends (known at its start); m_NLOutTopAnimOffset (78, 0,
  164) = the top exit. Ladder mount from the top: Sam stood 2.1 s, then moved onto the ladder. Guard (v12): standing
  still in s_Grab the pawn yaw never changed while the stick turned the view; it turned only while moving.
- v13b: ladders and hanging pipes move Sam directly by the hands' pull (input.exact_climb), clamped to the ends; pulling
  15 cm past the top climbs off (the game's exit, x3 animation, the view at the exit at once); pushing past the bottom
  steps off; ladder mounts put the view on the ladder at once, facing it (camera::SetViewTarget).

## v13 in the headset -> v14 (2026-10-29, PLAYTEST-5h)
User: pipe grabs from a jump "isn't working at all"; on ladders "it makes me look to the right of ladders and not
directly at them and when I reach the bottom I can't get off"; goggles should activate "about an [inch] from your eyes";
guard grab "completely broken could you revert it ... just make it so ... no matter what position you grab enemies in
they stay in that position"; the grab "didn't become any faster"; ledges: grab them and raise/lower yourself exact
distances.
Log: the game still grabbed pipes with the zone radius at 0 (the zone isn't what it checks) and then the "no hand" drop
fired; ladder mount from the top still 2.1 s and the guard grab unchanged: SetAnimRate through ProcessEvent does
nothing (natives probably don't run that way); the v13 push-to-turn sent Sam's yaw all round the compass (the game turns
him towards a push relative to his own facing: feedback).
v14: pipe grab zone/radius untouched (reverted); a grab counts as reached for if a hand was up with the grip held from
0.7 s before it started until it finished, else Sam lets go when it finishes. Ladder mount: the head's current yaw
becomes straight ahead (camera::FaceViewForward) so the view faces the ladder squarely; pushing past the bottom hands
over to the game's own step-off (aForward -1, no position writes). Goggle zone: within 13 cm ahead of the eyes
(was 30). Holding: v13's pushes and distance-lock walking reverted; the turn input turns Sam's pawn and controller yaw
together after the first 1.5 s of a grab (the guard should follow; v5's break was yaw writes during the grab), and the
view turns with him (no ViewYawLock in holding). SetAnimRate removed. Ledges: hanging, the hands lift/lower Sam exactly
between the hang and input.ledge_raise_m (0.9 m); 10 cm past the top climbs over; raised, no shimmying.
Open: animation speed (needs the mesh channel data in memory, not a script call).

## v14 in the headset -> v15 (2026-10-29, PLAYTEST-5i): climbing rebuilt after F.E.A.R. VR / Quake VR
User: "Are you able to look at any open source VR mods for inspiration on how to fix the climbing not working and
ladders not working?" -> "Yes, rebuild it".
Log (v14): jump-grabs still refused (no reach seen before the game's grab); pulling past the ladder top made Sam JUMP off
and regrab (the game's exit needs its own step position; v13's direct writes put him elsewhere); "both hands let go"
fired constantly while climbing hand over hand (0.3 s); jump pull-up view path off by 1.1-3.4 m (m_geoTopPoint stale).
References: DR-89/fear-vr src/common/climb_grip.h (ladders: input = the pulling hand's speed THIS frame, smoothed rise
80 ms / fall 20 ms, 60 ms coast; their two failed versions were ours: offset from the grab point ran on, banked pull
distance overshot rungs; no physics writes, the game's own ladder commands); vittorioromeo/quakevr vr_climb.cpp (body
moves opposite to the most-moving hand, passive hands don't drive, 0.4 s regrab delay, mantle = own 0.3 s up-then-over
path).
v15: ladders/pipes/ledge shimmy = the most-moving gripping hand's smoothed speed / the game's climbing speed there
(ladder 130, pipe 100, ledge 80 units/s), below 15 cm/s nothing; no position writes (the game keeps its ends, exits and
steps); letting go with both hands drops after 0.6 s; ledge raise/lower (exact) kept; jump-grab start logs each hand's
grip and height; pull-ups from a hang keep the predicted path, jump pull-ups follow Sam and glide onto the top in
comfort.hoist_glide_ms (350) when he lands.

## v15 in the headset -> v16 (2026-10-29, PLAYTEST-5j)
User: grabbing people from the pipe "when normally allowed isn't working"; ladder "my vision still aims to the right";
ledges "go back to before we started messing with the animation speeds"; guard grabs on the ground: "pull Sam's head
back about a foot and stop Sam's head from going through the guard's head"; pipe and ladder "feels a little floaty".
Log: jump-grabs had the hands up but the grip NOT held as the game grabbed ("grip 0 at -0.05 m"); ladder: controller
and pawn yaw only 2 deg apart (not the cause) - the view keeps the head's sideways room offset (up to 35 cm).
v16: ladder mount recentres yaw AND position (origin x/y = the head now, roomscale anchor re-init); ledges back to v12
(the game's hang, pull down 18 cm = climb up, sideways = shimmy); holding: view 30 cm back (comfort.hold_pullback_m
0.30), no forward lean of the head past Sam's eye; pipe/legs-up: both hands moving outward > 1 m/s = lunge -> interact
(NPC interaction preferred; logs what's offered); hand climbing smoothing 30/10 ms and x1.3 gain.

## v16 in the headset -> v17 (2026-10-30, PLAYTEST-5k)
User: ladder from the top "the vision will aim towards the right, make it always face the ladder at first"; the pipe
takedown worked but "the indicator for interactable objects wasn't working like everything else"; guard grab worked;
one pipe grab failed: "no matter what angle is jumped but if your hand grips a pipe it'll trigger the pipe grab".
Log: the pipe takedown is EProMoveInteraction (offered legs-up, guard below: over the 2 m marker range); a grab went
s_HandOverHand -> FeetUp in 17 ms (the end-of-grab check missed it).
v17: on reaching s_NarrowLadder from a mount the controller yaw is set to Sam's (the ladder) and the view recentred
again; markers: NPC and EProMoveInteraction at any distance, and hands/markers map through the legs-up pitch
(FeetUpTurn in TrackingToWorld/WorldToTracking); grab check: any gripping hand at any height counts, and the check
also runs on s_HandOverHandFeetUp.
