// Unit checks for pure logic. Run after every build: build/x86/Release/scctvr_tests.exe
#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/json.h"
#include "core/ticks.h"
#include "core/xr_math.h"
#include "input/action_map.h"
#include "comfort/comfort.h"
#include "gestures/gestures.h"
#include "interact/doors.h"
#include "traversal/traversal.h"
#include "ui/vr_menu_logic.h"
#include "ui/action_wheel_logic.h"
#include "sim/sim_script.h"
#include "diagnostics/log.h"

#include <cmath>

namespace {

int g_failed = 0, g_passed = 0;

void Check(bool ok, const char* what) {
  if (ok) {
    ++g_passed;
  } else {
    ++g_failed;
    printf("FAIL: %s\n", what);
  }
}

scctvr::json::Value Parse(const char* text) {
  scctvr::json::Value v;
  std::string err;
  scctvr::json::Parse(text, v, err);
  return v;
}

std::wstring Widen(const char* s) {
  std::string n = s;
  return std::wstring(n.begin(), n.end());
}

void TestJson() {
  using namespace scctvr::json;
  Value v;
  std::string err;
  Check(Parse(R"({"a": [1, 2.5, -3e2], "b": "x\"y", "c": true, "d": null})", v, err), "json: valid document parses");
  Check(v.Find("a") && v.Find("a")->arr.size() == 3 && v.Find("a")->arr[2].n == -300, "json: numbers");
  Check(v.Find("b") && v.Find("b")->s == "x\"y", "json: string escapes");
  Check(!Parse("{\"a\": 1,}", v, err), "json: trailing comma rejected");
  Check(err.find("line 1") != std::string::npos, "json: error has a line number");
  Check(!Parse("{\n\"a\": tru\n}", v, err) && err.find("line 2") != std::string::npos, "json: error on line 2");
  Check(Parse("\xEF\xBB\xBF{}", v, err), "json: UTF-8 BOM accepted (Notepad saves one)");
}

void TestValidation() {
  using namespace scctvr;
  config::Config cfg;
  std::string err;
  auto schema = Parse(R"({"settings": {
      "b": {"type": "bool", "default": true},
      "f": {"type": "float", "min": 0, "max": 1, "default": 0.5},
      "e": {"type": "enum", "values": ["snap", "smooth"], "default": "snap"}},
    "features": {"x": {"default": true}}})");
  Check(config::LoadSchema(schema, cfg, err), "config: schema loads");
  config::ApplyLayer(Parse(R"({"f": 2.0, "e": "teleport", "b": "yes", "zzz": 1, "features": {"x": false, "nope": true}})"),
                     "user.json", cfg);
  Check(cfg.GetFloat("f") == 0.5, "config: out-of-range float keeps default");
  Check(cfg.GetEnum("e") == "snap", "config: unknown enum value keeps default");
  Check(cfg.GetBool("b") == true, "config: wrong type keeps default");
  Check(!cfg.Feature("x"), "config: feature can be switched off");
  Check(!cfg.Feature("nope"), "config: unknown feature stays off");
  Check(cfg.warnings.size() == 5, "config: one warning per bad entry");

  config::Config bad;
  Check(!config::LoadSchema(Parse(R"({"settings": {"e": {"type": "enum", "values": ["a"], "default": "b"}}})"), bad, err),
        "config: schema with invalid default is rejected");
}

void TestShippedConfig() {
  using namespace scctvr;
  const std::wstring dir = Widen(SCCTVR_CONFIG_DIR);
  config::Config cfg;
  std::string err;
  Check(config::LoadFromDir(dir, cfg, err), "shipped: schema.json + defaults.json load");
  for (const auto& w : cfg.warnings) printf("  warning: %s\n", w.c_str());
  Check(cfg.warnings.empty(), "shipped: defaults.json matches schema.json (no warnings)");

  // defaults.json values must equal the schema's own defaults, so the menu's "reset" is honest.
  json::Value schema, defaults;
  json::ParseFile(dir + L"\\schema.json", schema, err);
  json::ParseFile(dir + L"\\defaults.json", defaults, err);
  config::Config schemaOnly;
  config::LoadSchema(schema, schemaOnly, err);
  Check(config::Diff(schemaOnly, cfg).empty(), "shipped: defaults.json equals schema defaults");
  for (const auto& d : config::Diff(schemaOnly, cfg)) printf("  differs: %s\n", d.c_str());
  for (const auto& [key, s] : schemaOnly.settings)
    Check(defaults.Find(key) != nullptr, ("shipped: defaults.json lists " + key).c_str());

  // Comfort-first shipped defaults (TARGET_PROFILE).
  Check(cfg.GetEnum("comfort.turn_mode") == "snap", "shipped: snap turn by default");
  Check(!cfg.GetBool("comfort.teleport"), "shipped: no teleport in this game (D-012)");
  Check(cfg.GetFloat("comfort.climb_tunnel") > 0, "shipped: climb tunnel on by default (comfort-first, D-011)");
  Check(cfg.GetFloat("comfort.vignette") > 0, "shipped: vignette on by default");
  Check(cfg.GetEnum("input.dominant_hand") == "right", "shipped: right-handed by default");

  // The developer profile switches to smooth turn.
  config::Config withProfile = cfg;
  if (const auto* p = defaults.Find("profiles"); p && p->Find("slick")) config::ApplyLayer(*p->Find("slick"), "profile", withProfile);
  Check(withProfile.GetEnum("comfort.turn_mode") == "smooth", "shipped: 'slick' profile uses smooth turn");
  Check(withProfile.warnings.empty(), "shipped: 'slick' profile is valid");
}

std::wstring MakeTempDir() {
  wchar_t base[MAX_PATH];
  GetTempPathW(MAX_PATH, base);
  std::wstring dir = std::wstring(base) + L"scctvr_test_" + std::to_wstring(GetCurrentProcessId());
  CreateDirectoryW(dir.c_str(), nullptr);
  return dir;
}

void WriteFile(const std::wstring& path, const char* text) {
  FILE* f = nullptr;
  _wfopen_s(&f, path.c_str(), L"wb");
  fputs(text, f);
  fclose(f);
}

