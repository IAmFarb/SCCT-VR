// Stage 3b: thumbstick locomotion and turning.
// The game's own bindings write analog movement straight into PlayerController.aForward/aStrafe in
// [-1, 1] (SplinterCell3User.ini: "Axis aForward Speed=+1.0", JoyY=Axis aForward). UInput fills them
// before the PlayerTick event, so adding the stick here, just before PlayerTick runs, is exactly
// what a gamepad does. Keyboard and mouse keep working alongside.
// Turning rotates the body (controller Rotation.Yaw) directly: snap by comfort.snap_degrees or
// smooth at comfort.smooth_turn_dps. Feature flag: stage3.locomotion.
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "core/json.h"
#include "core/mod.h"
#include "core/ticks.h"
#include "core/ue_reflect.h"
#include "input/dinput_inject.h"
#include "core/xr_math.h"
#include "debug/debug_menu.h"
#include "diagnostics/log.h"
#include "input/action_map.h"
#include "comfort/comfort.h"
#include "gestures/gestures.h"
#include "interact/doors.h"
#include "interact/markers.h"
#include "interact/touch.h"
#include "body/sam_hands.h"
#include "interact/bodies.h"
#include "weapons/weapons.h"
#include "interact/grab_takedown.h"
#include "traversal/traversal.h"
#include "input/buttons.h"
#include "input/xr_session.h"
#include "ui/action_wheel.h"
#include "ui/wrist.h"
#include "interact/throwing.h"
#include "interact/model_capture.h"

namespace scctvr::camera {
bool CallFunction(uintptr_t object, uintptr_t function, void* parms);  // camera_hook (8o: the EEV handler).
void SetEevZoom(double z);  // camera_hook (8p: the headset view's zoom in the EEV).
int32_t HeadYawRelative();  // Head yaw relative to the body, UE units (0 = facing where Sam faces).
int32_t RecenterYaw();      // Tracking-space yaw that counts as "forward".
int32_t ViewYawRelative();  // The view's yaw relative to Sam's body (head included), UE units.
int32_t WallYawRelative();  // Wall hug: the away-from-the-wall yaw relative to Sam's body, UE units.
void TurnView(int32_t delta);  // Turn the view only (Sam keeps his heading).
bool ScreenContext();
void ForceScreen(bool on);  // 8h: the objectives screen on the virtual screen.
xrmath::Vec3 RoomscaleTarget();             // Stage 4 roomscale: where the head leads Sam (world units).
void SetStickDriving(bool driving);          // Stage 4 roomscale: the stick moves Sam, the view rides along.
}

namespace scctvr::dinput {
bool Install();
}
namespace scctvr::pointer {
void Init();
void TapEscape();
void TapKey(WORD vk);  // 8h.
void MouseMove(int dx, int dy);  // Relative mouse motion into the game (raw input).

}

