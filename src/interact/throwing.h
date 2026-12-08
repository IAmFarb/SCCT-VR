#pragma once
#include <cstdint>

// Stage 8e, throwing by hand (user, 2026-11-09: "trying to pick up objects so I can throw them but it seems to just drop.
// Look into if there's a way you can implement so the player can actually pick up the model of the throwable item and
// toss it themselves"). A pickup the hand took (touch) becomes Sam's hand item (EPawn.HandItem); while that hand's grip
// stays closed the item is taken off his animated hand and held in the real one. Let go: the game's own throw is set off
// (the fire button, the view turned along the throw - its sounds and the guards' hearing stay the game's), and the moment
// the item flies it's put where the hand let go of it with the hand's speed (input.throw_speed_scale).
namespace scctvr::throwing {

void NotePickup(int hand);  // touch: this hand just took a pickup (the next new hand item is the one it holds).
// 9c: touch, before the game's pickup: with the other hand already holding an item, this hand takes the pickup's object
// itself (held, and thrown by letting go). False: the game's own pickup as usual.
bool TakeSecond(int hand, uintptr_t interaction);
// Raw grips (before other jobs take them). adjustHeld / adjustTap: X held long / tapped (8g: the held item's placement).
void OnPlayerTick(uintptr_t controller, const bool grips[2], bool adjustHeld = false, bool adjustTap = false);
bool Adjusting();  // 8g: a held item is frozen for its placement.
bool Holding(int hand);  // This hand holds a throwable: its grip has no other job.
bool PickupPending();    // 9b: a pickup just taken, its hand item not turned up yet.
bool Busy();             // 9b: a pickup coming, an item held, or a throw under way (and just after): the gun waits.
int GadgetKinds();       // 9b: the kinds of grenade / flare Sam carries now (the gadget pouch is drawn while there are any).
void BeforeDraw();  // 8k: right before each Draw (the world ticked): a throw being set off stays at the hand.
bool HeldViewYaw(int32_t& yaw);  // 8p: while a throw waits on the game (and a moment after): the view's yaw to keep.

// 9d (the crash at exe+0x1E566C, twice: the game's collision hash walked onto a freed actor). In this game an actor's
// collision is one switch, Actor.bUseCollision, set through Actor.SetCollision(NewUseCollision) - which also puts it in or
// takes it out of the collision hash. An actor in the hash must only be moved by the engine (SetLocation): a Location
// written straight into it leaves the hash pointing at the old place, and once the actor is destroyed (a bottle that
// shattered) the hash holds a dead pointer.
bool ActorCollides(uintptr_t actor);           // Its bUseCollision is on (false if unreadable).
bool SetActorCollision(uintptr_t actor, bool on);  // Through the engine; false if it couldn't be called.
// 9d: this pickup interaction's thing is in a hand already (no marker, no grip for it).
bool HeldByHand(uintptr_t interaction);

}  // namespace scctvr::throwing

#include <string>
#include <vector>

#include "core/xr_math.h"

namespace scctvr::throwing {
// 8h (the hand editor's model capture): the throwable in `hand`, the frame its placement is relative to (the hand's
// grip, tracking space), the placement now and its settings keys (input.throw_adjust_<l|r>_ + x/y/z cm, q*, saved).
bool CaptureFrame(int hand, xrmath::Quat& baseQ, xrmath::Vec3& baseT, xrmath::Quat& adjQ, xrmath::Vec3& adjT, std::string& keys,
                  std::string& name, std::vector<uintptr_t>& actors);
}  // namespace scctvr::throwing