void TestBrokenUserFile() {
  using namespace scctvr;
  const std::wstring cfgDir = Widen(SCCTVR_CONFIG_DIR);
  const std::wstring dir = MakeTempDir();
  CopyFileW((cfgDir + L"\\schema.json").c_str(), (dir + L"\\schema.json").c_str(), FALSE);
  CopyFileW((cfgDir + L"\\defaults.json").c_str(), (dir + L"\\defaults.json").c_str(), FALSE);

  config::Config cfg;
  std::string err;
  WriteFile(dir + L"\\user.json", "");  // What a half-saved file looks like.
  Check(config::LoadFromDir(dir, cfg, err), "broken user.json: load still succeeds");
  Check(cfg.userFileBroken, "broken user.json: flagged so hot reload keeps old settings");

  WriteFile(dir + L"\\user.json", R"({"profile": "slick"})");
  config::Config ok;
  config::LoadFromDir(dir, ok, err);
  Check(!ok.userFileBroken && ok.GetEnum("comfort.turn_mode") == "smooth", "valid user.json: profile applied");

  DeleteFileW((dir + L"\\user.json").c_str());
  DeleteFileW((dir + L"\\schema.json").c_str());
  DeleteFileW((dir + L"\\defaults.json").c_str());
}

void TestLogReadableWhileOpen() {
  using namespace scctvr;
  const std::wstring dir = MakeTempDir();
  Check(log::Open(dir), "log: opens");
  LOG_I("test", "hello");
  // BUG-001: Claude must be able to read the log while the game holds it open.
  HANDLE h = CreateFileW((dir + L"\\SCCTVR.log").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
  Check(h != INVALID_HANDLE_VALUE, "log: readable while open (BUG-001)");
  char buf[256] = {};
  DWORD got = 0;
  if (h != INVALID_HANDLE_VALUE) {
    ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(h);
  }
  Check(std::string(buf).find("hello") != std::string::npos, "log: line written and flushed");
  log::Close();
  DeleteFileW((dir + L"\\SCCTVR.log").c_str());
  DeleteFileW((dir + L"\\SCCTVR.prev.log").c_str());
  RemoveDirectoryW(dir.c_str());
}

void TestXrMath() {
  using namespace scctvr::xrmath;
  auto approx = [](int32_t a, int32_t b) { return std::abs(a - b) <= 2; };
  auto axisAngle = [](double ax, double ay, double az, double deg) {
    double h = deg * kPi / 360.0, s = std::sin(h);
    return Quat{ax * s, ay * s, az * s, std::cos(h)};
  };
  Rot r = QuatToRot({0, 0, 0, 1});
  Check(r.pitch == 0 && r.yaw == 0 && r.roll == 0, "xrmath: identity -> (0,0,0)");

  // Turn head left 90 deg: OpenXR rotation about +Y by +90 takes forward (-Z) to -X (left).
  r = QuatToRot(axisAngle(0, 1, 0, 90));
  Check(approx(r.yaw, -16384) && approx(r.pitch, 0) && approx(r.roll, 0), "xrmath: head left 90 -> UE yaw -16384");

  // Look up 30 deg: rotation about +X by +30 tilts forward towards +Y (up).
  r = QuatToRot(axisAngle(1, 0, 0, 30));
  Check(approx(r.pitch, 5461) && approx(r.yaw, 0) && approx(r.roll, 0), "xrmath: look up 30 -> UE pitch +5461");

  // Right ear down 20 deg: rotation about the forward axis (-Z) by +20 turns the right vector downward.
  r = QuatToRot(axisAngle(0, 0, -1, 20));
  Check(approx(r.roll, 3641) && approx(r.pitch, 0) && approx(r.yaw, 0), "xrmath: right ear down 20 -> UE roll +3641");

  Vec3 v = XrToUe({0.1, 1.6, -0.2});  // 10 cm right, 1.6 m up, 20 cm forward.
  Check(std::abs(v.x - 0.2) < 1e-9 && std::abs(v.y - 0.1) < 1e-9 && std::abs(v.z - 1.6) < 1e-9,
        "xrmath: XR position -> UE axes");
  Vec3 y = YawRotate({1, 0, 0}, 16384);
  Check(std::abs(y.x) < 1e-6 && std::abs(y.y - 1) < 1e-6, "xrmath: yaw +16384 turns +X to +Y (right)");
  Check(std::abs(VerticalFovDeg(90, 1.0) - 90) < 1e-9, "xrmath: square image keeps FOV");
  Check(std::abs(VerticalFovDeg(100, 16.0 / 9.0) - 67.7) < 0.1, "xrmath: 100 deg at 16:9 -> ~67.7 vertical");

  // Tilted symmetric frustum for the Steam Frame's left eye (PLAYTEST-2a): L -59.0 R 50.6 U 49.3 D -60.3.
  const double d = kPi / 180.0;
  FrustumFit f = FitSymmetric(-59.0 * d, 50.6 * d, 49.3 * d, -60.3 * d, 16.0 / 9.0, 75 * d);
  Check(std::abs(f.tilt / d - (-5.5)) < 0.01, "frustum: tilt = middle of vertical FOV (-5.5 deg)");
  Check(f.halfV / d >= 54.8 - 1e-6, "frustum: 16:9 covers the full vertical FOV after tilt");
  Check(f.halfH / d >= 59.0 && f.halfH / d < 69.0, "frustum: 16:9 needs ~68 deg half-width");
  FrustumFit g = FitSymmetric(-59.0 * d, 50.6 * d, 49.3 * d, -60.3 * d, 4.0 / 3.0, 75 * d);
  Check(g.halfH < f.halfH && g.halfV / d >= 54.8 - 1e-6, "frustum: 4:3 needs less width for the same coverage");
  FrustumFit c = FitSymmetric(-59.0 * d, 50.6 * d, 49.3 * d, -60.3 * d, 16.0 / 9.0, 60 * d);
  Check(std::abs(c.halfH / d - 60) < 1e-9, "frustum: width capped by maxHalfH");

  // Laser pointer: a 2 x 1 m screen 2.5 m straight ahead (facing back at the user).
  double hu = 0, hv = 0;
  const Vec3 eye{0, 1.6, 0}, screen{0, 1.6, -2.5};
  const Quat identity{0, 0, 0, 1};
  Check(RayHitsQuad(eye, identity, screen, identity, 2, 1, hu, hv) && std::abs(hu - 0.5) < 1e-9 && std::abs(hv - 0.5) < 1e-9,
        "pointer: straight ahead hits the screen centre");
  // Aim 10 deg left (rotation about +Y) and 5 deg up (about +X): left of centre and above.
  Quat aim = Mul(axisAngle(0, 1, 0, 10), axisAngle(1, 0, 0, 5));
  Check(RayHitsQuad(eye, aim, screen, identity, 2, 1, hu, hv) && hu < 0.5 && hv < 0.5, "pointer: left/up aim -> u<0.5, v<0.5 (top-left)");
  Check(std::abs(hu - (0.5 - std::tan(10 * d) * 2.5 / 2)) < 0.01, "pointer: horizontal hit matches tan(angle) x distance");
  Check(!RayHitsQuad(eye, axisAngle(0, 1, 0, 180), screen, identity, 2, 1, hu, hv), "pointer: aiming backwards misses");
  Check(!RayHitsQuad(eye, axisAngle(0, 1, 0, 40), screen, identity, 2, 1, hu, hv), "pointer: aiming far left misses the edge");
  // Screen placed to the user's right (yawed -90 deg about +Y, so it faces back at the user).
  const Quat right = axisAngle(0, 1, 0, -90);
  Check(RayHitsQuad(eye, right, {2.5, 1.6, 0}, right, 2, 1, hu, hv) && std::abs(hu - 0.5) < 1e-6, "pointer: works for a screen off to the side");

  // Laser beam strip: from the hand to the screen, facing the eye.
  {
    Quat q = QuatFromBasis({1, 0, 0}, {0, 1, 0}, {0, 0, 1});
    Check(std::abs(q.w - 1) < 1e-9, "beam: identity basis -> identity quaternion");
    Quat r90 = QuatFromBasis({0, 0, -1}, {0, 1, 0}, {1, 0, 0});  // 90 deg about +Y.
    Vec3 rx = Rotate(r90, {1, 0, 0});
    Check(std::abs(rx.z + 1) < 1e-9, "beam: basis rotation maps +X to the given X axis");
    Vec3 centre;
    Quat rot;
    double len = 0;
    const Vec3 hand{0.2, 1.2, -0.3}, hitPt{0, 1.6, -2.5}, eyePos{0, 1.6, 0};
    BeamPose(hand, hitPt, eyePos, centre, rot, len);
    Vec3 along = Rotate(rot, {0, 1, 0});
    Vec3 dirExpect = Normalize(Sub(hitPt, hand));
    Check(std::abs(len - Length(Sub(hitPt, hand))) < 1e-9, "beam: length is hand-to-hit distance");
    Check(Dot(along, dirExpect) > 0.999999, "beam: local Y runs along the beam");
    Vec3 normal = Rotate(rot, {0, 0, 1});
    // The eye is nearly in line with the beam, so the strip can only face it sideways: its normal is
    // the eye direction with the along-beam part removed.
    const Vec3 toEye = Sub(eyePos, centre);
    const Vec3 perp = Normalize(Sub(toEye, Scale(along, Dot(toEye, along))));
    Check(Dot(normal, perp) > 0.999999 && Dot(normal, toEye) > 0, "beam: strip turned towards the eye");
    Check(std::abs(Dot(normal, along)) < 1e-9, "beam: normal is perpendicular to the beam");
  }

  // SCCT FovAngle is 4:3-based (Hor+). Measured: FovAngle 136.7 at 16:9 drew 146.8 x 124.2.
  Check(std::abs(HorizontalForGameFov(136.7, 16.0 / 9.0) - 146.8) < 0.1, "scct fov: 136.7 at 16:9 draws 146.8 wide (measured)");
  Check(std::abs(GameFovForHorizontal(146.8, 16.0 / 9.0) - 136.7) < 0.1, "scct fov: inverse");
  Check(std::abs(GameFovForHorizontal(100.0, 4.0 / 3.0) - 100.0) < 1e-9, "scct fov: 4:3 needs no correction");
  Check(std::abs(GameFovForHorizontal(136.7, 16.0 / 9.0) - 124.2) < 0.1, "scct fov: 136.7 wanted at 16:9 -> set 124.2");

  // Tilt composes in the eye's own frame: looking straight ahead + tilt -5.5 = pitch -5.5 (UE units).
  Rot t = QuatToRot(Mul({0, 0, 0, 1}, PitchQuat(-5.5 * d)));
  Check(approx(t.pitch, -1001) && approx(t.yaw, 0) && approx(t.roll, 0), "xrmath: tilt quaternion -> UE pitch");
  // With the head rolled, the tilt stays in the head's frame (not world pitch): roll is preserved.
  Rot rolled = QuatToRot(Mul(axisAngle(0, 0, -1, 30), PitchQuat(-5.5 * d)));
  // (A local pitch under 30 deg roll turns partly into yaw; roll itself stays within ~1 deg.)
  Check(std::abs(rolled.roll - 5461) < 200 && rolled.yaw != 0, "xrmath: tilt keeps head roll, tilts in the head's frame");
}

void TestActionMap() {
  using namespace scctvr::input;
  ActionMap m;
  std::string err;
  Check(m.Load(Parse(R"({"actions": {
      "move": {"generic": "off.thumbstick"},
      "jump": {"touch": "dominant.a", "generic": "dominant.b"},
      "menu": {"generic": "left.menu"},
      "bug":  {"generic": "left.x+left.thumbstick.click"},
      "recenter": {"generic": "left.thumbstick.click.long"},
      "fire": {"generic": "dominant.trigger"}}})"), err),
        "actions: bindings load");
  HandControls h[2];
  h[kLeft].stickY = 1.0f;      // Left stick pushed forward.
  h[kRight].primary = true;    // A held.
  m.Update(h, "touch", kRight, 0.016f);
  Check(m.Get("move").y == 1.0f, "actions: right-handed, move reads the LEFT (off) stick");
  Check(m.Get("jump").pressed && m.Get("jump").justPressed, "actions: touch jump = dominant A");
  m.Update(h, "touch", kRight, 0.016f);
  Check(m.Get("jump").pressed && !m.Get("jump").justPressed, "actions: justPressed only on the first frame");

  m.Update(h, "touch", kLeft, 0.016f);  // Swap to left-handed: move follows the right stick (centred).
  Check(m.Get("move").y == 0.0f && !m.Get("jump").pressed, "actions: left-handed swaps dominant/off hands");

  m.Update(h, "index", kRight, 0.016f);  // No index entry: generic (dominant.b) wins over touch.
  Check(!m.Get("jump").pressed && m.BindingFor("jump") == "dominant.b", "actions: family falls back to generic");

  HandControls c[2];
  c[kLeft].primary = true;  // X alone: chord not complete.
  m.Update(c, "touch", kRight, 0.016f);
  Check(!m.Get("bug").pressed, "actions: chord needs every part");
  c[kLeft].stickClick = true;
  m.Update(c, "touch", kRight, 0.016f);
  Check(m.Get("bug").pressed, "actions: chord pressed when all parts held");
  Check(!m.Get("recenter").pressed, "actions: long press not yet");
  for (int i = 0; i < 40; ++i) m.Update(c, "touch", kRight, 0.016f);
  Check(m.Get("recenter").pressed, "actions: long press after 0.6 s");

  HandControls t[2];
  t[kRight].trigger = 0.5f;
  m.Update(t, "touch", kRight, 0.016f);
  Check(!m.Get("fire").pressed && std::abs(m.Get("fire").x - 0.5f) < 1e-6, "actions: trigger 0.5 not pressed, value passes through");
  t[kRight].trigger = 0.7f;
  m.Update(t, "touch", kRight, 0.016f);
  t[kRight].trigger = 0.5f;
  m.Update(t, "touch", kRight, 0.016f);
  Check(m.Get("fire").pressed, "actions: trigger hysteresis keeps it pressed at 0.5 after 0.7");
}

