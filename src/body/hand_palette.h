#pragma once
#include <cstdint>
#include <cmath>
#include <string>

#include "core/xr_math.h"

// Sam's real hands at the controllers (user, 2026-11-02: "We need to get Sams actual hands"). Recon (v22 scans): his
// body is one static vertex buffer (stride 36) drawn in chunks, skinned on the GPU; before each chunk the game uploads
// its bone palette as 3x4 matrices from c36 (19 slots). SetBoneScale shows up there. 6j: the palette is relative to
// the camera of the pass being drawn (its numbers are small and centred on the eye, and differ per eye), so:
//  - probes: one bone at a time is scaled to 0.5; the slots whose scale halves are that bone and its children (per
//    chunk), and the fixed point of the change is a joint in palette space, paired with that joint's world position
//    as seen from the same pass's camera;
//  - the pairs give the fixed map from camera space to palette space;
//  - every draw, each chunk's palette is edited: the hands' slots follow the controllers, each arm shrinks onto its
//    wrist, everything else onto one point (no stretched triangles).
namespace scctvr::handpal {

// Probe bones, in order.
enum Probe : int { kLHand = 0, kRHand, kLClavicle, kRClavicle, kHead, kLFoot, kRFoot, kLForearm, kRForearm, kLUpperArm, kRUpperArm, kLFinger0, kLFinger1, kLFinger2, kLFinger3, kRFinger0, kRFinger1, kRFinger2, kRFinger3,
                   // 7p ("the hand model has no fingers"): each finger's second joint too - unprobed, it was folded away.
                   kLFinger01, kLFinger11, kLFinger21, kLFinger31, kRFinger01, kRFinger11, kRFinger21, kRFinger31, kProbeCount };

struct Affine {  // y = m x + t
  double m[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
  double t[3] = {0, 0, 0};
};
Affine Mul(const Affine& a, const Affine& b);  // a after b
Affine Inverse(const Affine& a);
xrmath::Vec3 Apply(const Affine& a, const xrmath::Vec3& v);
// World -> a camera's own frame (UE axes: forward, right, up), from its location and rotator.
Affine CameraFromWorld(const double loc[3], const int32_t rot[3]);

// Game thread.
void Reset();  // Forget everything (a new Sam, or switched off).
// 8m: what the probes learned, kept over an alt-tab (the game's device made again, the same Sam) and put back.
void Keep();
bool Restore();  // False if nothing was kept.
void DropKept();
// 8o: what the probes learned, saved per outfit (SCCTVR/sam_hands.bin) and used again in later sessions: RestoreSaved
// (after a few of his draws) puts back a saved set that measured all of them; SaveCurrent saves this one.
bool RestoreSaved(const std::string& outfit);  // 9b/9c: only the set saved for this outfit on this level ("SamA@01_Lighthouse").
void SaveCurrent(const std::string& outfit);
void ForgetSaved(const std::string& outfit);  // 9c: that one set deleted (measured afresh next time).
bool LearnedSinceSave();  // 8p: a finger's open pose was learned since the last save.
// The probe whose bone is scaled now (-1: none), with its world position and its parent joint's.
void SetProbe(int probe, const xrmath::Vec3& bone = {}, const xrmath::Vec3& parent = {});
int ProbeSamples(int probe);  // Pivot samples taken so far.
// Fits camera space -> palette space from all samples (the bones or their parents, whichever fits): RMS error, units.
double Fit();
struct Targets {
  bool on = false;
  bool hidden = true;              // All of him onto one point (while probing, or when the fit failed).
  int debug = 0;  // 6q (body.hand_debug, live): 1 hands left where he has them, the rest hidden; 2 no edit; 3 hands moved, nothing hidden.
  Affine hand[2];                  // World-space change for each hand (its bone now -> the controller).
  // 7p: the same change in two parts - where the hand goes (the controller's frame at the wrist point) and where his
  // hand bone was this tick - so each draw can pin the hand to the controller with the bone only as a learned offset.
  Affine target[2], bone[2];
  bool frames[2] = {false, false};
  bool worldFixed[2] = {false, false};  // 8h: anchored where it took hold (a ledge, pipe, ladder): not moved with the mapping.
  xrmath::Vec3 wrist[2], rest;     // World points: each upper arm collapses onto its moved elbow (6o), the rest of him onto one.
  // 7y: the tracking -> world mapping these were made with (game tick); each draw moves them onto its own mapping.
  // 7z: each hand's finger curls now (thumb, index, middle, ring) - his fingers are drawn from recorded poses blended by
  // them (ownFingers), recorded while record (no gun out, standing or walking).
  float curl[2][4] = {{0, 0, 0, 0}, {0, 0, 0, 0}};
  bool ownFingers[2] = {false, false};
  bool record = false;
  // 8p (user: "the hands slowly gliding back in after using [the EEV]"): his hand bone vs his drawn palm (K) is learned only
  // while this is set - not in the EEV, whose pose taught it a wrong K that took seconds to unlearn after.
  bool learnK = true;
  bool crouched = false;  // 9h: Sam crouched (Pawn.bIsCrouched) - his hands broke while crouched (a Continue starts so).
  unsigned palmLearnFrames = 600;  // 9b: K learns from this many still frames, then stays (body.palm_learn_frames).
  bool learnOpen[2] = {false, false};  // 8p: this hand empty, him standing or walking: its fingers' open pose may be learned.
  double knuckleDeg = 55, tipDeg = 80, thumbDeg = 25, leftSign = 1;  // 7z: the bends at a full curl.
  double pinkySpreadDeg = 0;  // 8p: the little finger turned outward at its knuckle (body.pinky_spread_deg).
  // 9b: each finger's length (1 = as modelled; thumb, index, middle, little), body.finger_length_* - every level alike.
  double fingerLen[4] = {1, 1, 1, 1};
  bool jointBlend[2] = {false, false};  // 9b: an empty hand: jointDeg is its open shape, fistDeg its closed one; the curl blends.
  double fistDeg[2][4][2] = {{{NAN, NAN}, {NAN, NAN}, {NAN, NAN}, {NAN, NAN}}, {{NAN, NAN}, {NAN, NAN}, {NAN, NAN}, {NAN, NAN}}};  // 9b: NaN: the full curl.
  double spreadOpen[2][4] = {}, spreadFist[2][4] = {};  // 9b: an empty hand's fingers turned sideways (degrees, open and fist).
  double moveOpen[2][4][3] = {}, moveFist[2][4][3] = {};  // 9b: each finger moved whole (still-pose space, open and fist).
  // 9b: each knuckle (thumb, index, middle, little) in his hand bone's frame (t.bone's columns), world units.
  bool haveKnuckles[2] = {false, false};
  xrmath::Vec3 knuckleLocal[2][4];
  // 8k: a finger joint's bend set in the hand editor (degrees, [hand][finger][0 knuckle, 1 tip]); NaN: the curl decides.
  double jointDeg[2][4][2] = {{{NAN, NAN}, {NAN, NAN}, {NAN, NAN}, {NAN, NAN}}, {{NAN, NAN}, {NAN, NAN}, {NAN, NAN}, {NAN, NAN}}};
  bool haveMap = false;
  double mapBase[3] = {0, 0, 0};
  int32_t mapYaw = 0;
};
void Publish(const Targets& t);

// Render thread, before each draw of his body (stride-36 buffer) in pass `pass` (-1 mono, 0/1 eyes). `regs` are
// c36.. (19 slots x 3 registers), read and written in place. Returns true if they were changed (upload them).
// frame: the Present count (7q: the hand's learned offset moves once a frame, not once per draw of the same pose).
bool EditPalette(unsigned chunk, int pass, float regs[57][4], const float mvp[4][4], unsigned frame);

// 8h (the 3D hand editor): what one draw of his body did, kept while ExportWanted is set (the left eye's pass), so the
// editor can pose his hands the way EditPalette does: palm slots fixed, each finger slot = pinned palm x the finger's
// still pose turned at its knuckle and tip by the curl (about each joint's own axis and pivot, palette space).
struct HandExport {
  bool valid = false;
  float edited[57][4] = {};    // The palette as drawn.
  Affine worldFromPal;          // Palette space -> world, this draw.
  int slotHand[19] = {};        // -1: not a hand slot.
  int slotFinger[19] = {};      // -1: the palm (or not a finger), 0 thumb .. 3 ring+little.
  bool slotKnuckle[19] = {}, slotTip[19] = {};
  Affine rel0[19];              // The finger slot's still pose against the palm.
  bool pinned[2] = {false, false}, ownFingers[2] = {false, false};
  Affine palm[2];               // The pinned palm (palette space).
  bool haveJoint[2][4][2] = {};  // [hand][finger][0 knuckle, 1 tip]
  double jointAngle[2][4][2] = {};  // The probe's turn (radians, ~45 degrees).
  xrmath::Vec3 jointAxis[2][4][2], jointPivot[2][4][2];
  float curl[2][4] = {};
  double knuckleDeg = 55, tipDeg = 80, thumbDeg = 25, leftSign = 1, pinkySpreadDeg = 0;
  double fingerLen[4] = {1, 1, 1, 1};  // 9b.
  bool haveKnuckles[2] = {false, false};  // 9b: each knuckle and the palm's normal (still-pose space), for spreading fingers.
  xrmath::Vec3 knuckle[2][4], palmNormal[2];
};
void SetExportWanted(bool on);
bool LastExport(HandExport& out);  // The last draw's (valid only if it was a hand-holding draw of the left eye).
// 8h: palette space -> world for a skinned draw of this pass (c8-c11 `mvp`) - a guard's, for the model capture.
bool PaletteToWorld(const float mvp[4][4], int pass, Affine& out);

}  // namespace scctvr::handpal

namespace scctvr::handpal {
// 9b (glove swap): each palette slot's part of him in one of his draws (chunk = its minIndex, pass -1/0/1), as
// hand * 16 + role: kRolePalm, 1 + finger * 2 (+1 the tip), kRoleForearm, kRoleUpperArm, kRoleClavicle; -1 anything else.
// `gloves`: bit k set if hand k's glove is in it. False if the draw isn't known (not measured yet).
constexpr int kRolePalm = 0, kRoleForearm = 9, kRoleUpperArm = 10, kRoleClavicle = 11;
bool SlotRoles(unsigned chunkKey, int pass, int8_t roles[19], uint8_t& gloves);
}  // namespace scctvr::handpal
