#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Debug menu (user, 2026-11-02: "Add debug menu on main menu and pause screen that lets me start any level and enable
// god mode or enemies not noticing me ... Allow this to be a toggleable feature"): a panel beside the virtual screen in
// menus (drawn by xr_session), driven by the laser pointer. Actions run on the game thread (ProcessEvent hook).
namespace scctvr::debugmenu {

struct Row {
  std::string text;
  bool toggle = false;  // A switch (shown ON/OFF) rather than a button.
  bool on = false;
  bool slider = false;  // A slider: `value` shown on the right; the left half of the row lowers it, the right half raises it.
  std::string value;
};

// The panel's rows (title first). Changes bump Version() so the panel texture is redrawn.
std::vector<Row> Rows();
unsigned Version();
// The laser clicked row `index` (render thread): queued for the game thread.
void Click(int index, double across = 1.0);  // across: where along the row (0..1), for sliders.
// Every ProcessEvent (game thread): runs queued actions and keeps god mode applied. Cheap when idle.
void OnGameThread();
// Grab-drag bodies (the toggle; the dragging itself lives in traversal/bodies).
bool DragBodies();
// 7d: a body dragged by an arm or leg has that limb held straight from the shoulder or hip to the hand.
bool StiffLimbs();
// 7g: a dragged body keeps the pose it had at the grab (head, arms and legs held in the torso's frame); over StiffLimbs.
bool FreezeLimbs();
bool HoldGrabbedLimb();  // 7j: the grabbed arm or leg keeps its shape, held to the hand.
// The chosen frame cap (vr.fps_limit) kept in the widescreen fix's FPSLimit and the game's in-level MAXFPS
// (SplinterCell3.ini) at start, while playing and at exit; with none chosen, MAXFPS follows FPSLimit.
void SyncFrameRateCap();
// The cap written to the game's MAXFPS and the widescreen fix's FPSLimit for the chosen vr.fps_limit (0: none chosen).
int GameFrameCap();
void SyncRenderShape();  // 9b: the widescreen fix's ResX / ResY kept at vr.square_picture's (from the next launch).
// 7b: the headset's recommended per-eye size (OpenXR); with vr.render_resolution "headset" the game renders at it.
void SetHeadsetResolution(int w, int h);
// 7i: "key": value written into user.json (from other modules: the Sam capture turns its buffer copies off).
void SetUserSetting(const std::string& key, const std::string& valueText);
// 8i: a console command run through the engine on the game thread (the EEV's SwitchEEV).
bool RunCommand(const std::string& command);

}  // namespace scctvr::debugmenu