void TestShippedBindings() {
  using namespace scctvr::input;
  scctvr::json::Value doc;
  std::string err;
  Check(scctvr::json::ParseFile(Widen(SCCTVR_CONFIG_DIR) + L"\\bindings.json", doc, err), "shipped: bindings.json parses");
  ActionMap m;
  Check(m.Load(doc, err), "shipped: bindings.json loads");
  for (const char* a : {"move", "turn", "fire", "crouch", "jump", "interact", "vr_menu", "recenter"})
    Check(!m.BindingFor(a).empty(), (std::string("shipped: '") + a + "' has a touch/generic binding").c_str());
}

void TestGestures() {
  const scctvr::xrmath::Quat kNoTwist{0, 0, 0, 1};
  using namespace scctvr::gestures;
  {  // Goggles up: grip at the goggles (grabs), slide down 12 cm -> Lower.
    GoggleDetector d;
    Check(d.Update({0, 0.05, -0.20}, kNoTwist, true, 0.0, false) == Gesture::None && !d.Holding(), "gesture: a hand 20 cm in front of the eyes doesn't grab the goggles (5h)");
    d.Update({0, 0.05, -0.20}, kNoTwist, false, 0.0, false);
    Check(d.Update({0, 0.05, -0.10}, kNoTwist, false, 0.0, false) == Gesture::None, "gesture: a hand at the goggles without grip does nothing");
    Check(d.Update({0, 0.05, -0.10}, kNoTwist, true, 0.1, false) == Gesture::Grabbed, "gesture: grip at the goggles grabs them");
    Check(d.Update({0, 0.00, -0.10}, kNoTwist, true, 0.2, false) == Gesture::None, "gesture: a 5 cm slide isn't enough");
    Check(d.Update({0, -0.07, -0.10}, kNoTwist, true, 0.3, false) == Gesture::Lower, "gesture: a 12 cm slide down lowers the goggles");
    Check(d.Update({0, 0.02, -0.10}, kNoTwist, true, 0.4, true) == Gesture::Raise, "gesture: sliding back up in the same grab raises them (no cooldown)");
    Check(d.Update({0, 0.02, -0.10}, kNoTwist, false, 0.5, false) == Gesture::None && !d.Holding(), "gesture: releasing the grip lets go");
  }
  {  // Grip away from the face (a ledge, the quick inventory) never grabs the goggles.
    GoggleDetector d;
    Check(d.Update({0.1, 0.25, -0.55}, kNoTwist, true, 0.0, false) == Gesture::None, "gesture: grip with the arm out isn't a goggle grab");
    Check(d.Update({0.1, -0.10, -0.55}, kNoTwist, true, 0.3, false) == Gesture::None, "gesture: ... and pulling down from there does nothing");
    Check(d.Update({0, 0.05, -0.10}, kNoTwist, true, 0.4, false) == Gesture::None, "gesture: moving into the zone while already gripping doesn't grab");
  }
  {  // Goggles down: a downward slide does nothing; an upward one raises.
    GoggleDetector d;
    d.Update({0, 0.0, -0.10}, kNoTwist, true, 0.0, true);
    Check(d.Update({0, -0.10, -0.10}, kNoTwist, true, 0.2, true) == Gesture::None, "gesture: sliding down with the goggles already down does nothing");
    Check(d.Update({0, -0.01, -0.10}, kNoTwist, true, 0.4, true) == Gesture::Raise, "gesture: sliding up from the lowest point raises them");
  }
  {  // The mode dial: while holding the goggles, a 40-degree clockwise twist about the pointing axis is
     // one "next"; counter-clockwise is "previous"; a 20-degree wobble is nothing; not holding: nothing.
    const auto twist = [](double deg) {
      const double h = deg * 3.14159265358979 / 360.0;
      return scctvr::xrmath::Quat{0, 0, std::sin(h), std::cos(h)};  // About the hand's own z (pointing) axis.
    };
    Check(std::fabs(TwistAboutPointing(kNoTwist, twist(-40)) + 40 * 3.14159265358979 / 180) < 1e-9,
          "gesture: twist angle about the pointing axis");
    GoggleDetector d;
    d.Update({0, 0.0, -0.10}, kNoTwist, true, 0.0, true);
    Check(d.Update({0, 0.0, -0.10}, twist(-20), true, 0.1, true) == Gesture::None, "gesture: a small wobble (20 degrees) doesn't turn the dial");
    Check(d.Update({0, 0.0, -0.10}, twist(-40), true, 0.2, true) == Gesture::DialNext, "gesture: twisting clockwise turns the dial to the next mode");
    Check(d.Update({0, 0.0, -0.10}, twist(-80), true, 0.3, true) == Gesture::DialNext, "gesture: another 40 degrees is another click");
    Check(d.Update({0, 0.0, -0.10}, twist(-40), true, 0.4, true) == Gesture::DialPrev, "gesture: twisting back counter-clockwise goes back");
    GoggleDetector e;
    Check(e.Update({0.1, 0.3, -0.6}, kNoTwist, true, 0.0, false) == Gesture::None &&
              e.Update({0.1, 0.3, -0.6}, twist(-60), true, 0.1, false) == Gesture::None,
          "gesture: twisting a hand that isn't holding the goggles does nothing");
  }
  // Head frame: a hand 20 cm in front of a head turned 90 degrees left is at -z in the head frame.
  const scctvr::xrmath::Vec3 r = HeadRelative(scctvr::sim::FromYawPitchRoll(90, 0, 0), {0, 1.6, 0}, {-0.2, 1.6, 0});
  Check(std::fabs(r.z + 0.2) < 1e-9 && std::fabs(r.x) < 1e-9, "gesture: hand position measured in the head's frame");
}

