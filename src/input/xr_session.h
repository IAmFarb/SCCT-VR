#pragma once
#include <cstdint>

#include <string>
#include <vector>

#include "core/xr_math.h"
#include "input/action_map.h"

struct IDirect3DDevice9;

// The OpenXR session (Stage 1d: mono). Everything runs on the game's render thread, driven from
// IDirect3DDevice9::Present: poll events, submit the frame just drawn, then wait for and begin the
// next headset frame and read the head pose the next PlayerCalcView will use.
//
// The finished D3D9 frame reaches the headset through a CPU copy into a D3D11 swapchain image
// (D-005): D3D9 can't share textures with D3D11, and D3D9Ex would break the game's managed textures.
namespace scctvr::xr {

struct HeadPose {
  bool valid = false;
  xrmath::Quat orientation{0, 0, 0, 1};
  xrmath::Vec3 position{0, 0, 0};  // Metres, OpenXR LOCAL space.
};

// Call before the real Present. Returns true when the real Present must be skipped (in a stereo
// tick, the right pass's Present would show the left image; the monitor shows right eyes only).
bool OnPresent(IDirect3DDevice9* device);
void OnDeviceLost();  // Call before Reset and before a new device is created.

// Per-tick frame loop, driven by the UGameEngine::Draw hook (BUG-007: Draw presents the previous
// image, so images are captured right after each pass instead of at Present).
enum class FrameKind { Mono, Stereo, Screen };  // Screen: flat virtual screen (menus, cutscenes; BUG-011).
void SetInDraw(bool inDraw);                     // Draw hook brackets its passes (BUG-010).
bool TickBegin();                                // Before Draw. True if this tick goes to the headset.
// After a pass: copy the back buffer just drawn. drawPointer: paint the Windows cursor in (menus).
void CaptureEye(IDirect3DDevice9* device, int eye, bool drawPointer = false);
void TickEnd(FrameKind kind);                    // After the last pass: submit, then begin the next frame.

bool Running();                // Session running and frames flowing.
const HeadPose& Head();        // Head-centre pose predicted for the frame the game is about to render.
double MonoHFovDeg();          // Horizontal FOV for mono frames (matches the submitted layer).
bool ConsumeRecenterRequest(); // F8 pressed (or RequestRecenter) since the last call.
void RequestRecenter();        // Controller recenter action (Stage 4a).
// Comfort overlay (Stage 4a), 0..1 each: vignette darkens the edges of the view; fade darkens it all.
// Shown on first-person headset frames only (not on the virtual screen).
void SetComfortOverlay(float vignette, float fade);
// Interaction markers (Stage 5): tracking-space (LOCAL) positions to show the marker logo at, nearest
// first; at most 8 are drawn. Empty = none.
// 7h: `grab` marks a guard you can grab (the hands logo, markersgrab.png); the rest use markersinteract.png.
struct Marker {
  xrmath::Vec3 pos;
  bool grab = false;
};
void SetMarkers(const std::vector<Marker>& markers);
// Grab takedowns (PLAYTEST-5m): draw a stand-in hand at `xrPos` (tracking space) instead of the controller while
// set (re-set every tick; lapses after 200 ms). Used to lock the left hand to Sam's while he holds a guard.
void SetHandOverride(int hand, const xrmath::Vec3& xrPos);
// The takedown knife is drawn: show it in the right fist (re-set every tick; lapses after 200 ms).
void ShowKnife();
// 9c: the door action wheel (goggle lenses round a hub), held open at the hand that gripped. `key` names the set of
// lenses (rebuilt when it changes); icons are wheel::Icon values, labels the game's words. Set every tick; lapses
// after 200 ms unset.
struct WheelView {
  std::string key;
  std::vector<int> icons;
  std::vector<std::string> labels;
  xrmath::Quat orientation{0, 0, 0, 1};  // The wheel's face: +z towards the player.
  xrmath::Vec3 centre{};
  double size = 0.32;      // Across (m).
  int highlight = -1;      // The lens the hand glides to.
  xrmath::Vec3 cursor{};   // The hand's dot, on the wheel.
};
void SetWheel(const WheelView& view);
// 9c: the tarp cut guide: the glowing circle at `top` (tracking space), the line down to `bottom`, facing yaw `yaw`
// (radians about +y). Set every tick; lapses after 200 ms unset.
struct CutGuideView {
  xrmath::Vec3 top{}, bottom{};
  double yaw = 0;
  double progress = 0;  // 0..1 down the line.
  bool plunged = false;
};
void SetCutGuide(const CutGuideView& view);
// Lockpicking (5t): the virtual screen is a small one close in front (ui.lockpick_screen_*), not the menu screen.
void SetFloatingScreen(bool floating);

// Stereo (Stage 2). The Draw hook asks StereoReady(), then renders pass 0 (left) and pass 1 (right)
// with SetPass() around each, and -1 afterwards. The camera uses Eye(Pass()) during a pass.
bool StereoReady();
void SetPass(int pass);
int Pass();
HeadPose Eye(int eye);         // Eye pose in LOCAL space (head + IPD offset).
double StereoHFovDeg();        // Symmetric horizontal FOV covering both eyes' FOVs.
double RenderAspect();         // Width/height of the image the game renders (and we submit).

// Controllers (Stage 3). Read once per headset frame (in BeginNextFrame); zeroed when not visible.
struct HandPoses {
  HeadPose grip;  // Palm/grip pose, LOCAL space.
  HeadPose aim;   // Pointing ray pose, LOCAL space.
};
bool ControllersReady();
bool PresentedOutsideDraw(unsigned withinMs);  // 8g: a video or loading frame was shown that recently.
void Controls(input::HandControls out[2]);  // Raw per-hand controls, [input::kLeft], [input::kRight].
const HandPoses& Hand(int hand);     // 8n: with the hand's offset while it holds a gun (SetHandOffset), 9b: and its two-hand turn.
const HandPoses& RawHand(int hand);  // The controller itself.
const HandPoses& HandNoSwing(int hand);  // 9b: with the offset but not the two-hand turn (what the turn is worked out from).
// 9b: the SC-20K in two hands - the trigger hand's whole pose (Sam's hand and the gun as one) turned about its grip point,
// in the grip's frame, so the gun's front lies towards the other hand; the gun never turns inside his hand.
// 9b: the rifle in two hands: hand `hand` turns (about its grip) so the gun's front - `front` in its grip's frame - points
// at hand `support`, worked out from the controllers each time the hand is read (not once a tick: that lagged).
void SetHandSwing(int hand, bool on, const xrmath::Vec3& front = {0, 0, 0}, int support = -1);
void SetViewZoom(double z);  // 9b: the headset shows the eye images z times bigger (the EEV's zoom; 1 = none).
void SetHandOffset(int hand, bool on, const xrmath::Quat& q = {0, 0, 0, 1}, const xrmath::Vec3& t = {0, 0, 0});  // Grip frame, metres.
const std::string& ControllerFamily();      // "touch", "index", "frame", ... (detected profile)
void Pulse(int hand, float strength, float seconds);  // Haptics, scaled by input.haptic_strength.
// Laser pointer: where `hand`'s aim ray hits the virtual screen (u, v in 0..1, top-left origin).
// False when no screen is showing or the ray misses it.
bool PointerOnScreen(int hand, double& u, double& v);
// The debug menu panel (menus, debug.menu): true while `hand`'s aim ray is on it, with the row under the ray.
bool PointerOnDebugPanel(int hand, int& row, double* across = nullptr);  // across: 0..1 along the row (sliders).

}  // namespace scctvr::xr
