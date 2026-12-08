#include "comfort/comfort.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <map>

#include "core/mod.h"
#include "core/ticks.h"
#include "core/ue_reflect.h"
#include "diagnostics/log.h"
#include "input/buttons.h"
#include "input/xr_session.h"

namespace scctvr::camera {
double HeadDropMeters();  // How far the head is below its recentered height (m, positive = lower).
}

namespace scctvr::comfort {
namespace {

std::string g_state;
std::map<uintptr_t, std::string> g_stateNames;  // UState* -> name
float g_vignette = 0, g_fade = 0, g_snapPulse = 0;
bool g_physicalCrouch = false;
DWORD g_crouchCooldownUntil = 0;
DWORD g_holdStandingEyeUntil = 0;  // After a physical stand: keep the standing eye until Sam is up (no dip).
int g_offPawn = -2, g_offEyeHeight = -1, g_offPhysics = -1;

const std::string& StateName(uintptr_t controller) {
  // UObject::StateFrame (+0xC) -> FStateFrame::StateNode (+0x1C) (memprobe, PLAYTEST-3d).
  const uintptr_t node = ue::Read<uintptr_t>(ue::Read<uintptr_t>(controller + 0xC) + 0x1C);
  auto it = g_stateNames.find(node);
  if (it == g_stateNames.end()) it = g_stateNames.emplace(node, node ? ue::ObjName(node) : "").first;
  return it->second;
}

// Exponential ease towards target with separate rise and fall time constants (seconds).
float Ease(float cur, float target, float rise, float fall, float dt) {
  const float tau = target > cur ? rise : fall;
  return cur + (target - cur) * (1.f - std::exp(-dt / std::max(tau, 1e-3f)));
}

}  // namespace

void OnPlayerTick(uintptr_t controller, float moveAmount, float turnAmount, float dt) {
  if (!mod::Cfg()->Feature("stage4.comfort")) {
    xr::SetComfortOverlay(0, 0);
    g_physicalCrouch = false;
    return;
  }
  auto cfg = mod::Cfg();
  if (g_offPawn == -2) {
    g_offPawn = ue::OffsetOf("Controller", "Pawn");
    g_offEyeHeight = ue::OffsetOf("Pawn", "EyeHeight");
    g_offPhysics = ue::OffsetOf("Actor", "Physics");
  }
  const uintptr_t pawn = g_offPawn >= 0 ? ue::Read<uintptr_t>(controller + g_offPawn) : 0;
  const float eye = pawn && g_offEyeHeight >= 0 ? ue::Read<float>(pawn + g_offEyeHeight) : 0.f;

  // --- State tracking (PLAYTEST-4a recon: every traversal move logs its state on the way in).
  const std::string& state = StateName(controller);
  if (state != g_state) {
    LOG_I("comfort", "state %s -> %s (eye height %.1f, physics %u)%s", g_state.c_str(), state.c_str(), eye,
          pawn && g_offPhysics >= 0 ? ue::Read<uint8_t>(pawn + g_offPhysics) : 0u, IsTransitionState(state) || IsClimbState(state) ? " [tunnel]" : "");
    g_state = state;
  }

  // --- 7y (user: "when I got down to the ground [after the split jump] his height was wrong and everytime I did the
  // move the player height would be taller and taller"): the game raises Sam's EyeHeight by 27.5 on each split
  // (64 -> 91.5 -> 119 -> 146.5 standing in the log) and never takes it back; the view stands on it. After a split,
  // once he has walked for a second, his eye height is put back to what it was for that stance before any split
  // (64 standing, 36.5 crouched when none was seen yet).
  // 9e (user: "after leaving the crawling grate the height never reset back to normal and was always way too high"; the
  // log: crouched 36.5 / standing 64 before the level 2 vents, 91.5 / 119 after two of them - the vent does the same as
  // the split): s_Vent counts as a split too. And the eye height is only learned or put back once the stance has held for
  // a second (the game eases EyeHeight between stances, so a value read just after Duck isn't that stance's).
  {
    static uintptr_t refPawn = 0;
    static float refStand = -1, refCrouch = -1;
    static bool afterSplit = false, stanceWas = false;
    static DWORD walkSince = 0, stanceSince = 0;
    const DWORD now = GetTickCount();
    if (pawn != refPawn) refPawn = pawn, refStand = refCrouch = -1, afterSplit = false;
    // 2026-12-07 (user: "when I hit continue game after I died I spawned inside of a wall with a fisheye effect"; the log:
    // s_Dead -> s_PlayerWalking at 91.5, then 119 - Continue raises it the same way): s_Dead counts too.
    if (state == "s_Split" || state == "s_Vent" || state == "s_Dead") afterSplit = true;
    if (state != "s_PlayerWalking") walkSince = 0;
    else if (!walkSince) walkSince = now;
    const bool crouchedNow = pawn && IsCrouched(pawn);
    if (crouchedNow != stanceWas || !stanceSince) stanceWas = crouchedNow, stanceSince = now;
    if (pawn && g_offEyeHeight >= 0 && walkSince && now - walkSince > 1000 && now - stanceSince > 1000 && eye > 0 &&
        cfg->GetBool("comfort.fix_split_eye_height", true)) {
      const bool crouched = crouchedNow;
      float& ref = crouched ? refCrouch : refStand;
      // Whatever raised it: an eye 20 or more above the game's usual one for this stance (64 / 36.5) is never learned
      // as the stance's own - it is the same +27.5 raise, put back as after a split.
      if (!afterSplit && eye > (crouched ? 36.5f : 64.f) + 20.f) {
        afterSplit = true;
        LOG_I("comfort", "eye height %.1f is raised (%s, not after a split, vent or death): put back", eye, crouched ? "crouched" : "standing");
      }
      if (!afterSplit) {
        ref = eye;  // What the game uses for this stance before any split.
      } else {
        const float want = ref > 0 ? ref : (crouched ? 36.5f : 64.f);
        if (eye > want + 1.f) {
          *reinterpret_cast<float*>(pawn + g_offEyeHeight) = want;
          static int logs = 0;
          if (logs++ < 10) LOG_I("comfort", "eye height after a split or vent: %.1f -> %.1f (%s)", eye, want, crouched ? "crouched" : "standing");
        }
      }
    }
  }

  // --- Optional full dim during short scripted transitions (off by default since PLAYTEST-4a: the user
  // preferred the tunnel alone; "ditch the whole vision dimming and keep the tunnel vision").
  const bool fade = cfg->GetBool("comfort.animation_fade", false) && IsTransitionState(state);
  g_fade = Ease(g_fade, fade ? static_cast<float>(cfg->GetFloat("comfort.fade_strength", 0.85)) : 0.f, 0.08f, 0.25f, dt);

  // --- Vignette: rises with stick movement and turning, scaled by comfort.vignette.
  if (turnAmount >= 1.f) g_snapPulse = 0.25f;  // A snap turn: full vignette for a moment.
  g_snapPulse = std::max(0.f, g_snapPulse - dt);
  const float motion = std::clamp(std::max({moveAmount, turnAmount < 1.f ? turnAmount : 0.f, g_snapPulse > 0 ? 1.f : 0.f}), 0.f, 1.f);
  float tunnel = motion * static_cast<float>(cfg->GetFloat("comfort.vignette", 0.5));
  // Climbing, and the short grab/pull-up moves (BUG-012: the climb-up snap happens in those), get the tunnel.
  if (IsClimbState(state) || IsTransitionState(state)) tunnel = std::max(tunnel, static_cast<float>(cfg->GetFloat("comfort.climb_tunnel", 0.8)));
  g_vignette = Ease(g_vignette, tunnel, 0.15f, 0.3f, dt);
  xr::SetComfortOverlay(g_vignette, g_fade);

  // --- Physical crouch (standing play): a real crouch taps the game's Duck, standing up taps it again.
  const bool samCrouched = pawn && IsCrouched(pawn);
  if (g_physicalCrouch && !samCrouched && !ticks::Before(g_crouchCooldownUntil)) g_physicalCrouch = false;  // Stood by other means.
  const bool enabled = cfg->GetBool("comfort.physical_crouch", true) && cfg->GetEnum("comfort.play_mode", "standing") == "standing";
  if (!enabled || state != "s_PlayerWalking" || ticks::Before(g_crouchCooldownUntil)) {
    if (!enabled) g_physicalCrouch = false;
    return;
  }
  const double drop = camera::HeadDropMeters();
  const int d = CrouchDecision(g_physicalCrouch, samCrouched, drop, cfg->GetFloat("comfort.crouch_depth_m", 0.3));
  if (d != 0) {
    // Runaway guard: 3 taps within 3 s means the stance signal disagrees with the game; stop for 10 s.
    static DWORD taps[3] = {0, 0, 0};
    const DWORD now = GetTickCount();
    if (taps[0] && now - taps[0] < 3000) {
      LOG_W("comfort", "physical crouch paused for 10 s: 3 stance changes within 3 s");
      g_crouchCooldownUntil = now + 10000;
      taps[0] = taps[1] = taps[2] = 0;
      return;
    }
    taps[0] = taps[1], taps[1] = taps[2], taps[2] = now;
    buttons::Tap("crouch");
    g_physicalCrouch = d > 0;
    // PLAYTEST-4a: "a little bit of a jitter when I stand": dropping the standing-eye hold at the tap let
    // the camera dip to the crouched eye for the moment Sam was still crouched, then rise. Hold it until
    // he's up (the camera only applies it while his eye is at crouch height).
    if (d < 0) g_holdStandingEyeUntil = GetTickCount() + 1500;
    g_crouchCooldownUntil = GetTickCount() + 800;  // Let the game's stance change land first.
    LOG_I("comfort", "physical %s: head %.2f m below standing", d > 0 ? "crouch" : "stand", drop);
  }
}

void OnScreenMoment() {
  g_vignette = g_fade = 0;
  xr::SetComfortOverlay(0, 0);
}

const std::string& State() { return g_state; }
const std::string& LiveState(uintptr_t controller) { return StateName(controller); }

// Pawn.bIsCrouched (PLAYTEST-4a: EyeHeight isn't a reliable stance signal; standing read 64 in one
// session and 91.5 in another, with crouched 36.5 and 64, so an eye-height threshold re-tapped Duck
// every half second and bounced the view).
bool IsCrouched(uintptr_t pawn) {
  static int word = -2;
  static uint32_t bit = 0;
  if (word == -2) {
    const uintptr_t prop = ue::FindProperty("Pawn", "bIsCrouched");
    word = prop ? ue::PropertyOffset(prop) : -1;
    bit = prop ? ue::Read<uint32_t>(prop + ue::GetLayout().propOffset + 0x10) : 0;  // BitMask 0x10 after Offset.
    LOG_I("comfort", "Pawn.bIsCrouched: word +0x%X bit 0x%X", word, bit);
  }
  return word > 0 && bit && (ue::Read<uint32_t>(pawn + word) & bit) != 0;
}
bool PhysicalCrouch() { return g_physicalCrouch || ticks::Before(g_holdStandingEyeUntil); }

}  // namespace scctvr::comfort