void TestThrust() {
  using scctvr::gestures::ThrustDetector;
  using V = scctvr::xrmath::Vec3;
  {  // Both hands shoved forward 2 cm in one 1/90 s tick (1.8 m/s), out in front: a thrust; then cooldown.
    ThrustDetector d;
    const V a[2] = {{-0.2, -0.3, -0.25}, {0.2, -0.3, -0.25}}, b[2] = {{-0.2, -0.3, -0.27}, {0.2, -0.3, -0.27}};
    d.Update(a, 0.0);
    Check(d.Update(b, 1.0 / 90), "thrust: both hands forward fast grabs");
    const V c[2] = {{-0.2, -0.3, -0.29}, {0.2, -0.3, -0.29}};
    Check(!d.Update(c, 2.0 / 90), "thrust: cooldown stops a repeat");
  }
  {  // Only one hand: no.
    ThrustDetector d;
    const V a[2] = {{-0.2, -0.3, -0.25}, {0.2, -0.3, -0.25}}, b[2] = {{-0.2, -0.3, -0.27}, {0.2, -0.3, -0.25}};
    d.Update(a, 0.0);
    Check(!d.Update(b, 1.0 / 90), "thrust: one hand alone isn't a grab");
  }
  {  // Both forward but slowly (0.45 m/s): no.
    ThrustDetector d;
    const V a[2] = {{-0.2, -0.3, -0.25}, {0.2, -0.3, -0.25}}, b[2] = {{-0.2, -0.3, -0.255}, {0.2, -0.3, -0.255}};
    d.Update(a, 0.0);
    Check(!d.Update(b, 1.0 / 90), "thrust: a slow reach isn't a grab");
  }
  {  // Fast, but hands still at the chest (not out in front): no.
    ThrustDetector d;
    const V a[2] = {{-0.2, -0.3, 0.0}, {0.2, -0.3, 0.0}}, b[2] = {{-0.2, -0.3, -0.02}, {0.2, -0.3, -0.02}};
    d.Update(a, 0.0);
    Check(!d.Update(b, 1.0 / 90), "thrust: hands must be out in front");
  }
}

