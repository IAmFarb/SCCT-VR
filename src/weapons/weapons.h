#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "core/xr_math.h"
#include "render/gloves.h"
#include "render/mesh.h"

// Stage 6a, Sam's guns in the hands (user, 2026-11-02: "make a model of sams guns that I can grab off my body ... Also
// make separate models for when these hands are holding the guns. Also make the SC-20K support 2 handed handling").
// The pistol rides on the dominant thigh, the SC-20K across the back (its grip over the dominant shoulder). A grip at a
// holster takes that gun; letting go puts it back. With the SC-20K in one hand, the other hand's grip at its front
// module holds it there and the barrel points from the main hand through the support hand. The guns are the mod's own
// models (render/gun_models); firing and reloading go through the game in later steps (6b, 6c).
namespace scctvr::weapons {

enum Gun : int { kNone = 0, kPistol = 1, kRifle = 2 };

// Game thread, every tick, with the grips (hysteresis applied): grabs and releases.
// adjustHeld / adjustTap: 7n, the grip adjustment's long press (start) and short press (save).
// altTap: 7w, A pressed (the alternate fire; on ladders and pipes the mod fires the pistol's itself).
void OnPlayerTick(uintptr_t controller, const bool grips[2], bool reloadPressed = false, bool adjustHeld = false, bool adjustTap = false,
                  bool altTap = false);
// 7z: the hand on the SC-20K's front: its grip pose (tracking space) locked onto the front grip, turned with the gun.
bool SupportGripPose(int hand, xrmath::Quat& q, xrmath::Vec3& t);
// 8l: the front hand for the hand editor's capture: which hand, the gun's frame against the item frame, the hand in the gun's.
bool SupportFrame(int& hand, xrmath::Quat& gunQ, xrmath::Vec3& gunT, xrmath::Quat& relQ, xrmath::Vec3& relT);
// 7w: A is the alternate fire while a gun is in hand (no jump): the pistol's always, the SC-20K's only in two hands.
bool GunInHand();
bool GadgetBelt(xrmath::Vec3& at);  // 9b: the gadget pouch on his belt (tracking space).
bool WantsMagazine(int hand);  // 9b: the other hand's gun waits for a magazine (this hand's grip at the pouches is for that).
// 8b: the game's aim lowered for `ms` (so an interaction can run; it's raised again after).
void LowerFor(unsigned ms);
// 9c: the game still has a gun out as its weapon (EPlayerController.ActiveGun) - its next Interaction only puts it away.
bool GameGunOut(uintptr_t controller);
bool AltFireAllowed();
// 6x: with manual reloads on and a gun in hand, the reload button is the mod's (drops the magazine), not the game's.
bool TakesReload();
// Game thread, every ProcessEvent: right before the game's fire functions, the aim target at the laser's spot again,
// and the gun's spread taken over for the shot (7h). Returns kSkip for the game's own reloads with manual reloads on
// (the event isn't run), kTracked when AfterEvent must follow the event.
enum EventAction : int { kRun = 0, kSkip = 1, kTracked = 2 };
EventAction BeforeEvent(uintptr_t self, uintptr_t function);
void AfterEvent();
// True while `hand`'s grip is on a gun (holding it or supporting the SC-20K): its grip has no other job.
bool Holding(int hand);
// 7d: a gun is in a hand and the mod draws the game's own weapon for it: the scope button is left alone.
bool DrawsGameWeapon();
Gun Held(int hand);

// 7v: how closed each hand is for the job it's doing (holding the pistol, the SC-20K, its front, a magazine, the
// knife), 0 open .. 1 a fist; body.curl_<job>, -1 = the job's default. Set live with the thumbstick while an item is
// adjusted (X held), saved with it. Used by the gloves and Sam's own fingers.
enum HandJob : int { kJobNone = 0, kJobPistol, kJobRifle, kJobFront, kJobMag, kJobKnife, kJobCount };
HandJob JobOf(int hand);
float JobCurl(int hand);  // -1 when the job has no setting (or the hand has no job).
// 8h (user: a desktop tool "so I could control the hands and how they wrap around guns and items"): how closed one finger
// is for the hand's job, 0 open .. 1 closed, -1 when not set (the hand's openness decides). Fingers: 0 thumb, 1 index,
// 2 middle, 3 ring and little. body.finger_<job>_<thumb|index|middle|ring>.
float JobFinger(int hand, int finger);
// Game thread, each tick while an item is frozen for adjustment: `hand`'s stick up/down opens/closes it for `job`.
void CurlStick(int hand, HandJob job);
void SaveCurl(HandJob job);    // The live value stored (body.curl_<job>), at the adjustment's save.
void CancelCurl(HandJob job);  // The live value dropped, at the adjustment's cancel.
// An item (gun or magazine) is frozen for adjustment: the sticks set openness, not movement.
bool Adjusting();

// Render thread, per eye: the guns (held and holstered) in LOCAL space, and the hands' holding poses (finger poses,
// the support hand moved onto the front module). `aim` are the controllers' aim poses.
struct Pose {
  bool valid = false;
  xrmath::Quat orientation{0, 0, 0, 1};
  xrmath::Vec3 position{0, 0, 0};
};
void Compose(gloves::Hand hands[2], const Pose aim[2], const Pose& head, std::vector<mesh::Vertex>& out);
// 7g, render thread: with a game gun in hand, its aiming laser from the muzzle to where the shot lands (tracking space);
// green when the gun is at its most accurate (standing still, settled).
bool Laser(const Pose grip[2], const Pose aim[2], xrmath::Vec3& from, xrmath::Vec3& to, bool& green);
// Render thread: with a game gun in hand, where its ammo count floats (beside it, tracking space) and the text
// ("rounds in the magazine / spare rounds").
bool AmmoLabel(const Pose grip[2], const Pose aim[2], xrmath::Vec3& at, std::string& text);

}  // namespace scctvr::weapons

namespace scctvr::weapons {
// 8h (the hand editor's model capture): the gun in `hand` - its actors (the gun and its attachments), the frame its
// saved placement is relative to (the default hold, tracking space) and the placement now, and its settings keys
// (weapons.adjust_<gun>_ + x/y/z cm, qx/qy/qz/qw). False if that hand holds no gun.
bool CaptureFrame(int hand, xrmath::Quat& baseQ, xrmath::Vec3& baseT, xrmath::Quat& adjQ, xrmath::Vec3& adjT, std::string& keys,
                  std::string& name, std::vector<uintptr_t>& actors);
bool CaptureMagFrame(int hand, xrmath::Quat& baseQ, xrmath::Vec3& baseT, xrmath::Quat& adjQ, xrmath::Vec3& adjT, std::string& keys,
                     std::string& name, std::vector<uintptr_t>& actors);  // 8n: a magazine in that hand.
}  // namespace scctvr::weapons