namespace scctvr::locomotion {
namespace {

input::ActionMap g_map;
bool g_mapLoaded = false;
int g_offForward = -1, g_offStrafe = -1, g_offRotation = -1, g_offTurn = -1, g_offPawnL = -1;
int g_offStrafeButton = -1;  // PlayerController.bStrafe (ByteProperty): the game's "Strafe" button.
bool g_snapArmed = true;
DWORD g_strafeHoldUntil = 0;  // Strafe stays held until then (grace after the stick centres).
DWORD g_lastLog = 0;
bool g_wasHolding = false;  // Last tick was a holding state (s_Grab...).

void LoadBindings() {
  json::Value doc;
  std::string err;
  const std::wstring path = mod::DataDir() + L"\\bindings.json";
  if (!json::ParseFile(path, doc, err) || !g_map.Load(doc, err)) {
    LOG_E("input", "bindings.json: %s; controller actions disabled", err.c_str());
    return;
  }
  g_mapLoaded = true;
  LOG_I("input", "bindings.json loaded: %u actions", static_cast<unsigned>(g_map.Actions().size()));
}

// PLAYTEST-5d ("when standing still and moving the camera with the right thumbstick the guard doesn't
// move with the camera"): writing the body yaw in s_Grab turns the view but not Sam and the guard, as the
// grab only turns them by the game's own turn axis. So holding states turn through aTurn; its scale
// (yaw units per second per unit of aTurn) is learned from how far the yaw really moved last tick. If the
// game never responds, the old direct write comes back.
struct TurnAxis {
  double gain = 8000;  // PLAYTEST-5d log: ~6000-8200 (UE2's 32 was far off: the first turn jumped), refined live.
  int32_t lastYaw = 0;
  float lastTurn = 0;
  double lastDt = 0;
  int ignored = 0;  // Ticks the game didn't turn for a sizeable aTurn.
} g_turnAxis;

[[maybe_unused]] bool AxisTurn(uintptr_t controller, double unitsPerSec, double dt) {  // Unused since 5g (kept for recon).
  TurnAxis& t = g_turnAxis;
  const int32_t yaw = ue::Read<int32_t>(controller + g_offRotation + 4);
  if (t.lastTurn != 0 && t.lastDt > 0 && std::fabs(t.lastTurn * t.gain * t.lastDt) > 20) {
    const double est = static_cast<int16_t>(static_cast<uint16_t>(yaw - t.lastYaw)) / (t.lastTurn * t.lastDt);
    if (est > 1) {
      t.gain += (std::clamp(est, 1.0, 65536.0) - t.gain) * 0.3;
      static DWORD lastLog = 0;
      if (GetTickCount() - lastLog > 2000) lastLog = GetTickCount(), LOG_I("input", "holding: turning via aTurn, %.0f yaw units/s per unit", t.gain);
      t.ignored = 0;
    } else if (++t.ignored == 30) {
      LOG_W("input", "holding: the game ignores its turn axis; turning the body directly");
    }
  }
  t.lastYaw = yaw, t.lastDt = dt, t.lastTurn = 0;
  if (g_offTurn < 0 || t.ignored >= 30 || unitsPerSec == 0) return false;
  t.lastTurn = static_cast<float>(unitsPerSec / t.gain);
  *reinterpret_cast<float*>(controller + g_offTurn) += t.lastTurn;
  return true;
}

// Radial dead zone with rescale, so small stick drift does nothing and full tilt is still 1.
void DeadZone(float& x, float& y, float dz) {
  const float m = std::hypot(x, y);
  if (m <= dz) {
    x = y = 0;
    return;
  }
  const float s = std::min(1.f, (m - dz) / (1.f - dz)) / m;
  x *= s;
  y *= s;
}

// PLAYTEST-3d: reversing the stick paused ~0.4 s because Sam's body turns 180 degrees at a fixed
// native rate (~470 deg/s) and walks along its facing, an arc (memprobe watch; bStrafe doesn't stop
// it, and RotationRate isn't exposed). His body is hidden and the view follows the head, so on a
// sharp reversal during plain walking the mod turns the body to the new direction at once. Guarded
// to the walking state, so wall-hugging, ladders, pipes and ledges keep the game's own facing.
void QuickReverse(uintptr_t controller, float aForward, float aStrafe) {
  static int offPawn = -2, offPhysics = -1;
  static uintptr_t walkingState = 0;
  if (offPawn == -2) {
    offPawn = ue::OffsetOf("Controller", "Pawn");
    offPhysics = ue::OffsetOf("Actor", "Physics");
  }
  if (offPawn < 0 || offPhysics < 0 || aForward * aForward + aStrafe * aStrafe < 0.09f) return;
  const uintptr_t pawn = ue::Read<uintptr_t>(controller + offPawn);
  if (!pawn || ue::Read<uint8_t>(pawn + offPhysics) != 1) return;  // PHYS_Walking
  // The controller's script state: UObject::StateFrame (+0xC) -> FStateFrame::StateNode (+0x1C).
  const uintptr_t state = ue::Read<uintptr_t>(ue::Read<uintptr_t>(controller + 0xC) + 0x1C);
  if (!state) return;
  if (state != walkingState) {
    if (ue::ObjName(state) != "s_PlayerWalking") return;
    walkingState = state;
  }
  const int32_t ctrlYaw = ue::Read<int32_t>(controller + g_offRotation + 4);
  int32_t& pawnYaw = *reinterpret_cast<int32_t*>(pawn + g_offRotation + 4);
  const int32_t target = ctrlYaw + static_cast<int32_t>(std::atan2(aStrafe, aForward) * 32768.0 / 3.14159265358979);
  const int16_t diff = static_cast<int16_t>(static_cast<uint16_t>(target - pawnYaw));  // Wrapped to +-32768.
  // 9g (user: "it would go between the snappier movement we're supposed to have to the weighted movement"): only
  // reversals (over 120 deg) were instant; any smaller change of direction had Sam turn at the game's fixed
  // ~470 deg/s and walk a curve along his facing meanwhile (the log: his velocity off his facing for up to ~1 s).
  // Now any change over input.quick_turn_deg (10) faces the new direction at once.
  const double turnDeg = std::clamp(static_cast<double>(mod::Cfg()->GetFloat("input.quick_turn_deg", 10.0)), 0.0, 180.0);
  if (std::abs(diff) > static_cast<int>(turnDeg * 65536.0 / 360.0)) pawnYaw = target;
}

// Stage 4 roomscale v3: walking in the room walks Sam. The camera keeps the view 1:1 with the head and
// reports how far it leads Sam's eye (beyond a small free lean); this walks Sam towards it with
// stick-like input proportional to the lead, so he eases in and stops smoothly. Blocked by a wall, he
// stays put and the camera holds the view at its radius. The stick takes precedence while it's used.
void RoomscaleWalk(uintptr_t controller, bool stickIdle, float& addForward, float& addStrafe) {
  addForward = addStrafe = 0;
  camera::SetStickDriving(!stickIdle);
  if (!stickIdle) return;
  // 9d (user: "When I climb ladders physically check for what's knocking me off at the top"; the log: every climb-off
  // started by the hands went s_NarrowLadder -> s_PlayerJumping within ~100 ms, every one by the stick worked): the
  // climb-off moves the view to where Sam will stand, so the head "led" Sam and this walk added forward AND sideways
  // input on the ladder - the sideways let go of it (with the stick held this walk is off, which is why those worked).
  // Never on a ladder, pipe or ledge, nor while the hands climb.
  {
    const std::string& st = comfort::LiveState(controller);
    if (traversal::HandsClimbing() || st.find("Ladder") != std::string::npos || st.find("Ledge") != std::string::npos ||
        st.find("HandOverHand") != std::string::npos || st == "s_Pipe")
      return;
  }
  const xrmath::Vec3 t = camera::RoomscaleTarget();
  const double len = std::hypot(t.x, t.y);
  if (len < 0.5) return;
  const double yaw = xrmath::ToRadians(ue::Read<int32_t>(controller + g_offRotation + 4)), c = std::cos(yaw), s = std::sin(yaw);
  const double mag = std::min(1.0, len / 20.0) / len;  // 20 cm ahead of Sam = full walking input.
  addForward = static_cast<float>((t.x * c + t.y * s) * mag);
  addStrafe = static_cast<float>((-t.x * s + t.y * c) * mag);
}

// Diagnostics (PLAYTEST-3d: "a slight pause" on a fast forward-to-back flick, still there with the
// Strafe grace). For 1.5 s after the stick reverses, logs per tick what Sam is asked to do and does.
void ReverseProbe(uintptr_t controller, float forward, float strafe) {
  static float lastF = 0, lastS = 0;
  static DWORD until = 0, start = 0;
  static int offPawn = -2, offVel = -1, offAcc = -1;
  if (offPawn == -2) {
    offPawn = ue::OffsetOf("Controller", "Pawn");
    offVel = ue::OffsetOf("Actor", "Velocity");
    offAcc = ue::OffsetOf("Actor", "Acceleration");
  }
  const DWORD now = GetTickCount();
  const bool wasMoving = lastF * lastF + lastS * lastS > 0.25f, moving = forward * forward + strafe * strafe > 0.25f;
  if (wasMoving && moving && lastF * forward + lastS * strafe < 0) {  // Direction flipped by more than 90 degrees.
    start = now;
    until = now + 1500;
    LOG_D("input", "reverse probe: stick (%.2f, %.2f) -> (%.2f, %.2f)", lastS, lastF, strafe, forward);
  }
  if (moving || !wasMoving) lastF = forward, lastS = strafe;  // Keep the last real direction across the centre.
  if (static_cast<int32_t>(until - now) <= 0 || offPawn < 0 || offVel < 0) return;
  const uintptr_t pawn = ue::Read<uintptr_t>(controller + offPawn);
  if (!pawn) return;
  const int32_t yaw = ue::Read<int32_t>(pawn + g_offRotation + 4);
  const double a = xrmath::ToRadians(yaw);
  const double vf = ue::Read<float>(pawn + offVel) * std::cos(a) + ue::Read<float>(pawn + offVel + 4) * std::sin(a);
  const double acc = offAcc >= 0 ? std::hypot(ue::Read<float>(pawn + offAcc), ue::Read<float>(pawn + offAcc + 4)) : -1;
  LOG_D("input", "reverse probe +%4lu ms: aForward %.2f aStrafe %.2f bStrafe %d | velocity along body %.0f (speed %.0f) accel %.0f",
        now - start, ue::Read<float>(controller + g_offForward), ue::Read<float>(controller + g_offStrafe),
        g_offStrafeButton >= 0 ? ue::Read<uint8_t>(controller + g_offStrafeButton) : -1, vf,
        std::hypot(ue::Read<float>(pawn + offVel), ue::Read<float>(pawn + offVel + 4)), acc);
}

}  // namespace

void Init() {
  g_offForward = ue::OffsetOf("PlayerController", "aForward");
  g_offStrafe = ue::OffsetOf("PlayerController", "aStrafe");
  g_offRotation = ue::OffsetOf("Actor", "Rotation");
  g_offStrafeButton = ue::OffsetOf("PlayerController", "bStrafe");
  g_offTurn = ue::OffsetOf("PlayerController", "aTurn");
  g_offPawnL = ue::OffsetOf("Controller", "Pawn");
  LOG_I("input", "locomotion offsets: aForward +0x%X aStrafe +0x%X Rotation +0x%X bStrafe +0x%X", g_offForward,
        g_offStrafe, g_offRotation, g_offStrafeButton);
  LoadBindings();
  pointer::Init();
  if (mod::Cfg()->Feature("stage3.virtual_input")) dinput::Install();
}

// Called on the game thread just before a PlayerTick event runs on `controller`.
int32_t g_yawEnd = 0;  // 9b: Sam's heading as the turn code left it last tick.
bool g_yawEndSet = false;  // (Last tick reached it - not an early return: the EEV, the quick inventory ...)
bool g_eevStickLeave = false;  // 8p: the dominant stick pulled down in the EEV: leave it (not a crouch).

void OnPlayerTick(uintptr_t controller, float dt) {
  if (!g_mapLoaded || g_offForward < 0 || g_offStrafe < 0 || g_offRotation < 0) return;
  if (!xr::ControllersReady()) return;
  auto cfg = mod::Cfg();
  input::HandControls hands[2];
  xr::Controls(hands);
  const int dominant = cfg->GetEnum("input.dominant_hand", "right") == "left" ? input::kLeft : input::kRight;
  g_map.Update(hands, xr::ControllerFamily(), dominant, dt);

  // Menus (virtual screen): the laser pointer (driven from the Draw hook) handles the controllers.
  if (camera::ScreenContext()) {
    comfort::OnScreenMoment();
    markers::Clear();
    actionwheel::Close();
    return;
  }
  if (g_map.Get("game_pause").justPressed) pointer::TapEscape();  // Opens the game's pause menu.
  if (g_map.Get("objectives").justPressed) pointer::TapKey(VK_F1), camera::ForceScreen(true);  // 8g: the OPSAT (objectives) - left menu tap (8h: on the virtual screen).
  gestures::OnPlayerTick(controller);  // Stage 5a: grab the goggles (grip), slide them down or up.
  float climbF = 0, climbS = 0;  // Stage 5f: the hands climbing (ladders, pipes, ledges).
  // 8f (user: "make B the drop clip button"): with a gun in hand (manual reloads on), B drops its magazine and isn't the
  // game's interact button (Y still drops it too; interactions with a gun out go by the hands).
  const bool bDropsMag = cfg->GetBool("input.b_drops_magazine", true) && weapons::TakesReload();
  // 9e (user: "when I hit the B button on my right controller it picks up stuff, do not have the B button interact with the
  // environment"): B is no longer the game's Interaction (doors, pickups, the interaction menu, the tarp) - the hands do
  // that. It still drops the magazine. There is no setting for the old B (user: "get rid of old b button").
  // Holding a guard or carrying a body, B is still the game's (interrogate, put down).
  const bool bWorld = comfort::IsHoldingState(comfort::LiveState(controller));
  {  // Stage 5c: grip near a door, keypad, switch or pickup uses it (hands holding the goggles excepted).
    static bool grips[2] = {false, false};
    bool skip[2];
    for (int k = 0; k < 2; ++k) {
      grips[k] = grips[k] ? hands[k].grip > 0.4f : hands[k].grip > 0.6f;  // Same hysteresis as the action map.
      // Holding a guard (5m): the grips are for the takedown (left holds him, right punches / the knife), not interactions.
      skip[k] = gestures::HoldingGoggles(k) || traversal::HandsClimbing() || comfort::IsHoldingState(comfort::LiveState(controller)) ||
                bodies::Dragging(k);
    }
    // 9c: a grip holding the door action wheel open is the wheel's alone (it sees the grip itself, to tell the let-go).
    const bool wheelGrips[2] = {grips[0], grips[1]};
    for (int k = 0; k < 2; ++k)
      if (actionwheel::Holding(k)) grips[k] = false, skip[k] = true;
    // 8e: a hand holding a picked-up throwable keeps it until it lets go (the throw); its grip has no other job.
    throwing::OnPlayerTick(controller, grips, g_map.Get("grip_adjust").justPressed, g_map.Get("wall_hug").justPressed);
    for (int k = 0; k < 2; ++k)
      if (throwing::Holding(k)) grips[k] = false, skip[k] = true;
    // Stage 6a: a grip at a holster takes that gun; a hand on a gun has no other grip job (doors, climbing, bodies...).
    // 7n: the off hand's X - held, the grip adjustment starts; tapped, it's saved (wall hug is off while a gun is held).
    weapons::OnPlayerTick(controller, grips, g_map.Get("reload").justPressed || (bDropsMag && g_map.Get("interact").justPressed),
                          g_map.Get("grip_adjust").justPressed, g_map.Get("wall_hug").justPressed,
                          g_map.Get("alt_fire").justPressed);
    modelcap::Tick(controller);  // 8h: the hand editor's model capture (asked for by the desktop tool).
    // 7w: A with the SC-20K in one hand: no alternate fire (it needs two hands) - a short buzz says so.
    if (g_map.Get("alt_fire").justPressed && weapons::GunInHand() && !weapons::AltFireAllowed())
      for (int k = 0; k < 2; ++k)
        if (weapons::Held(k) == weapons::kRifle) xr::Pulse(k, 0.3f, 0.04f);
    for (int k = 0; k < 2; ++k)
      if (weapons::Holding(k)) grips[k] = false, skip[k] = true;
    bodies::OnPlayerTick(controller, grips);  // Debug menu: drag knocked-out / dead bodies by hand (Havok ragdoll).
    traversal::OnPlayerTick(controller, grips, weapons::Adjusting() || takedown::KnifeAdjusting() ? 0.f : g_map.Get("move").y, climbF, climbS);
    takedown::OnPlayerTick(controller, grips, g_map.Get("grip_adjust").justPressed, g_map.Get("wall_hug").justPressed);  // Grab takedowns by hand (7p: knife adjustment).
    body::HandAdjustTick(g_map.Get("grip_adjust").justPressed && !weapons::Adjusting() && !throwing::Adjusting() && !takedown::KnifeAdjusting() &&
                             !takedown::KnifeDrawn(),
                         g_map.Get("wall_hug").justPressed);  // 8m/8n: the hands' offsets (a gun hand with its gun).
    touch::OnPlayerTick(controller, grips, skip);
    actionwheel::OnPlayerTick(controller, wheelGrips, g_map.Get("interact").justPressed && !bDropsMag && bWorld);  // 9c: the door action wheel (opened by touch) and the tarp knife cut.
    wrist::OnPlayerTick(controller, g_map.Get("item_menu").justPressed, g_map.Get("interact").pressed && !bDropsMag && bWorld);  // 8: the watch.
    {  // 8a (user: "make it so pulling the right stick down functions as the crouch/standing button as clicking in right
       // stick used to"): the dominant stick pulled down (mostly down, past 0.75; back above 0.4 to arm again) taps Duck.
      static bool down = false;
      const input::HandControls& h = hands[dominant];
      const bool pulled = down ? h.stickY < -0.4f : (h.stickY < -0.75f && std::fabs(h.stickY) > 1.5f * std::fabs(h.stickX));
      if (pulled && !down && cfg->GetBool("input.stick_down_crouch", true) && !weapons::Adjusting() && !takedown::KnifeAdjusting() &&
          !g_map.Get("quick_inventory").pressed) {  // (The open quick inventory uses this stick to pick.)
        xr::Pulse(dominant, 0.2f, 0.03f);
        if (comfort::LiveState(controller) == "s_EEV") {
          g_eevStickLeave = true;  // 8p: in the EEV it leaves it (the game's crouch there only stood him up).
        } else {
          buttons::Tap("crouch");
          LOG_I("input", "dominant stick pulled down: crouch / stand");
        }
      }
      down = pulled;
    }
    markers::OnPlayerTick(controller);  // Stage 5: the user's logo at nearby interactable objects.
    body::OnPlayerTick(controller);     // Sam's own hands at the controllers (experimental, body.sam_hands).
  }
  // Doors: the interact button opens them itself (tap: normal, hold: slow), not through the game's walk-up.
  doors::OnPlayerTick(controller, g_map.Get("interact").pressed && !bDropsMag && bWorld);
  // A grip holding the goggles or using an interaction must not also do its own job (quick inventory, alt-fire).
  const auto holdingGrip = [&](const std::string& action) {
    if (action == "interact" && doors::ConsumingInteract()) return true;  // The door handles this press.
    if (action == "interact" && actionwheel::TakesInteract()) return true;  // 9c: at a tarp it brings up the knife's cut circle.
    if (action == "interact" && bodies::BlockPickup(controller)) return true;  // Dragging on: no pickup of a body.
    if (action == "reload" && weapons::TakesReload()) return true;  // 6x: the mod drops the magazine instead.
    // 7w: A is the alternate fire while a gun is in hand (the pistol, or the SC-20K in two hands), never a jump.
    if (action == "jump" && weapons::GunInHand()) return true;
    // 8a: the right stick click opens the item list on the watch (no crouch from it); the right trigger picks there.
    if (action == "crouch" && cfg->GetBool("hud.wrist", true) && cfg->GetBool("hud.item_menu", true)) return true;
    // 9a: only when that trigger is the one picking on the watch (with the watch on the right wrist, the left one picks).
    const int fireHand = cfg->GetEnum("input.dominant_hand", "right") == "left" ? input::kLeft : input::kRight;
    const bool pickIsFire = wrist::PickHand() == fireHand;
    if (action == "fire" && pickIsFire && wrist::MenuOpen() && comfort::LiveState(controller) != "s_EEV") return true;
    if (action == "interact" && bDropsMag) return true;  // 8f: B drops the magazine.
    if (action == "interact" && !bWorld) return true;  // 9e: B isn't the game's Interaction.
    if (action == "interact" && wrist::SuppressInteract()) return true;  // 8c: a row chosen on the watch: let go (runs it).
    // 8p (user: in the EEV "it wasn't letting me scan stuff"; the log: no Fire at all while in it): in the EEV the trigger is
    // always the game's Fire (its scan/hack), never the watch's.
    const bool inEev = comfort::LiveState(controller) == "s_EEV";
    if (action == "fire" && pickIsFire && wrist::TakesTrigger() && !inEev) return true;  // (The trigger chooses there.)
    if (action == "alt_fire" && !weapons::AltFireAllowed()) return true;
    // 8i (user: "the trigger to knock out is still happening, I want it entirely gesture based"): holding a guard, the
    // fire buttons are the game's knock-out / kill - only the punch and the knife stab do that now (their own taps pass).
    if ((action == "fire" || action == "alt_fire") && cfg->GetBool("input.grab_gestures_only", true)) {
      const std::string& st = comfort::LiveState(controller);
      // 8l: with the pistol up (s_GrabTargeting and a gun in hand) Fire shoots it - the trigger goes through.
      if (st == "s_Grab" || (st == "s_GrabTargeting" && !weapons::GunInHand())) return true;
    }
    // 8i (user: "hitting up on the right stick pulled up the goggles instead of the EEV"): the game's EEVMode key is
    // "SwitchHeadset 0" (the goggles, up or down) - the EEV is its own command, run directly instead (below).
    if (action == "eev_vision" && cfg->GetBool("input.eev_command", true)) return true;
    if (action == "wall_hug" && (weapons::DrawsGameWeapon() || takedown::KnifeDrawn() || throwing::Holding(0) || throwing::Holding(1) || body::HandAdjusting())) {  // 7n/7p: X adjusts the gun or knife held.
      if (g_map.Get("wall_hug").justPressed)  // 9f: why X didn't hug the wall.
        LOG_I("input", "X: no wall hug (%s)", weapons::DrawsGameWeapon() ? "a gun in hand" : takedown::KnifeDrawn() ? "the knife drawn" :
                                              body::HandAdjusting() ? "hand adjustment" : "holding a throwable");
      return true;
    }
    // 7d: the mod raises the game's weapon itself. 7i (user: "left trigger activates the original games aiming, stop
    // that"): the trigger never does - the guns are drawn from the holsters (the mod's own taps still go through).
    if (action == "scope" && (weapons::DrawsGameWeapon() || cfg->GetBool("weapons.enabled", true))) return true;
    const std::string b = g_map.BindingFor(action);
    for (const int hand : {input::kLeft, input::kRight}) {
      if (!gestures::HoldingGoggles(hand) && !touch::Holding(hand) && !actionwheel::Holding(hand)) continue;
      if (b.find(hand == input::kLeft ? "left.grip" : "right.grip") != std::string::npos ||
          b.find(hand == dominant ? "dominant.grip" : "off.grip") != std::string::npos)
        return true;
    }
    return false;
  };
  if (cfg->Feature("stage3.buttons")) buttons::Update(g_map, holdingGrip);  // Crouch, jump, interact, fire...
  // 8n/8o (user: "EEV button just triggers the goggles and not the EEV function"; before, every "SwitchEEV" left Sam in
  // s_PlayerWalking): the game's EEV key (4, "Button bDPadUp | SwitchHeadset 0") only lowers the goggles in this build. So
  // (input.eev_mode "direct") the controller's own EEV handler, EPlayerController.ProcessEEV, is called; if Sam isn't in
  // s_EEV 0.3 s later he's sent there (GotoState s_EEV). Leaving: ProcessEEV again, then back to walking. Each step is
  // logged. input.eev_mode "key" presses the game's key instead (held input.eev_hold_s).
  static DWORD eevReleaseAt = 0, eevCheckAt = 0;
  static int eevStep = 0;  // 1: the handler called, waiting to see; 2: the state set, waiting to see.
  static bool eevWasIn = false;
  static bool eevZoomOn = false;  // 8p: the headset view's zoom started for this visit.
  static double eevZoom = 1;
  struct EevFns {
    uintptr_t process = 0, gotoState = 0;
    int32_t eevName = -1, walkName = -1;
    uint16_t processParms = 0;
  };
  static const EevFns ef = [] {
    EevFns f;
    f.process = ue::FindObject("ProcessEEV", "Function", "EPlayerController");
    f.gotoState = ue::FindObject("GotoState", "Function", "Object");
    for (int i = 0, n = ue::NameCount(); i < n && (f.eevName < 0 || f.walkName < 0); ++i) {
      const std::string& nm = ue::NameOf(i);
      if (nm == "s_EEV") f.eevName = i;
      else if (nm == "s_PlayerWalking") f.walkName = i;
    }
    if (f.process) f.processParms = ue::Read<uint16_t>(f.process + 0x74);  // UFunction ParmsSize (as debug_menu's Console).
    LOG_I("input", "EEV: ProcessEEV %s (parameters %u bytes), GotoState %s, s_EEV name %d", f.process ? "found" : "MISSING",
          f.processParms, f.gotoState ? "found" : "MISSING", f.eevName);
    return f;
  }();
  auto callProcessEev = [&]() {
    if (!ef.process) return false;
    std::vector<uint8_t> parms(std::max<size_t>(ef.processParms, 16), 0);
    return camera::CallFunction(controller, ef.process, parms.data());
  };
  auto gotoState = [&](int32_t name) {
    if (!ef.gotoState || name < 0) return;
    struct {
      int32_t newState, label;
    } p{name, 0};
    camera::CallFunction(controller, ef.gotoState, &p);
  };
  auto pressEev = [&](const char* why) {
    const DWORD now = GetTickCount();
    eevWasIn = comfort::LiveState(controller) == "s_EEV";
    xr::Pulse(dominant, 0.3f, 0.04f);
    if (cfg->GetEnum("input.eev_mode", "direct") == "key") {
      buttons::SetHeld("eev_vision", true);
      eevReleaseAt = now + static_cast<DWORD>(std::clamp(cfg->GetFloat("input.eev_hold_s", 0.4), 0.05, 2.0) * 1000);
      eevCheckAt = eevReleaseAt + 500, eevStep = 0;
      LOG_I("input", "EEV: the game's EEV key pressed (%s; Sam %s)", why, comfort::LiveState(controller).c_str());
      return;
    }
    const bool called = callProcessEev();
    eevCheckAt = now + 300, eevStep = 1;
    LOG_I("input", "EEV: ProcessEEV %s (%s; Sam %s)", called ? "called" : "not called", why, comfort::LiveState(controller).c_str());
  };
  if (eevReleaseAt && GetTickCount() >= eevReleaseAt) buttons::SetHeld("eev_vision", false), eevReleaseAt = 0;
  if (eevCheckAt && GetTickCount() >= eevCheckAt) {
    const std::string& st = comfort::LiveState(controller);
    eevCheckAt = 0;
    if ((st == "s_EEV") != eevWasIn) {
      LOG_I("input", "EEV: %s (%s)", eevWasIn ? "left" : "on", eevStep == 1 ? "by ProcessEEV" : eevStep == 2 ? "by its state" : "by the key");
    } else if (eevStep == 1) {  // The handler didn't do it: the state itself.
      gotoState(eevWasIn ? ef.walkName : ef.eevName);
      eevCheckAt = GetTickCount() + 500, eevStep = 2;
      LOG_I("input", "EEV: ProcessEEV didn't %s it (Sam %s) - GotoState %s", eevWasIn ? "leave" : "go into", st.c_str(),
            eevWasIn ? "s_PlayerWalking" : "s_EEV");
    } else {
      LOG_W("input", "EEV: the game didn't %s it (Sam %s)", eevWasIn ? "leave" : "go into", st.c_str());
    }
  }
  // 8l (user: "The EEV is still broken. Make it so the EEV UI comes up and it functions the way it should in game"): in the
  // EEV (s_EEV) the game's own view and interface are on the virtual screen (camera_hook); the right stick aims it (as the
  // mouse does in the game), the left stick zooms (the mouse wheel), the right stick click leaves it. Sam stands still.
  if (comfort::LiveState(controller) == "s_EEV") {
    const input::HandControls& rs = hands[dominant];
    const input::HandControls& ls = hands[1 - dominant];
    const double aim = cfg->GetFloat("input.eev_aim_speed", 500);  // mouse counts a second at full stick
    static double carryX = 0, carryY = 0, zoomAt = 0;
    carryX += (std::fabs(rs.stickX) > 0.15f ? rs.stickX : 0.f) * aim * dt, carryY += (std::fabs(rs.stickY) > 0.15f ? -rs.stickY : 0.f) * aim * dt;
    const int mx = static_cast<int>(carryX), my = static_cast<int>(carryY);
    // 8o (the log: in the EEV the game read no Windows mouse input - GetRawInputData 0 - and its view never turned): the
    // game reads the mouse through DirectInput in play, so the aim and the zoom go in there. With the EEV in the headset
    // view (ui.eev_screen off) the head aims it (camera_hook) and the right stick is left alone.
    const bool stickAim = cfg->GetBool("ui.eev_screen", false) || !cfg->GetBool("ui.eev_head_aim", true);
    if (!stickAim) carryX = carryY = 0;
    else if (mx || my) dinput::AddMouseDelta(mx, my), carryX -= mx, carryY -= my;
    zoomAt += dt;
    // A wheel notch every 0.12 s while held - only with the EEV on the virtual screen. 8p (user: "When you zoom in it keeps
    // going till the view gets messed up"): in the headset view the game's own zoom ran on top of the view's zoom (its
    // zoom blur smeared the view), so there only the headset view zooms.
    if (cfg->GetBool("ui.eev_screen", false) && std::fabs(ls.stickY) > 0.5f && zoomAt > 0.12) {
      dinput::AddMouseWheel(ls.stickY > 0 ? WHEEL_DELTA : -WHEEL_DELTA), zoomAt = 0;
    }
    // 8p (user: "the zoom didn't work at all"): the headset view's zoom (camera_hook narrows the view by it); it starts at
    // none each time. Instant (the EEV blends each frame over the last ones, and a gliding zoom smeared them).
    // 9b (user: "when you try and zoom it changes the vision entirely. Make it so it's like the normal game where it has 1
    // zoom function"): the game's EEV has one zoom (ZoomToggle), not levels - zoomed in by ui.eev_zoom or not. The off
    // hand's trigger toggles it; its stick flicked up zooms in, down zooms out.
    if (!eevZoomOn) eevZoom = 1, eevZoomOn = true;
    if (!cfg->GetBool("ui.eev_screen", false)) {  // (On the screen: the game's own zoom, above.)
      static bool flicked = false;
      const double zoomIn = std::clamp(cfg->GetFloat("ui.eev_zoom", 2.5), 1.2, 8.0);
      bool want = eevZoom > 1.001;
      if (g_map.Get("scope").justPressed) want = !want;
      if (!flicked && std::fabs(ls.stickY) > 0.6f) flicked = true, want = ls.stickY > 0;
      else if (flicked && std::fabs(ls.stickY) < 0.3f) flicked = false;
      if (want != (eevZoom > 1.001)) {
        eevZoom = want ? zoomIn : 1.0;
        xr::Pulse(1 - dominant, 0.25f, 0.03f);
        LOG_I("input", "EEV: zoom %s (x%.1f)", want ? "in" : "out", eevZoom);
      }
    }
    camera::SetEevZoom(eevZoom);
    if ((g_map.Get("crouch").justPressed || g_eevStickLeave) && !eevReleaseAt && !eevCheckAt) pressEev("to leave it");
    g_eevStickLeave = false;
    comfort::OnPlayerTick(controller, 0, 0, dt);
    return;
  }
  eevZoomOn = false, g_eevStickLeave = false;
  camera::SetEevZoom(1);
  if (g_map.Get("eev_vision").justPressed && cfg->GetBool("input.eev_command", true) && !eevReleaseAt && !eevCheckAt) pressEev("to go in");
  if (g_map.Get("recenter").justPressed) {  // Stage 4a: recenter from the controller (5f: hold Y; the stick click is the quick inventory).
    xr::RequestRecenter();
    xr::Pulse(1 - dominant, 0.4f, 0.05f);
  }
  if (!cfg->Feature("stage3.locomotion")) {
    comfort::OnPlayerTick(controller, 0, 0, dt);
    return;
  }

  // --- Move: stick (x = strafe, y = forward), turned from the chosen frame into Sam's body frame.
  // Keyboard movement already in the axes (UInput fills them before PlayerTick) also drives Sam.
  const bool keyboardIdle = std::fabs(*reinterpret_cast<float*>(controller + g_offForward)) < 0.01f &&
                            std::fabs(*reinterpret_cast<float*>(controller + g_offStrafe)) < 0.01f;
  input::ActionValue move = g_map.Get("move");
  const bool adjusting = weapons::Adjusting() || takedown::KnifeAdjusting();  // 7v: the sticks open/close the hand being adjusted.
  if (adjusting) move = {};
  float strafe = move.x, forward = move.y;
  DeadZone(strafe, forward, 0.15f);
  if (forward > 0 && traversal::HoldStickUp()) forward = 0;  // 9e: onto a ladder from its top - not straight back off.
  strafe *= bodies::MoveLimit(), forward *= bodies::MoveLimit();  // Dragging a body: carry speed (5u).
  // Holding a guard or a body (PLAYTEST-5c: "the guard spins when I push the stick different directions";
  // Strafe doesn't apply in s_Grab, so Sam turns towards any stick direction): the stick walks straight
  // ahead/back and its sideways part turns Sam smoothly, so the guard always stays in front.
  const bool holding = comfort::IsHoldingState(comfort::LiveState(controller));
  const double turnRate = cfg->GetFloat("comfort.smooth_turn_dps", 120) * 65536.0 / 360.0;  // Yaw units/s.
  double holdTurn = 0;  // Holding: the yaw rate this tick (left stick sideways + right stick).
  if (holding && (strafe != 0 || forward != 0)) {
    float& aForward = *reinterpret_cast<float*>(controller + g_offForward);
    aForward = std::clamp(aForward + forward, -1.f, 1.f);
    holdTurn += strafe * turnRate;
    strafe = forward = 0;  // Consumed.
  }
  if (strafe != 0 || forward != 0) {
    int32_t frameYaw = 0;  // Yaw of the movement frame relative to the body, UE units.
    const std::string& moveState = comfort::LiveState(controller);
    if (comfort::IsWallState(moveState) || moveState == "s_HandOverHand" || moveState == "s_HandOverHandFeetUp" ||
        moveState == "s_Ledge" || (comfort::IsCrawlState(moveState) && cfg->GetBool("comfort.vent_keep_heading", true))) {
      // PLAYTEST-5f: along a wall, a pipe or a ledge the stick goes where you look (the view no longer turns
      // with Sam there), e.g. right along the wall you face away from.
      frameYaw = camera::ViewYawRelative();
    } else if (!comfort::IsGroundState(moveState)) {
      // Ladders, pipes, ledges...: the game's own frame (forward = up the ladder), unrotated.
    } else if (cfg->GetEnum("comfort.move_direction", "controller") == "head") {
      frameYaw = camera::HeadYawRelative();
    } else {
      const xr::HandPoses& off = xr::Hand(1 - dominant);
      if (off.aim.valid) frameYaw = xrmath::QuatToRot(off.aim.orientation).yaw - camera::RecenterYaw();
    }
    if (comfort::IsWallState(moveState)) {
      // Wall hug (user: "make it so you can move in either direction no matter what direction you're facing"):
      // only movement along the wall counts. Stick left/right is left/right as you stand with your back to the
      // wall, whichever way you look; stick forward goes along the wall the way you look (back: the other way).
      // 9g (user: "Make it so left always goes left and right always goes right"): a stick held mostly sideways
      // goes by its sideways part alone (a diagonal used to add the forward part, which could cancel it out);
      // forward/back only counts when the stick is mostly forward/back and you look clearly along the wall.
      const double axis = xrmath::ToRadians(camera::WallYawRelative() + 16384);  // Along the wall, to the right.
      const double look = xrmath::ToRadians(camera::ViewYawRelative());
      double along = 0;
      if (std::abs(strafe) >= std::abs(forward)) along = strafe;
      else if (const double c = std::cos(look - axis); std::abs(c) > 0.5) along = forward * (c > 0 ? 1.0 : -1.0);
      along = std::clamp(along, -1.0, 1.0);
      frameYaw = 0;
      forward = static_cast<float>(along * std::cos(axis));
      strafe = static_cast<float>(along * std::sin(axis));
    }
    const double a = xrmath::ToRadians(frameYaw), c = std::cos(a), s = std::sin(a);
    const float f2 = static_cast<float>(forward * c - strafe * s);
    const float s2 = static_cast<float>(forward * s + strafe * c);
    float& aForward = *reinterpret_cast<float*>(controller + g_offForward);
    float& aStrafe = *reinterpret_cast<float*>(controller + g_offStrafe);
    aForward = std::clamp(aForward + f2, -1.f, 1.f);  // Adds to the keyboard, like a gamepad would.
    aStrafe = std::clamp(aStrafe + s2, -1.f, 1.f);
    if (cfg->GetBool("input.quick_reverse", true)) QuickReverse(controller, aForward, aStrafe);
    // PLAYTEST-3a: in third-person style, Sam turns his body (with an animation) to face the move
    // direction, so reversing lags ~1 s. Holding the game's own Strafe button while the stick moves
    // keeps him facing forward and moving directly (sidestep / backpedal), like a first-person game.
    // Only while the stick moves: in UE2, bStrafe also turns mouse X into sidestepping.
    g_strafeHoldUntil = GetTickCount() + 350;
  }
  // Stage 4 roomscale: the player walked beyond Sam's body in the room; Sam walks after them.
  {
    float pushF = 0, pushS = 0;
    RoomscaleWalk(controller, strafe == 0 && forward == 0 && keyboardIdle, pushF, pushS);
    if (pushF != 0 || pushS != 0) {
      float& aF = *reinterpret_cast<float*>(controller + g_offForward);
      float& aS = *reinterpret_cast<float*>(controller + g_offStrafe);
      aF = std::clamp(aF + pushF, -1.f, 1.f);
      aS = std::clamp(aS + pushS, -1.f, 1.f);
      // Stepping back in the room must not start Sam's 0.4 s turn-around either (sim: the turn ate the
      // push and he stopped 0.23 m short of 0.5 m), so quick reverse applies here as for the stick.
      if (cfg->GetBool("input.quick_reverse", true)) QuickReverse(controller, aF, aS);
      g_strafeHoldUntil = GetTickCount() + 350;  // Step, don't turn around.
    }
  }
  // PLAYTEST-3d: a fast forward-to-back flick crosses the dead zone for a frame or two; releasing
  // Strafe there let Sam start his turn-around (a slight pause). So Strafe outlasts the stick briefly.
  // PLAYTEST-5f experiment: on walls and pipes Sam turns round (~0.6-1 s) whenever you reverse; the game's
  // Strafe may keep him facing (as on the ground). Logged by traversal (yaw flips) to see if it does.
  const std::string& strafeState = comfort::LiveState(controller);
  if (g_offStrafeButton >= 0 && cfg->GetBool("input.strafe_mode", true) &&
      (comfort::IsGroundState(strafeState) || comfort::IsWallState(strafeState) || strafeState == "s_HandOverHand" ||
       strafeState == "s_HandOverHandFeetUp") &&
      ticks::Before(g_strafeHoldUntil))
    *reinterpret_cast<uint8_t*>(controller + g_offStrafeButton) = 1;
  ReverseProbe(controller, forward, strafe);
  if (climbF != 0 || climbS != 0) {  // Stage 5f: the hands climbing, like the stick.
    float& aF = *reinterpret_cast<float*>(controller + g_offForward);
    float& aS = *reinterpret_cast<float*>(controller + g_offStrafe);
    aF = std::clamp(aF + climbF, -1.f, 1.f);
    aS = std::clamp(aS + climbS, -1.f, 1.f);
    if (climbS != 0 || climbF != 0) g_strafeHoldUntil = GetTickCount() + 350;
  }
  {  // Stealth door mode with the hand driving: the push/pull is the forward input (as the stick would be).
    float push = 0;
    if (doors::StealthDrive(push)) {
      float& aF = *reinterpret_cast<float*>(controller + g_offForward);
      aF = std::clamp(aF + push, -1.f, 1.f);
    } else if (comfort::LiveState(controller) == "s_OpenDoorStealth") {
      // 8b (user: "I also had problems with the stealth open option for doors"): without the hand driving it, the stick
      // pushes the door as in the game - straight forward/back, not turned by where the head looks (the head-relative
      // turn split a push into strafe, which the door doesn't take).
      const input::ActionValue mv = g_map.Get("move");
      *reinterpret_cast<float*>(controller + g_offForward) = std::fabs(mv.y) > 0.15f ? mv.y : 0.f;
      *reinterpret_cast<float*>(controller + g_offStrafe) = 0.f;
      static DWORD lastLog = 0;
      if (GetTickCount() - lastLog > 1000) lastLog = GetTickCount(), LOG_I("door", "stealth door: stick forward %.2f", mv.y);
    }
  }

  // --- BUG-016 stopgap: while the quick inventory is held open, the dominant stick picks an item
  // (the game chooses by mouse direction) instead of turning. Stage 8 replaces it with touch.
  if (g_map.Get("quick_inventory").pressed && !holdingGrip("quick_inventory") && cfg->Feature("stage3.buttons")) {
    const input::HandControls& h = hands[dominant];
    if (std::hypot(h.stickX, h.stickY) > 0.3f) pointer::MouseMove(std::lround(h.stickX * 25), std::lround(-h.stickY * 25));
    g_snapArmed = false;  // No snap turn fired by the stick on release.
    comfort::OnPlayerTick(controller, std::min(1.f, std::hypot(strafe, forward)), 0, dt);
    return;
  }

  // --- Turn: rotate the body. Snap needs the stick to return near centre before it fires again.
  const float turn = adjusting ? 0.f : g_map.Get("turn").x;
  float turnAmount = 0;  // For the comfort vignette: 0..0.99 smooth, 1 = a snap turn this tick.
  int32_t& yaw = *reinterpret_cast<int32_t*>(controller + g_offRotation + 4);  // FRotator {Pitch, Yaw, Roll}
  {  // 9b (user: "randomly walking in circles, happened consistently"; the log didn't say why): Sam's heading changed between
     // ticks by something other than this turn code (the game, another part of the mod) is added up and logged, with what
     // was going on, when it comes to over 20 degrees in a second.
    static uintptr_t forCtl = 0;

    static double drift = 0, driftTime = 0;
    static int moves = 0;
    if (forCtl == controller && g_yawEndSet) {
      drift += static_cast<int16_t>(static_cast<uint16_t>(yaw - g_yawEnd)) * 360.0 / 65536.0;
      driftTime += dt;
      if (strafe != 0 || forward != 0) ++moves;
      if (driftTime >= 1.0) {
        if (std::fabs(drift) > 20)
          LOG_W("input", "Sam's heading turned %.0f deg in %.1f s by itself (not the turn stick): state %s, moving %d ticks, move by %s, turn stick %.2f",
                drift, driftTime, comfort::LiveState(controller).c_str(), moves, cfg->GetEnum("comfort.move_direction", "controller").c_str(), turn);
        drift = driftTime = 0, moves = 0;
      }
    }
    forCtl = controller, g_yawEndSet = false;

  }
  if (holding) {
    // PLAYTEST-5h ("grabbing is completely broken ... revert it" / "no matter what position you grab enemies in they
    // stay in that position"): v13's pushes spun Sam round (the game turns him towards a push relative to his own
    // facing: a feedback loop), and the game's turn axis only ever turned the controller. So the turn input (right
    // stick, and the left stick's sideways part) turns Sam's body itself: pawn and controller yaw together, so the
    // guard and the view turn with you. Not during the first 1.5 s of a grab (v5's yaw writes broke the grab while
    // it was still playing). Smooth only (a snap would jerk the guard round).
    static DWORD holdingSince = 0;
    if (!g_wasHolding) holdingSince = GetTickCount();
    if (std::fabs(turn) > 0.2f) {
      const float t = (std::fabs(turn) - 0.2f) / 0.8f * (turn > 0 ? 1.f : -1.f);
      holdTurn += t * turnRate;
      turnAmount = std::min(0.99f, std::fabs(t));
    }
    const uintptr_t pawn = g_offPawnL >= 0 ? ue::Read<uintptr_t>(controller + g_offPawnL) : 0;
    // 8k (user's clips: holding a guard "he isn't turning with the player"): only the stick turned Sam, so turning round in
    // the room turned the view alone, off Sam and the guard (and looking back the view ended up past the guard). Sam now
    // follows the head: past comfort.hold_follow_deadzone_deg he turns towards it (up to comfort.hold_follow_dps), the
    // view kept still in the world as he does (the turn taken off the recentre yaw), so the guard comes round in front.
    if (GetTickCount() - holdingSince > 1500 && cfg->GetBool("comfort.hold_follow_head", true)) {
      const double rel = static_cast<int16_t>(static_cast<uint16_t>(camera::HeadYawRelative())) * 360.0 / 65536.0;
      const double dead = cfg->GetFloat("comfort.hold_follow_deadzone_deg", 15);
      if (std::fabs(rel) > dead) {
        const double excess = rel - (rel > 0 ? dead : -dead);
        const double dps = std::min(std::fabs(excess) * 4.0, cfg->GetFloat("comfort.hold_follow_dps", 150));
        const int32_t d = static_cast<int32_t>((excess > 0 ? 1 : -1) * dps * dt * 65536.0 / 360.0);
        if (d != 0) {
          yaw += d;
          if (pawn) *reinterpret_cast<int32_t*>(pawn + g_offRotation + 4) += d;
          camera::TurnView(-d);
        }
      }
    }
    if (holdTurn != 0 && GetTickCount() - holdingSince > 1500) {
      const int32_t d = static_cast<int32_t>(holdTurn * dt);
      yaw += d;
      if (pawn) *reinterpret_cast<int32_t*>(pawn + g_offRotation + 4) += d;
    }
    g_snapArmed = std::fabs(turn) < 0.3f;
  } else if (const std::string st = comfort::LiveState(controller);
             st == "s_HandOverHand" || st == "s_HandOverHandFeetUp" || st == "s_GrabbingHandOverHand" ||
             (comfort::IsCrawlState(st) && cfg->GetBool("comfort.vent_keep_heading", true))) {  // 9e: and in a vent.
    // 8d (user: "when holding right stick to turn when wrapped around a pipe it spins the camera unintendedly. It should
    // just rotate the view"): on a pipe the stick turns the view only - Sam's heading on the pipe is the game's.
    const bool snap = cfg->GetEnum("comfort.turn_mode", "snap") == "snap";
    if (snap && g_snapArmed && std::fabs(turn) > 0.7f) {
      camera::TurnView(static_cast<int32_t>((turn > 0 ? 1 : -1) * cfg->GetFloat("comfort.snap_degrees", 45) * 65536.0 / 360.0));
      turnAmount = 1.f, g_snapArmed = false;
    } else if (snap && std::fabs(turn) < 0.3f) {
      g_snapArmed = true;
    } else if (!snap && std::fabs(turn) > 0.2f) {
      const float t = (std::fabs(turn) - 0.2f) / 0.8f * (turn > 0 ? 1.f : -1.f);
      camera::TurnView(static_cast<int32_t>(t * cfg->GetFloat("comfort.smooth_turn_dps", 120) * 65536.0 / 360.0 * dt));
      turnAmount = std::min(0.99f, std::fabs(t));
    }
  } else if (cfg->GetEnum("comfort.turn_mode", "snap") == "snap") {
    if (g_snapArmed && std::fabs(turn) > 0.7f) {
      const double deg = cfg->GetFloat("comfort.snap_degrees", 45);
      yaw += static_cast<int32_t>((turn > 0 ? 1 : -1) * deg * 65536.0 / 360.0);
      turnAmount = 1.f;
      g_snapArmed = false;
      xr::Pulse(dominant, 0.25f, 0.02f);
    } else if (std::fabs(turn) < 0.3f) {
      g_snapArmed = true;
    }
  } else if (std::fabs(turn) > 0.2f) {
    const double rate = cfg->GetFloat("comfort.smooth_turn_dps", 120) * 65536.0 / 360.0;
    const float t = (std::fabs(turn) - 0.2f) / 0.8f * (turn > 0 ? 1.f : -1.f);
    yaw += static_cast<int32_t>(t * rate * dt);
    turnAmount = std::min(0.99f, std::fabs(t));
  }

  g_yawEnd = yaw, g_yawEndSet = true;  // 9b: where this tick left his heading (the turn detector, above).
  if (!holding) g_turnAxis.lastTurn = 0;  // No stale measurement when a hold starts.
  g_wasHolding = holding;
  comfort::OnPlayerTick(controller, std::min(1.f, std::hypot(strafe, forward)), turnAmount, dt);

  if (GetTickCount() - g_lastLog > 2000 && (forward != 0 || strafe != 0 || std::fabs(turn) > 0.2f)) {
    g_lastLog = GetTickCount();
    LOG_D("input", "locomotion: stick fwd %.2f strafe %.2f turn %.2f | family %s, %s-handed, move by %s, turn %s",
          forward, strafe, turn, xr::ControllerFamily().c_str(), dominant == input::kLeft ? "left" : "right",
          cfg->GetEnum("comfort.move_direction", "controller").c_str(), cfg->GetEnum("comfort.turn_mode", "snap").c_str());
  }
}

}  // namespace scctvr::locomotion