void TestDoors() {
  using namespace scctvr::doors;
  Check(!IsOpenYaw(0, 0) && !IsOpenYaw(1000, 0), "door: at (or within 8 degrees of) its closed yaw it's closed");
  Check(IsOpenYaw(-16384, 0) && IsOpenYaw(3000, 0), "door: swung either way it's open");
  Check(!IsOpenYaw(65000, 64900) && IsOpenYaw(1000, 63000), "door: works across the yaw wrap");
  Check(YawTowards(0, 0, 10, 0) == 0 && YawTowards(0, 0, 0, 10) == 16384, "door: hinge-to-hand yaw (east 0, +Y 90 deg)");
  // Door closed at 0, opens to +16384 (90 deg).
  Check(DragYaw(0, 5000, 5000, 0, 16384) == 0, "door drag: no swing around the hinge, no move");
  Check(DragYaw(0, 5000, 9000, 0, 16384) == 4000, "door drag: the door follows the hand's swing around the hinge");
  Check(DragYaw(0, 5000, 1000, 0, 16384) == 0 && DragYaw(8000, 0, 20000, 0, 16384) == 16384,
        "door drag: stops at closed and at fully open");
  Check(DragYaw(16384, 20000, 14000, 0, 16384) == 10384, "door drag: pulling an open door swings it back");
  Check(DragYaw(0, 0, 4000, 0, -16384) == 0 && DragYaw(0, 0, -4000, 0, -16384) == -4000,
        "door drag: doors that open the other way follow the other way");
  Check(DragYaw(65000, 32000, -32000, 64000, 64000 + 16384) == 65000 + 1536, "door drag: works across the yaw wrap");
}

void TestActionWheel() {  // 9c: the door action wheel and the tarp knife cut.
  using namespace scctvr::wheel;
  Check(IconFor("PICK LOCK", "EDoorInteraction") == kPickLock && IconFor("BREAK LOCK", "") == kBreakLock &&
            IconFor("OPTIC CABLE", "EDoorInteraction") == kOpticCable,
        "wheel: the locked door's three choices get their icons");
  Check(IconFor("OPEN DOOR STEALTH", "") == kOpenStealth && IconFor("OPEN DOOR", "") == kOpenDoor && IconFor("BASH DOOR", "") == kBashDoor,
        "wheel: stealth and bash are told from a plain open");
  Check(IconFor("Cut", "EInteraction") == kKnife && IconFor("", "ESBSlashInteraction") == kKnife && IconFor("USE", "EComputerInteraction") == kGeneric,
        "wheel: a cut (any case) is the knife; anything else the plain icon");
  Check(IconFor("EXECUTE", "EComputerInteraction") == kGeneric && IconFor("CUT TARP", "") == kKnife, "wheel: \"cut\" only as a whole word");
  const Lens top = LensAt(0, 3), right = LensAt(1, 3), left = LensAt(2, 3);
  Check(std::fabs(top.x) < 1e-9 && top.y > 0.5 && right.x > 0.4 && right.y < 0 && left.x < -0.4 && left.y < 0,
        "wheel: three lenses - the first at the top, then clockwise (bottom right, bottom left)");
  Check(top.r > 0.2 && top.r + 0.55 < 0.95, "wheel: the lenses fit inside the housing");
  for (int n = 2; n <= 8; ++n) {
    const Lens a = LensAt(0, n), b = LensAt(1, n);
    Check(std::hypot(a.x - b.x, a.y - b.y) > a.r + b.r, "wheel: neighbouring lenses don't overlap (2 to 8 choices)");
  }
  Check(Pick(0, 0.02, 3, 0.045) == -1, "wheel: in the middle nothing is chosen (let go there to cancel)");
  Check(Pick(0, 0.1, 3, 0.045) == 0 && Pick(0.1, -0.06, 3, 0.045) == 1 && Pick(-0.1, -0.06, 3, 0.045) == 2,
        "wheel: gliding up, down-right and down-left picks those lenses");
  Check(Pick(0.08, 0.08, 4, 0.045) == 0 || Pick(0.08, 0.08, 4, 0.045) == 1, "wheel: a diagonal picks a neighbouring lens");
  Check(Pick(0.09, 0.0, 4, 0.045) == 1 && Pick(0, -0.09, 4, 0.045) == 2 && Pick(-0.09, 0, 4, 0.045) == 3, "wheel: four lenses at the compass points");

  Canvas c(64, 64);
  c.Disc(32, 32, 10, {1, 0, 0, 1});
  Check(c.At(32, 32).a > 0.99f && c.At(32, 32).r > 0.99f && c.At(2, 2).a == 0, "canvas: a disc fills its middle and leaves the corners clear");
  c.Line(0, 50, 63, 50, 3, {0, 1, 0, 0.5f});
  Check(std::fabs(c.At(10, 50).a - 0.5f) < 0.02f && c.At(10, 46).a == 0, "canvas: a line is as see-through as its colour, and thin");
  c.Polyline({5, 5, 20, 5, 20, 20}, 3, {0, 0, 1, 0.5f});
  Check(std::fabs(c.At(19, 5).a - 0.5f) < 0.03f, "canvas: a polyline's joint isn't drawn twice");
  const std::vector<uint8_t> bgra = c.Bgra();
  Check(bgra.size() == 64 * 64 * 4 && bgra[(32 * 64 + 32) * 4 + 2] == 255 && bgra[(32 * 64 + 32) * 4] == 0, "canvas: BGRA order out");
  Canvas w(256, 256);
  DrawWheel(w, {kPickLock, kBreakLock, kOpticCable}, {});
  Check(w.At(128, 128).a > 0.9f && w.At(2, 2).a == 0, "wheel picture: the hub drawn, the corners clear");
  Canvas t(32, 16);
  t.Text(std::vector<uint8_t>(4 * 2, 255), 4, 2, 16, 8, 8, {1, 1, 1, 1});
  Check(t.At(16, 8).a > 0.99f && t.At(1, 1).a == 0, "canvas: text scaled up around its centre");

  CutRules rules;
  rules.length = 0.55;
  Cut cut;
  CutStep(cut, 0.01, 0.0, 0.03, false, rules);
  Check(cut.state == CutState::kWaiting, "cut: no plunge without the knife in hand");
  CutStep(cut, 0.25, 0.0, 0.0, true, rules);
  Check(cut.state == CutState::kWaiting, "cut: the knife beside the circle doesn't plunge");
  CutStep(cut, 0.02, -0.01, 0.03, true, rules);
  Check(cut.state == CutState::kCutting && cut.plunged, "cut: the knife's tip into the circle plunges it");
  CutStep(cut, 0.03, -0.25, -0.02, true, rules);
  Check(cut.state == CutState::kCutting && !cut.plunged && cut.progress > 0.4 && cut.progress < 0.5, "cut: drawn down, the cut follows");
  CutStep(cut, 0.0, -0.1, 0.0, true, rules);
  Check(cut.progress > 0.4, "cut: going back up doesn't undo the cut so far");
  CutStep(cut, 0.0, -0.53, 0.0, true, rules);
  Check(cut.state == CutState::kDone && cut.progress == 1, "cut: at the arrow the tarp is cut");
  Cut slip;
  CutStep(slip, 0, 0, 0, true, rules);
  CutStep(slip, 0.35, -0.2, 0, true, rules);
  Check(slip.state == CutState::kWaiting && slip.slipped && slip.progress == 0, "cut: off the line sideways, the knife slips out");
  CutStep(slip, 0, 0, 0, true, rules);
  CutStep(slip, 0, -0.2, 0.5, true, rules);
  Check(slip.slipped, "cut: pulled back out of the tarp, it starts again");
  CutStep(slip, 0, 0, 0, true, rules);
  CutStep(slip, 0, -0.2, 0, false, rules);
  Check(slip.slipped, "cut: the knife put away, it starts again");
}

