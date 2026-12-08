# How the Max Payne 2 VR mod grabs bodies (2026-11-04)

The mod is evilSheep's max-payne-2-vr. Its runtime source is not published: the repo has docs and releases only, and
its LICENSE.txt grants use and unmodified redistribution only. So it was not decompiled. Everything below comes from
two sources on the user's install:

- its own log, `maxpayne2vr.log` / `.previous.log`;
- the plain-text log format strings inside `maxpayne2vr.asi`.

## What its log shows

- **Grab target:** one rigid body of the ragdoll, the one nearest the hand. Proximity is 0.00-0.13 m, measured from
  an anchor on the controller's "handgrip" (about 10 cm forward). Mass is reported for the whole body (90 kg).
  Each hand grabs its own body (`VR_RAGDOLL_GRAB hand 0 body 3`, `hand 1 body 5`): two-handed carries.
- **How it moves:** "native point-impulse/velocity". The held body's velocity is set directly, and an impulse is
  queued **at the grip point**, not the body's centre, so the body also turns with the hand ("rotational grip").
- **Walking while carrying:** "locomotion impulse": Max's own movement is added, so a carried body keeps up.
- **Snag safety:** "forced release ... joint_gap 0.45 m": it lets go when the held point is 45 cm from the hand.
- **Throwing:** on the last release the hand's speed is multiplied by 1.25 (relative_speed 0.574 -> 0.718,
  0.851 -> 1.064) and given to the body, plus Max's speed. The thrown body then hits guards
  (`VR_RAGDOLL_COLLISION ... melee damage and falling knockdown`).
- **Extras:**
  - a held body works as a shield (`VR_HELD_SHIELD_BULLET`);
  - limbs touching people push them (`VR_RAGDOLL_CONTACT`).

## Engines

MP2 drives Havok through Remedy's own wrapper (`X_PhysicalSimulationMFC.dll`: X_RagdollInstance,
X_RigidBodyRagdollBone, X_Character::transmitImpactToRagdoll). SCCT drives Havok through Unreal and Ubisoft's
EPawn natives. So the techniques carry over, but no code would.

## What SCCT gives us

- **Script:** EPawn.ApplyHavokImpulse(havokIndex, Impulse) only, a centre impulse per part; and ApplyHavokSpasm.
- **Not in script:**
  - point impulses;
  - setting a part's velocity;
  - reading or setting its rotation.

  These would need the hkRigidBody pointers. Leads for finding them:
  - the pawn virtual that ApplyHavokImpulse calls;
  - the mesh instance's impulse queue at +0x238.

## Can be copied with what we have

1. Locomotion carry: add Sam's own velocity to every pushed part's wanted speed.
2. Two hands: each grips its own part.
3. Throw on release: hand speed x1.25 plus Sam's, as one last push on every part.
4. Forced release at about 45 cm (ours: body.drag_leash_cm 80).