void TestTraversal() {
  using namespace scctvr;
  Check(traversal::ClimbInput(0) == 0.f && traversal::ClimbInput(1.5) == 0.f, "climb: a hand barely moving doesn't climb");
  Check(traversal::ClimbInput(12) == 1.f && traversal::ClimbInput(-40) == -1.f && traversal::ClimbInput(6) == 0.5f,
        "climb: 12 cm or more of pull is full input, half of it half");
  Check(gestures::InMouthZone({0, -0.12, -0.08}) && !gestures::InMouthZone({0, 0.0, -0.08}) && !gestures::InMouthZone({0, -0.12, -0.5}) &&
            !gestures::InMouthZone({0.2, -0.12, -0.08}), "whistle: grip in front of the mouth only (not the goggles, not reaching out)");
  Check(!gestures::InMouthZone({0.08, -0.20, -0.10}) && !gestures::InMouthZone({0.0, -0.16, -0.05}),
        "whistle: a hand on its way to the knife (chest) doesn't whistle (5q)");
  Check(comfort::IsWallState("s_SideToWall") && !comfort::IsWallState("s_PlayerWalking"), "wall hug state");
  Check(comfort::IsHandClimbState("s_NarrowLadder") && comfort::IsHandClimbState("s_HandOverHand") && comfort::IsHandClimbState("s_Ledge") &&
            !comfort::IsHandClimbState("s_HandOverHandFeetUp") && !comfort::IsHandClimbState("s_PlayerWalking"),
        "climb: hands drive ladders, pipes, ledges; legs-up leaves them free");
}

void TestVrMenu() {  // 9a: VR SETTINGS's choices and rows.
  using namespace scctvr::vrmenu;
  Check(MenuSlot(5, false) == 5 && MenuSlot(7, false) == 7, "vr menu: under EXIT (game mode selection) and under EXTRAS (main menu)");
  Check(MenuSlot(6, false) == kSlotKeep && MenuSlot(4, false) == kSlotKeep && MenuSlot(8, false) == kSlotKeep,
        "vr menu: an odd count of the game's buttons leaves VR SETTINGS where it is (no jumping)");
  Check(MenuSlot(6, true) == 6 && MenuSlot(7, true) == 6 && MenuSlot(0, true) == kSlotHide && MenuSlot(1, false) == kSlotHide,
        "vr menu: the pause menu's spot never moves; no list, no VR SETTINGS");
  {  // 9b: the game's buttons counted (bars ~70 bright over gaps ~30, the strip left of them ~20 - menu_dump.bmp).
    const int rpp = 20, rows = rpp * 11, cols = 16, out = 4;
    auto picture = [&](int buttons, float leftLum) {
      std::vector<float> lum(static_cast<size_t>(rows) * cols, 30.f);
      for (int r = 0; r < rows; ++r)
        for (int c = 0; c < cols; ++c) {
          const bool bar = r / rpp < buttons && r % rpp < 15;
          lum[static_cast<size_t>(r) * cols + c] = c < out ? leftLum : bar ? 70.f : 30.f;
        }
      return lum;
    };
    Check(CountMenuButtons(picture(5, 20), rows, cols, out, rpp, 0.746) == 5, "vr menu: five of the game's buttons counted");
    Check(CountMenuButtons(picture(7, 20), rows, cols, out, rpp, 0.746) == 7, "vr menu: seven counted");
    Check(CountMenuButtons(picture(0, 20), rows, cols, out, rpp, 0.746) == 0, "vr menu: none where there's no list");
    Check(CountMenuButtons(picture(6, 70), rows, cols, out, rpp, 0.746) == 0, "vr menu: rows as bright left of the column aren't its buttons");
    auto hovered = [&](int buttons, int on) {  // The game's highlight on button `on`: its gap as bright as the bar.
      auto lum = picture(buttons, 20);
      for (int r = on * rpp; r < (on + 1) * rpp; ++r)
        for (int c = out; c < cols; ++c) lum[static_cast<size_t>(r) * cols + c] = 90.f;
      return lum;
    };
    Check(CountMenuButtons(hovered(6, 0), rows, cols, out, rpp, 0.746) == 6 && CountMenuButtons(hovered(6, 3), rows, cols, out, rpp, 0.746) == 6,
          "vr menu: the button under the pointer still counts (the clip: the entry jumped to it)");
    Check(CountMenuButtons(hovered(6, 5), rows, cols, out, rpp, 0.746) == 5, "vr menu: the last one hovered reads one fewer (the filter keeps it)");
    ButtonCountFilter f;
    bool changed = false;
    for (int i = 0; i < 2; ++i) changed |= FilterButtonCount(f, 6);
    Check(!changed && f.shown == -1, "vr menu: a list waits until it's settled");
    Check(FilterButtonCount(f, 6) && f.shown == 6, "vr menu: settled, shown");
    for (int i = 0; i < 5; ++i) FilterButtonCount(f, 5);
    Check(f.shown == 6, "vr menu: one fewer (the last button hovered) doesn't move the entry");
    for (int i = 0; i < 2; ++i) FilterButtonCount(f, 3);
    Check(f.shown == 6, "vr menu: a passing count doesn't move it");
    Check(!FilterButtonCount(f, 0) && f.shown == 6, "vr menu: one odd look doesn't hide it");
    Check(FilterButtonCount(f, 1) && f.shown == 1, "vr menu: the list gone (twice running) hides it");
    for (int i = 0; i < 3; ++i) FilterButtonCount(f, 7);
    Check(f.shown == 7, "vr menu: a new list once settled");
  }
  Check(NearestIndex({15, 30, 45, 60, 90}, 44) == 2 && NearestIndex({0, 0.3, 0.5, 0.8}, 0.75) == 3, "vr menu: the nearest choice");
  Check(StepIndex(4, 5, 1, true) == 0 && StepIndex(0, 5, -1, true) == 4 && StepIndex(4, 5, 1, false) == 4, "vr menu: choices wrap round");
  Check(std::fabs(StepValue(9, 1, -10, 30, 1) - 10) < 1e-9 && std::fabs(StepValue(30, 1, -10, 30, 1) - 30) < 1e-9, "vr menu: a slider stops at its end");
  Check(std::fabs(StepValue(-4.37, 1, -10, 15, 1) - (-4)) < 1e-9 && std::fabs(StepValue(-4.37, 1, -10, 15, -1) - (-5)) < 1e-9,
        "vr menu: a value moved by hand steps onto the grid first");
  Check(std::fabs(StepValue(0.05, 0.05, -0.5, 0.5, -1)) < 1e-9, "vr menu: steps of 5 cm reach zero");
  ListLayout l;
  l.x0 = 0.1, l.x1 = 0.9, l.top = 0.2, l.pitch = 0.05, l.height = 0.04;
  Check(RowAt(l, 4, 0.5, 0.21) == 0 && RowAt(l, 4, 0.5, 0.345) == 2 && RowAt(l, 4, 0.5, 0.41) == -1 && RowAt(l, 4, 0.05, 0.21) == -1 &&
            RowAt(l, 4, 0.5, 0.19) == -1,
        "vr menu: the row under the laser");
}

void TestComfort() {
  using namespace scctvr::comfort;
  Check(IsTransitionState("s_GrabbingLedge") && IsTransitionState("s_HoistingAboveLedge") && !IsTransitionState("s_Roll"),
        "comfort: climb-up transitions fade; the crouch/stand roll doesn't (PLAYTEST-4a)");
  Check(IsClimbState("s_NarrowLadder") && IsClimbState("s_ZipLine") && !IsClimbState("s_PlayerWalking") && !IsClimbState("s_Ledge"),
        "comfort: ladders and ziplines get the climb tunnel, walking and ledges don't");
  Check(!IsTransitionState("s_PlayerWalking") && !IsTransitionState("s_Ledge") && !IsTransitionState("s_ZipLine") &&
            !IsTransitionState("s_Pipe"), "comfort: walking and sustained traversal don't fade");
  Check(IsGroundState("s_PlayerWalking") && IsGroundState("") && !IsGroundState("s_NarrowLadder") && !IsGroundState("s_Pipe") &&
            !IsGroundState("s_Ledge"), "comfort: the stick is head-steered on the ground only, raw on ladders/pipes/ledges");
  Check(IsHoldingState("s_Grab") && IsHoldingState("s_Carry") && !IsHoldingState("s_PlayerWalking") && IsGroundState("s_Grab"),
        "comfort: holding a guard/body is head-steered (Strafe held)");
  Check(IsStayPutState("s_OpenDoorStealth") && !IsStayPutState("s_PlayerWalking") && !IsStayPutState("s_OpenDoor"),
        "comfort: the stealth door keeps the view where you stood");
  Check(IsInteractState("s_OpenDoorStealth") && IsInteractState("S_Pickup") && !IsInteractState("s_PlayerWalking") &&
            !IsInteractState("s_NarrowLadder"), "comfort: doors and pickups glide in with a steady view heading");
  Check(CrouchDecision(false, false, 0.35, 0.3) == +1, "comfort: crouching for real crouches Sam");
  Check(CrouchDecision(false, false, 0.25, 0.3) == 0, "comfort: a small dip does nothing");
  Check(CrouchDecision(false, true, 0.5, 0.3) == 0, "comfort: already crouched by the stick: no extra tap");
  Check(CrouchDecision(true, true, 0.25, 0.3) == 0, "comfort: hysteresis holds the crouch near the threshold");
  Check(CrouchDecision(true, true, 0.1, 0.3) == -1, "comfort: standing up stands Sam");
}

void TestSimScript() {
  using namespace scctvr::sim;
  // Yaw +90 turns the forward ray (-z) to the left (-x); pitch +30 raises it.
  const scctvr::xrmath::Vec3 left = scctvr::xrmath::Rotate(FromYawPitchRoll(90, 0, 0), {0, 0, -1});
  Check(std::fabs(left.x + 1) < 1e-9 && std::fabs(left.z) < 1e-9, "sim: yaw +90 looks left");
  const scctvr::xrmath::Vec3 up = scctvr::xrmath::Rotate(FromYawPitchRoll(0, 30, 0), {0, 0, -1});
  Check(std::fabs(up.y - 0.5) < 1e-9, "sim: pitch +30 looks up");

  Script s;
  std::string err;
  Check(s.Load(Parse(R"({"name":"t","steps":[
      {"t":0,"mark":true},
      {"t":1,"left":{"stick":[0,1]},"head":{"ypr":[90]}},
      {"t":2,"right":{"click":true},"check":{"moved_min_m":0.5}}]})"), err), "sim: script loads");
  Check(s.At(0.5).controls[0].stickY == 0, "sim: before a step, its controls aren't applied");
  Check(s.At(1.5).controls[0].stickY == 1, "sim: a step's controls apply from its time");
  Check(s.At(2.5).controls[0].stickY == 1 && s.At(2.5).controls[1].stickClick, "sim: later steps inherit earlier settings");
  Check(std::fabs(scctvr::xrmath::Rotate(s.At(2.5).head.orientation, {0, 0, -1}).x + 1) < 1e-9, "sim: head pose inherited");
  Check(!Script().Load(Parse(R"({"steps":[{"t":1},{"t":0}]})"), err), "sim: time going backwards is rejected");
  Check(!Script().Load(Parse(R"({"steps":[{"t":0,"check":{"bogus":1}}]})"), err), "sim: unknown check is rejected");

  Probes mark, now;
  mark.valid = now.valid = true;
  now.x = 80;  // 0.8 m at 100 units/m
  now.yawDeg = -170;
  mark.yawDeg = 170;  // 20 degrees across the wrap
  std::string detail;
  Check(Evaluate({"moved_min_m", 0.5}, mark, now, detail), "sim: moved_min passes at 0.8 m");
  Check(!Evaluate({"moved_max_m", 0.5}, mark, now, detail), "sim: moved_max fails at 0.8 m");
  Check(Evaluate({"turned_max_deg", 30}, mark, now, detail), "sim: turning wraps around 180");
  mark.eyeHeight = 64;
  now.eyeHeight = 36.5;
  Check(Evaluate({"eye_changed_min", 20}, mark, now, detail), "sim: eye_changed_min counts crouching");
  Check(Evaluate({"eye_changed_min", 20}, now, mark, detail), "sim: eye_changed_min counts standing up");
  Check(!Evaluate({"eye_changed_max", 1}, mark, now, detail), "sim: eye_changed_max catches a stance change");
  now.buttonsDown = {"crouch"};
  Check(Evaluate({"buttons_down", 0, false, {"crouch"}}, mark, now, detail), "sim: buttons_down");
  Check(!Evaluate({"buttons_up", 0, false, {"crouch"}}, mark, now, detail), "sim: buttons_up");
  now.valid = false;
  Check(!Evaluate({"screen", 0, false}, mark, now, detail), "sim: no game state fails");

  scctvr::json::Value doc;
  Check(scctvr::json::ParseFile(Widen(SCCTVR_CONFIG_DIR) + L"\\..\\docs\\playtests\\sim\\stage3.json", doc, err) &&
            Script().Load(doc, err), "shipped: sim/stage3.json loads");
}

}  // namespace

// 9c: SCCTVR_DUMP_WHEEL=<folder> writes the wheel, highlight, guide and circle pictures there as .bmp (over dark grey),
// to look at without the headset.
void DumpBmp(const scctvr::wheel::Canvas& c, const std::string& path) {
  const int w = c.W(), h = c.H();
  std::vector<uint8_t> px(size_t(w) * h * 3);
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x) {
      const scctvr::wheel::Colour k = c.At(x, h - 1 - y);
      const float bg = 0.16f;
      uint8_t* p = &px[(size_t(y) * w + x) * 3];
      p[0] = static_cast<uint8_t>((k.b * k.a + bg * (1 - k.a)) * 255), p[1] = static_cast<uint8_t>((k.g * k.a + bg * (1 - k.a)) * 255),
      p[2] = static_cast<uint8_t>((k.r * k.a + bg * (1 - k.a)) * 255);
    }
  BITMAPFILEHEADER fh{0x4D42, static_cast<DWORD>(54 + px.size()), 0, 0, 54};
  BITMAPINFOHEADER ih{sizeof ih, w, h, 1, 24, BI_RGB};
  FILE* f = nullptr;
  if (fopen_s(&f, path.c_str(), "wb") != 0 || !f) {
    printf("could not write %s\n", path.c_str());
    return;
  }
  fwrite(&fh, sizeof fh, 1, f), fwrite(&ih, sizeof ih, 1, f), fwrite(px.data(), 1, px.size(), f), fclose(f);
}
void DumpWheelPictures() {
  char dir[512] = {};
  if (!GetEnvironmentVariableA("SCCTVR_DUMP_WHEEL", dir, sizeof dir)) return;
  using namespace scctvr::wheel;
  Canvas w3(512, 512), w6(512, 512), hi(160, 160), guide(kGuideW, kGuideH), atlas((kPulseFrames + 2) * kCircleCell, kCircleCell), icons(9 * 128, 128);
  DrawWheel(w3, {kPickLock, kBreakLock, kOpticCable}, {});
  DrawWheel(w6, {kOpenDoor, kOpenStealth, kBashDoor, kOpticCable, kKeypad, kKnife}, {});
  DrawHighlight(hi), DrawGuide(guide), DrawCircleAtlas(atlas);
  for (int i = 0; i < kIcons; ++i) DrawIcon(icons, static_cast<Icon>(i), i * 128 + 64, 64, 1.6, {0.58f, 0.78f, 0.44f, 1}, 3);
  const std::string d = dir;
  DumpBmp(w3, d + "/wheel3.bmp"), DumpBmp(w6, d + "/wheel6.bmp"), DumpBmp(hi, d + "/highlight.bmp"), DumpBmp(guide, d + "/guide.bmp");
  DumpBmp(atlas, d + "/circles.bmp"), DumpBmp(icons, d + "/icons.bmp");
  printf("wheel pictures written to %s\n", dir);
}

// 2026-12-07: Windows up 27 days (GetTickCount 2.34e9, past 2^31) read every never-set "until" timer as running.
void TestTicks() {
  using scctvr::ticks::Before;
  const DWORD longUp = 2342504343u;  // From the user's log.
  Check(!Before(0, longUp), "ticks: a timer never set isn't running after 24.8 days up");
  Check(!Before(0, 5000), "ticks: a timer never set isn't running just after start");
  Check(Before(longUp + 120, longUp), "ticks: a fresh 120 ms tap is running after 24.8 days up");
  Check(!Before(longUp - 1, longUp), "ticks: a past deadline isn't running");
  Check(Before(10u, 0xFFFFFFF0u), "ticks: a deadline across the 49.7-day wrap is running");
  Check(!Before(0xFFFFFFF0u, 10u), "ticks: a deadline before the wrap has passed after it");
}

int main() {
  TestTicks();
  TestXrMath();
  TestActionMap();
  TestShippedBindings();
  TestSimScript();
  TestComfort();
  TestGestures();
  TestDoors();
  TestActionWheel();
  DumpWheelPictures();
  TestTraversal();
  TestVrMenu();
  TestThrust();
  TestJson();
  TestValidation();
  TestShippedConfig();
  TestBrokenUserFile();
  TestLogReadableWhileOpen();
  printf("%d passed, %d failed\n", g_passed, g_failed);
  return g_failed == 0 ? 0 : 1;
}
