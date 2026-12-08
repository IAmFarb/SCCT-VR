#include "debug/debug_menu.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <cstdio>
#include <string>
#include <mutex>

#include "core/mod.h"
#include "core/ue_reflect.h"
#include "diagnostics/log.h"
#include "diagnostics/mesh_capture.h"
#include "input/xr_session.h"
#include "body/sam_hands.h"

namespace scctvr::render {
void BackBufferSize(unsigned& w, unsigned& h);
}
namespace scctvr::camera {
bool CallFunction(uintptr_t object, uintptr_t function, void* parms);
uintptr_t LastController();
}

namespace scctvr::debugmenu {
namespace {

// The single-player maps (Data\Maps\*.scl, without the co-op training and the menu).
const char* const kLevels[] = {"01_Lighthouse", "02_CargoShip", "03_Bank",   "04_Penthouse", "05_Displace01", "06_Hokkaido",
                               "07_Battery",    "08_SeoulOne",  "09_SeoulTwo", "10_Bathhouse", "11_KokuboSosho", "01_Panama",
                               "02_seoulthree", "03_ChemBunker", "04_GCS",   "05_NuclearPlant", "07_UNhq"};
constexpr int kLevelCount = sizeof(kLevels) / sizeof(kLevels[0]);
// Sliders for dragging bodies (user, 2026-11-03: "add sliders to the debug menu for body weight and stiffness of limbs ...
// so I can dial in the feeling of moving knocked out bodies instead of you guessing"). Pointing at the left half of a
// slider row lowers it, the right half raises it; the value is written to user.json (hot reload applies it at once and
// it stays). "Limb stiffness" is how strongly the rest of him follows the held part (the ragdoll's own joint stiffness
// is inside Havok, out of reach).
struct Slider {
  const char* label;
  const char* key;
  double min, max, step;
  const char* fmt;
};
// 7d ("add higher values on the menu"): the ranges doubled or more; "Stiff limb hold" is how hard a dragged limb is
// held straight (with "Stiff limbs" on).
const Slider kSliders[] = {{"Body weight", "body.drag_weight", 1, 40, 1, "%.0f"},
                           {"Limb stiffness", "body.drag_body_gain", 0, 6, 0.2, "%.1f"},
                           {"Top speed", "body.drag_max_speed_cm", 1, 50, 1, "%.0f"},
                           {"Max tug", "body.drag_max_impulse", 50, 8000, 100, "%.0f"},
                           {"Stiff limb hold", "body.drag_limb_stiffness", 0, 4, 0.2, "%.1f"},
                           {"Frozen limb hold", "body.drag_freeze_stiffness", 0, 4, 0.2, "%.1f"},
                           {"Limb calm", "body.drag_calm", 0, 1, 0.1, "%.1f"},  // 7i: the limbs' swing taken out each step.
                           {"Body lightness", "body.drag_lightness", 0, 1, 0.1, "%.1f"},  // 7l: his weight partly carried.
                           // 7m/7t: Sam's fist: each joint's bend, tried live.
                           {"Sam's knuckle bend (deg)", "body.finger_curl_deg", -150, 150, 5, "%.0f"},
                           {"Sam's finger tip bend (deg)", "body.finger_tip_deg", -150, 150, 5, "%.0f"},
                           {"Sam's thumb bend (deg)", "body.finger_thumb_deg", -150, 150, 5, "%.0f"},
                           // 7h: the most a shot strays with the laser red (green: none).
                           {"Gun spread, red laser (deg)", "weapons.spread_max_deg", 0, 10, 0.5, "%.1f"}};
constexpr int kSliderCount = sizeof(kSliders) / sizeof(kSliders[0]);
enum : int { kTitle = 0, kGod, kInvisible, kDrag, kStiff, kFreeze, kHoldLimb, kSliderFirst, kResetBody = kSliderFirst + kSliderCount, kFps, kRes, kCapture, kSamHands, kFingerAxis, kThumbAxis, kFingerMode, kCopyLeft, kCopyRight, kPipeGrip, kLevelHeader, kFirstLevel };
std::map<std::string, double> g_sliderShown;  // Values just set (shown until the reloaded settings catch up).
int g_pipeGrip = -1;  // 9e: the pipe-grip switch as just clicked (-1: as the settings say).
bool PipeGrip() { return g_pipeGrip >= 0 ? g_pipeGrip == 1 : mod::Cfg()->GetBool("body.pipe_grip_follows_hand", true); }

// Writes "key": value into user.json (replacing the key's line, or adding it before the closing brace).
void WriteUserSettingText(const std::string& key, const std::string& valueText) {
  const std::wstring path = mod::DataDir() + L"\\user.json";
  FILE* f = nullptr;
  std::string text;
  if (!_wfopen_s(&f, path.c_str(), L"rb") && f) {
    char buf[4096];
    for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
    fclose(f);
  }
  const char* val = valueText.c_str();
  const std::string quoted = "\"" + key + "\"";
  const size_t at = text.find(quoted);
  if (at != std::string::npos) {
    const size_t colon = text.find(':', at), end = text.find_first_of(",\r\n}", colon);
    if (colon == std::string::npos || end == std::string::npos) return;
    text.replace(colon + 1, end - colon - 1, std::string(" ") + val);
  } else {
    const size_t close = text.rfind('}');
    if (close == std::string::npos) return;
    const size_t last = text.find_last_not_of(" \t\r\n", close - 1);
    const bool empty = last == std::string::npos || text[last] == '{';
    text.insert(last + 1, std::string(empty ? "" : ",") + "\n  " + quoted + ": " + val);
  }
  if (!_wfopen_s(&f, path.c_str(), L"wb") && f) {
    fwrite(text.data(), 1, text.size(), f);
    fclose(f);
  }
  LOG_I("debug", "%s = %s (user.json)", key.c_str(), val);
}
void WriteUserSetting(const std::string& key, double value) {
  char val[32];
  snprintf(val, sizeof val, "%g", value);
  WriteUserSettingText(key, val);
}


std::atomic<bool> g_god{false}, g_invisible{false}, g_drag{false}, g_stiff{true}, g_freeze{false}, g_holdLimb{true};
std::atomic<unsigned> g_version{1};
std::mutex g_queueMutex;
std::vector<int> g_queue;  // Clicked rows waiting for the game thread.
std::atomic<int> g_pending{0};  // Rows queued (so the game thread checks without locking).

// Runs a console command through the engine (Actor.ConsoleCommand, a native: ProcessEvent passes its parameters, PLAYTEST-5l).
// Its string parameter is an FString {data, length incl. terminator, capacity}; this build's strings are wide (UE2 PC).
bool Console(const std::string& command) {
  static uintptr_t fn = ue::FindObject("ConsoleCommand", "Function", "Actor");
  const uintptr_t ctrl = camera::LastController();
  if (!fn || !ue::IsLive(ctrl)) {  // 9c: never a controller the game has freed (a level loading).
    LOG_W("debug", "console '%s': %s", command.c_str(), !fn ? "no ConsoleCommand" : "no controller");
    return false;
  }
  std::wstring w(command.begin(), command.end());
  struct FString {
    const wchar_t* data;
    int32_t num, max;
  };
  const uint16_t parmsSize = ue::Read<uint16_t>(fn + 0x74);  // UFunction ParmsSize (recon PLAYTEST-5l).
  std::vector<uint8_t> parms(std::max<uint16_t>(parmsSize, 64), 0);
  FString s{w.c_str(), static_cast<int32_t>(w.size() + 1), static_cast<int32_t>(w.size() + 1)};
  memcpy(parms.data(), &s, sizeof s);
  camera::CallFunction(ctrl, fn, parms.data());
  // What the game said back (its return string), so a cheat that didn't take shows in the log (5t).
  const uint16_t retOff = ue::Read<uint16_t>(fn + 0x76);
  std::string said;
  if (retOff + sizeof(FString) <= parms.size()) {
    FString r{};
    memcpy(&r, parms.data() + retOff, sizeof r);
    for (int i = 0; r.data && i < r.num - 1 && i < 120; ++i) said += static_cast<char>(r.data[i]);
  }
  LOG_I("debug", "console: %s -> \"%s\"", command.c_str(), said.c_str());
  return true;
}

// God mode: Sam's own bInvincible (Echelon), kept set while on.
bool g_godFlagMissing = false;  // No bInvincible on Sam's classes: god mode goes through the game's cheat instead.

void ApplyGod() {
  static int word = -2;
  static uint32_t mask = 0;
  static int offPawn = -1;
  static bool onController = false;  // bInvincible is declared on the controller's class, not the pawn's.
  if (word == -2) {
    word = -1;
    offPawn = ue::OffsetOf("Controller", "Pawn");
  }
  // 9c (crash: "open 03_Bank" from this menu with god mode on - this ran during the load and read level 1's controller after
  // the game had freed it): only a controller and pawn still in the game's object list.
  uintptr_t ctrl = camera::LastController();
  if (!ue::IsLive(ctrl)) ctrl = 0;
  uintptr_t pawn = ctrl && offPawn >= 0 ? ue::Read<uintptr_t>(ctrl + offPawn) : 0;
  if (!ue::IsLive(pawn)) pawn = 0;
  if (word == -1 && pawn) {
    // PLAYTEST-5t: "god mode on" did nothing (none of EPawn/ESam/Pawn had it). Every BoolProperty named bInvincible is
    // tried; the one declared on Sam's class or a parent class (UStruct.SuperField +0x28) is his.
    static bool searched = false;
    if (!searched) {
      searched = true;
      std::string found;
      for (int i = 0, n = ue::ObjectCount(); i < n && word < 0; ++i) {
        const uintptr_t prop = ue::ObjectAt(i);
        if (!prop || ue::ObjName(prop) != "bInvincible" || ue::ObjName(ue::ObjClass(prop)) != "BoolProperty") continue;
        const uintptr_t owner = ue::ObjOuter(prop);
        found += " " + ue::ObjName(owner);
        // 5u: the log showed it on EPlayerController: the controller's class chain counts too (onController).
        for (int who = 0; who < 2 && word < 0; ++who)
          for (uintptr_t c = ue::ObjClass(who ? ctrl : pawn); c; c = ue::Read<uintptr_t>(c + 0x28))
            if (c == owner) {
              word = ue::PropertyOffset(prop);
              mask = ue::Read<uint32_t>(prop + ue::GetLayout().propOffset + 0x10);  // BoolProperty BitMask (PLAYTEST-1b).
              onController = who == 1;
              break;
            }
      }
      g_godFlagMissing = word < 0;
      LOG_I("debug", "god mode: bInvincible on%s; Sam's (%s%s): word %d mask 0x%X", found.c_str(), ue::ObjName(ue::ObjClass(pawn)).c_str(), onController ? ", on his controller" : "",
            word, mask);
    }
  }
  const uintptr_t target = onController ? ctrl : pawn;
  if (!target || word < 0 || !mask || (mask & (mask - 1))) return;
  uint32_t* w = reinterpret_cast<uint32_t*>(target + word);
  const uint32_t want = g_god ? (*w | mask) : (*w & ~mask);
  if (want != *w) *w = want;
}

// 8p (user: "Enemies ignoring me in debug menu is broken"; the log: the console's "Invisible" answered nothing - the game has no
// such command): Pawn.bInvisible on Sam (the AI's "can't be seen"), kept set while on and cleared when off.
void ApplyInvisible() {
  static uintptr_t prop = 1;
  static int word = -1, offPawn = -1;
  static uint32_t mask = 0;
  if (prop == 1) {
    prop = ue::FindProperty("Pawn", "bInvisible"), offPawn = ue::OffsetOf("Controller", "Pawn");
    if (prop) word = ue::PropertyOffset(prop), mask = ue::Read<uint32_t>(prop + ue::GetLayout().propOffset + 0x10);
    LOG_I("debug", "enemies ignore me: Pawn.bInvisible %s (word %d mask 0x%X)", prop ? "found" : "MISSING", word, mask);
  }
  uintptr_t ctrl = camera::LastController();
  if (!ue::IsLive(ctrl)) ctrl = 0;  // 9c: as ApplyGod - never one the game has freed.
  const uintptr_t pawn = ctrl && offPawn >= 0 ? ue::Read<uintptr_t>(ctrl + offPawn) : 0;
  if (!ue::IsLive(pawn) || word < 0 || !mask || (mask & (mask - 1))) return;
  uint32_t* w = reinterpret_cast<uint32_t*>(pawn + word);
  const uint32_t want = g_invisible ? (*w | mask) : (*w & ~mask);
  if (want != *w) *w = want;
}

// Frame rate (user, 2026-11-02: "make a toggle to change the framerate from 60 to 100"; "Go through the widescreen
// patch file for framerate changes"): the cap is the widescreen fix's own, [MISC] FPSLimit = 60 in
// System\scripts\SplinterCellChaosTheory.WidescreenFix.ini (its note: higher can upset AI pathfinding and physics).
// It reads that once at start, so the toggle rewrites the line and takes effect from the next launch.
std::wstring FpsIniPath() {
  wchar_t exe[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring dir(exe);
  dir = dir.substr(0, dir.find_last_of(L"\\/"));
  return dir + L"\\scripts\\SplinterCellChaosTheory.WidescreenFix.ini";
}

// A whole-number value in the widescreen fix's ini (-1 if missing). With `set` >= 0, rewrites it (keeping the line's
// comment). 9b: any key (FPSLimit, and ResX / ResY for the picture's shape).
int WsfValue(const char* name, int set = -1) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, FpsIniPath().c_str(), L"rb") || !f) return -1;
  std::string text;
  char buf[4096];
  for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
  fclose(f);
  const size_t nameLen = strlen(name);
  size_t at = 0;
  int value = -1;
  while (at < text.size()) {
    const size_t end = std::min(text.find('\n', at), text.size());
    const size_t key = text.find_first_not_of(" \t", at);
    const size_t after = key + nameLen;
    if (key < end && text.compare(key, nameLen, name) == 0 && after < end && (text[after] == ' ' || text[after] == '\t' || text[after] == '=')) {
      const size_t eq = text.find('=', key);
      if (eq < end) {
        value = atoi(text.c_str() + eq + 1);
        if (set >= 0 && set != value) {
          const size_t comment = text.find("//", eq);
          std::string line = std::string(name) + " = " + std::to_string(set);
          if (comment < end) line.resize(std::max<size_t>(line.size() + 1, comment - key), ' '), line += text.substr(comment, end - comment);
          else if (end > 0 && text[end - 1] == '\r') line += '\r';
          text.replace(key, end - key, line);
          FILE* w = nullptr;
          if (!_wfopen_s(&w, FpsIniPath().c_str(), L"wb") && w) {
            fwrite(text.data(), 1, text.size(), w);
            fclose(w);
            LOG_I("debug", "widescreen fix ini: %s = %d (was %d; from the next launch)", name, set, value);
            value = set;
          }
        }
      }
      break;
    }
    at = end + 1;
  }
  return value;
}
// The FPSLimit value in the file (0 if missing). With `set` > 0, rewrites it.
int FpsLimit(int set = 0) { return std::max(0, WsfValue("FPSLimit", set > 0 ? set : -1)); }
// 7a ("the 100 fps limit isn't working ... capped at 60 fps except on the main menu"): the game has a cap of its own in
// levels, SplinterCell3.ini [SIMULATION] MAXFPS=60, besides the widescreen fix's FPSLimit. Both are set together.
bool SetGameIni(const std::string& key, int value);
bool SetGameMaxFps(int value) { return SetGameIni("MAXFPS", value); }

// One "Key=value" line of SplinterCell3.ini set (the first one with that key).
bool SetGameIni(const std::string& key, int value) {
  wchar_t exe[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring path(exe);
  path = path.substr(0, path.find_last_of(L"\\/")) + L"\\SplinterCell3.ini";
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"rb") || !f) return false;
  std::string text;
  char buf[4096];
  for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
  fclose(f);
  const size_t at = text.find("\n" + key + "=");
  if (at == std::string::npos) return false;
  const size_t v = at + key.size() + 2, end = text.find_first_of("\r\n", v);
  const std::string want = std::to_string(value);
  if (text.compare(v, end - v, want) == 0) return true;
  text.replace(v, end - v, want);
  FILE* w = nullptr;
  if (_wfopen_s(&w, path.c_str(), L"wb") || !w) return false;
  fwrite(text.data(), 1, text.size(), w);
  fclose(w);
  LOG_I("debug", "SplinterCell3.ini %s set to %d", key.c_str(), value);
  return true;
}

// The widescreen fix's ini: one "Key = value" line set (its comment kept). Returns the value read (0 if missing); with
// set >= 0 and a different value, rewrites it.
int WsIniKey(const std::string& keyName, int set) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, FpsIniPath().c_str(), L"rb") || !f) return 0;
  std::string text;
  char buf[4096];
  for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
  fclose(f);
  size_t at = 0;
  int value = 0;
  while (at < text.size()) {
    const size_t end = std::min(text.find('\n', at), text.size());
    const size_t key = text.find_first_not_of(" \t", at);
    const size_t eq = text.find('=', key);
    if (key < end && eq < end && text.compare(key, keyName.size(), keyName) == 0 &&
        text.find_first_not_of(" \t", key + keyName.size()) == eq) {
      value = atoi(text.c_str() + eq + 1);
      if (set >= 0 && set != value) {
        const size_t comment = text.find("//", eq);
        std::string line = keyName + " = " + std::to_string(set);
        if (comment < end) line.resize(std::max<size_t>(line.size() + 1, comment - key), ' '), line += text.substr(comment, end - comment);
        else if (end > 0 && text[end - 1] == '\r') line += '\r';
        text.replace(key, end - key, line);
        FILE* w = nullptr;
        if (!_wfopen_s(&w, FpsIniPath().c_str(), L"wb") && w) {
          fwrite(text.data(), 1, text.size(), w);
          fclose(w);
          LOG_I("debug", "widescreen fix: %s = %d (from the next launch)", keyName.c_str(), set);
          value = set;
        }
      }
      break;
    }
    at = end + 1;
  }
  return value;
}

// 7b (user, 2026-11-03: "the game ignoring the ingame resolution in the settings and go off Steam VRs resolution"): the
// widescreen fix renders at ResX x ResY when set; the headset's recommended per-eye size is square (2644 x 2644 here),
// so a borderless window (ForceWindowedMode 1, ForceWindowStyle 1) - fullscreen modes are never square. 0 = the game's.
std::atomic<int> g_recW{0}, g_recH{0};
// 7k (user: "when I launch the game I have to go into settings and adjust resolution cause the resolution gets put to the
// lowest possible"): with the fix's ResX/ResY at 2644 at launch the game started at 640x480 (2644 x 2644 is no display
// mode; the fix then saved 0 back). So the fix's ResX/ResY stay 0 (the desktop size, as before) and the headset's size
// is used by the device itself (7s, render/device_hooks: the back buffer made that size whatever the window is).
void ApplyResolution(bool headset) {
  SyncRenderShape();  // 9c: was ResX / ResY = 0 - every launch undid vr.square_picture (the log: levels drawn 2560x1440 again).
  if (headset && g_recW > 0) {
    WsIniKey("ForceWindowedMode", 1), WsIniKey("ForceWindowStyle", 1);
    SetGameIni("WindowedViewportX", g_recW & ~1), SetGameIni("WindowedViewportY", g_recH & ~1);
  } else if (!headset) {
    WsIniKey("ForceWindowedMode", 0), WsIniKey("ForceWindowStyle", 0);
    SetGameIni("WindowedViewportX", 640), SetGameIni("WindowedViewportY", 480);
  }
}

std::atomic<int> g_fps{-1};  // The cap in the file (read when the panel is first built).
std::atomic<int> g_res{-1};  // 7c: 1 = the headset's resolution (from the setting when first needed).
// 7n ("The sam's hands option in the debug menu didn't do anything"): like the resolution switch, these keep their own
// state - read back from user.json they lagged its reload (~0.5 s), so a second click flipped them back (the log: on, off,
// on, off). -1 = not read from the settings yet.
std::atomic<int> g_samHands{-1}, g_fingerAxis{-1}, g_thumbAxis{-1};  // Axis: 0 pitch, 1 yaw, 2 roll.
std::atomic<int> g_fingerSpace{-1};  // 7y: SetBoneRotation space for the fingers (2: replaces the game's animation, 0: on top of it).
int FingerSpace() {
  if (g_fingerSpace < 0) g_fingerSpace = static_cast<int>(mod::Cfg()->GetFloat("body.finger_space", 0));
  return g_fingerSpace;
}
const char* const kAxes[3] = {"pitch", "yaw", "roll"};
int SamHandsOn() {
  if (g_samHands < 0) g_samHands = mod::Cfg()->GetBool("body.sam_hands", false) ? 1 : 0;
  return g_samHands;
}
int FingerAxis() {
  if (g_fingerAxis < 0) {
    const std::string a = mod::Cfg()->GetEnum("body.finger_axis", "yaw");
    g_fingerAxis = a == "pitch" ? 0 : a == "roll" ? 2 : 1;
  }
  return g_fingerAxis;
}
int ThumbAxis() {  // 7t.
  if (g_thumbAxis < 0) {
    const std::string a = mod::Cfg()->GetEnum("body.finger_thumb_axis", "pitch");
    g_thumbAxis = a == "yaw" ? 1 : a == "roll" ? 2 : 0;
  }
  return g_thumbAxis;
}

void Run(int row) {
  switch (row) {
    case kGod:
      g_god = !g_god;
      ApplyGod();  // Finds Sam's flag the first time (or that there is none).
      if (g_godFlagMissing) Console("Invincible");  // The game's own cheat (bound to I in its key settings).
      LOG_I("debug", "god mode %s", g_god ? "on" : "off");
      break;
    case kInvisible:  // The game's own cheat (bound to J in its key settings): enemies don't see Sam.
      g_invisible = !g_invisible;
      ApplyInvisible();  // 8p: Sam's own flag (the game has no "Invisible" command).
      LOG_I("debug", "enemies ignore me: %s", g_invisible ? "on" : "off");
      break;
    case kDrag:
      g_drag = !g_drag;
      WriteUserSettingText("debug.drag_bodies", g_drag ? "true" : "false");  // 6w: remembered (it reset every launch, so the sliders seemed to do nothing).
      LOG_I("debug", "grab-drag bodies %s", g_drag ? "on" : "off");
      break;
    case kStiff:
      g_stiff = !StiffLimbs();
      WriteUserSettingText("debug.stiff_limbs", g_stiff ? "true" : "false");
      LOG_I("debug", "stiff limbs when dragged %s", g_stiff ? "on" : "off");
      break;
    case kFreeze:  // 7g: the whole pose held while dragged.
      g_freeze = !FreezeLimbs();
      WriteUserSettingText("debug.freeze_limbs", g_freeze ? "true" : "false");
      LOG_I("debug", "freeze limbs when dragged %s", g_freeze ? "on" : "off");
      break;
    case kHoldLimb:  // 7j: the grabbed limb keeps its shape.
      g_holdLimb = !HoldGrabbedLimb();
      WriteUserSettingText("debug.hold_grabbed_limb", g_holdLimb ? "true" : "false");
      LOG_I("debug", "hold the grabbed limb's shape %s", g_holdLimb ? "on" : "off");
      break;
    case kResetBody: {  // 7i (user: "no matter what settings I have the bodies still have this crazy movement"): the
      // log had them far past the defaults (weight 1 = 10x the push, limb stiffness 6 = 20x, max tug 4x).
      const std::pair<const char*, double> defaults[] = {{"body.drag_weight", 10},          {"body.drag_body_gain", 0.3},
                                                         {"body.drag_max_speed_cm", 6},     {"body.drag_max_impulse", 380},
                                                         {"body.drag_limb_stiffness", 1.0}, {"body.drag_freeze_stiffness", 1.0},
                                                         {"body.drag_calm", 0.5}, {"body.drag_lightness", 0.5}};
      for (const auto& [key, value] : defaults) {
        WriteUserSetting(key, value);
        std::lock_guard<std::mutex> lock(g_queueMutex);
        g_sliderShown[key] = value;
      }
      LOG_I("debug", "body sliders reset to their defaults");
      break;
    }
    case kFps: {
      const int fps = g_fps >= 90 ? 60 : 90;  // 9c: 60 or 90 (as VR SETTINGS - GRAPHICS - FRAME RATE; was 60 or 100).
      WriteUserSetting("vr.fps_limit", fps);  // 8h: kept by SyncFrameRateCap from here on.
      {
        const int cap = fps >= 90 ? std::max(fps, 120) : fps;  // As GameFrameCap: the headset paces 90.
        FpsLimit(cap), SetGameMaxFps(cap);
      }
      g_fps = fps;
      break;
    }
    case kSamHands: {  // 7m: his own hands (the gloves off), or the gloves back.
      const bool on = !SamHandsOn();
      g_samHands = on ? 1 : 0;
      WriteUserSettingText("body.sam_hands", on ? "true" : "false");
      WriteUserSettingText("body.gloves", on ? "false" : "true");
      LOG_I("debug", "Sam's own hands %s", on ? "on (gloves off; they show once the menu is closed)" : "off (gloves on)");
      break;
    }
    case kFingerAxis: {  // 7m: pitch -> yaw -> roll.
      g_fingerAxis = (FingerAxis() + 1) % 3;
      const std::string next = kAxes[g_fingerAxis];
      WriteUserSettingText("body.finger_axis", "\"" + next + "\"");
      LOG_I("debug", "finger bend axis: %s", next.c_str());
      break;
    }
    case kThumbAxis: {  // 7t: pitch -> yaw -> roll.
      g_thumbAxis = (ThumbAxis() + 1) % 3;
      WriteUserSettingText("body.finger_thumb_axis", std::string("\"") + kAxes[g_thumbAxis] + "\"");
      LOG_I("debug", "thumb bend axis: %s", kAxes[g_thumbAxis]);
      break;
    }
    case kFingerMode: {  // 7y: his fingers replace the game's hand animation, or bend on top of it.
      g_fingerSpace = FingerSpace() == 2 ? 0 : 2;
      WriteUserSettingText("body.finger_space", g_fingerSpace == 2 ? "2" : "0");
      LOG_I("debug", "Sam's fingers: %s", g_fingerSpace == 2 ? "own pose (the game's hand animation replaced)" : "on top of the game's hand animation");
      break;
    }
    case kCopyLeft:   // 8m: one hand's offset (the hold-X hand adjustment) onto the other, mirrored.
    case kCopyRight:
      body::CopyHandOffset(row == kCopyLeft ? 0 : 1);
      break;
    case kPipeGrip: {  // 9e (user: "For that setting put it in the debug menu instead"): pipe hands turned to the controller.
      g_pipeGrip = PipeGrip() ? 0 : 1;
      WriteUserSettingText("body.pipe_grip_follows_hand", g_pipeGrip ? "true" : "false");
      LOG_I("debug", "pipe grip: %s", g_pipeGrip ? "follows the hand" : "always the one saved pose");
      break;
    }
    case kCapture:
      // 7i: his buffers can't be read back from the GPU; the mod copies them as a level loads, with diag.sam_shadow on.
      if (!mod::Cfg()->GetBool("diag.sam_shadow", false)) {
        WriteUserSettingText("diag.sam_shadow", "true");
        LOG_I("debug", "Sam capture: buffer copies on - load a level from this menu, then click Capture again");
      }
      meshcap::Request();
      break;
    case kRes: {  // 7b: game resolution / the headset's (next launch).
      // 7c: the switch keeps its own state - reading the setting back flipped it twice when clicked again before
      // user.json reloaded (the log: "headset" then "game" within a second), so it never stuck.
      if (g_res < 0) g_res = mod::Cfg()->GetEnum("vr.render_resolution", "game") == "headset";
      const bool headset = !g_res;
      g_res = headset;
      LOG_I("debug", "resolution: %s from the next launch", headset ? "headset" : "game's own");
      WriteUserSettingText("vr.render_resolution", headset ? "\"headset\"" : "\"game\"");
      ApplyResolution(headset);
      break;
    }
    default:
      if (row >= kFirstLevel && row < kFirstLevel + kLevelCount) {
        g_invisible = false;  // A new level starts without the cheat.
        Console(std::string("open ") + kLevels[row - kFirstLevel]);
      }
      return;
  }
  ++g_version;
}

}  // namespace

void SetUserSetting(const std::string& key, const std::string& valueText) { WriteUserSettingText(key, valueText); }

void SetHeadsetResolution(int w, int h) {  // 7b: from OpenXR, once per session; re-applied if the switch is on.
  g_recW = w, g_recH = h;
  // 7s: remembered for the device - the next level's, and the next launch's first one (OpenXR comes up after it).
  if (static_cast<int>(mod::Cfg()->GetFloat("vr.headset_width", 0)) != w || static_cast<int>(mod::Cfg()->GetFloat("vr.headset_height", 0)) != h)
    WriteUserSetting("vr.headset_width", w), WriteUserSetting("vr.headset_height", h);
  if (mod::Cfg()->GetEnum("vr.render_resolution", "game") == "headset") ApplyResolution(true);
  ++g_version;
}

// 8h (user: "fixing the framerate not being 100 fps when selected in the debug menu ... in the headset it's still capped
// at 60"): the widescreen fix writes its whole ini back from memory on every level load (seen at a CreateDevice), so the
// toggle's 100 was put back to 60 before the next launch could read it, and the start-up sync then copied that 60 into
// the game's MAXFPS too. The choice now lives in user.json (vr.fps_limit) and both files are kept at it: at start, every
// few seconds while playing, and at exit (after the fix's last write).
int WantedFps() { return static_cast<int>(mod::Cfg()->GetFloat("vr.fps_limit", 0)); }
// 2026-12-07 (user: jitter when turning the head at 90 Hz, "Keep 90 Hz"; SteamVR's streaming log: ~3 frames a second
// skipped or shown late, "AppSlow"): in the headset the frames are paced by the headset (xrWaitFrame, 90 Hz), and the
// mod's wait for it is at the end of a frame - so the game's own cap sleeps inside the time the headset gives a frame
// (its ticks were held at exactly 10.00 ms with 100). With 90 or more chosen, the game's caps are 120: the headset keeps
// it at 90, and the caps can't take time from a frame. 60 stays 60 (the game made for 60).
int GameFrameCap() {
  const int want = WantedFps();
  return want >= 90 ? std::max(want, 120) : want;
}

void SyncFrameRateCap() {  // 7a: the game's cap follows the chosen one (or the widescreen fix's, with none chosen).
  const int want = GameFrameCap();
  const int was = FpsLimit();
  if (want > 0 && was != want) {
    LOG_I("debug", "frame rate cap: the widescreen fix's ini had %d, put back to %d", was, want);
    FpsLimit(want);
  }
  const int fps = want > 0 ? want : was;
  if (fps > 0) SetGameMaxFps(fps);
  SyncRenderShape();
}

void SyncRenderShape() {
  // 9b (user: "games having a hard time reaching the 90hz refresh rate"; then "Yes, try it" - the squarer picture): the
  // headset shows each eye about 110 x 110 degrees, but a 16:9 picture tall enough for that is 137 degrees wide - ~40% of
  // it never seen, still drawn. vr.square_picture has the game render at 4:3 (the widescreen fix's ResX / ResY:
  // 1920 x 1440, the game's own shape - its menus and HUD fit it exactly): 124 degrees wide, a quarter less to draw.
  // Off puts the desktop's shape back (0 x 0). Kept like the frame rate cap (the fix rewrites its file at level loads).
  const bool square = mod::Cfg()->GetBool("vr.square_picture", true);
  const int rx = square ? 1920 : 0, ry = square ? 1440 : 0;
  if (WsfValue("ResX") != rx) WsfValue("ResX", rx);
  if (WsfValue("ResY") != ry) WsfValue("ResY", ry);
}

std::vector<Row> Rows() {
  std::vector<Row> rows;
  rows.push_back({"SCCT-VR DEBUG", false, false});
  rows.push_back({"God mode", true, g_god});
  rows.push_back({"Enemies ignore me", true, g_invisible});
  rows.push_back({"Grab-drag bodies", true, DragBodies()});
  rows.push_back({"  Stiff limbs when dragged", true, StiffLimbs()});
  rows.push_back({"  Freeze limbs when dragged", true, FreezeLimbs()});
  rows.push_back({"  Hold the grabbed limb's shape", true, HoldGrabbedLimb()});
  for (const Slider& s : kSliders) {
    double v = mod::Cfg()->GetFloat(s.key, s.min);
    {
      std::lock_guard<std::mutex> lock(g_queueMutex);
      auto it = g_sliderShown.find(s.key);
      if (it != g_sliderShown.end()) v = it->second;
    }
    char val[48];
    snprintf(val, sizeof val, s.fmt, v);
    Row r{std::string("  ") + s.label, false, false};
    r.slider = true, r.value = std::string("<  ") + val + "  >";
    rows.push_back(r);
  }
  rows.push_back({"  Reset body sliders to defaults", false, false});
  if (WantedFps() > 0) g_fps = WantedFps();  // 9c: VR SETTINGS can change it too.
  else if (g_fps < 0) g_fps = FpsLimit();
  rows.push_back({g_fps >= 90 ? "90 fps (60 next launch: click)" : "60 fps (90 next launch: click)", true, g_fps >= 90});
  {
    if (g_res < 0) g_res = mod::Cfg()->GetEnum("vr.render_resolution", "game") == "headset";
    const bool headset = g_res > 0;
    char t[96];
    if (headset) snprintf(t, sizeof t, "Resolution: SteamVR's %dx%d (from the next level)", g_recW.load(), g_recH.load());
    else snprintf(t, sizeof t, "Resolution: game's own (click: SteamVR's %dx%d)", g_recW.load(), g_recH.load());
    rows.push_back({t, true, headset});
  }
  rows.push_back({meshcap::Busy()                                    ? "Capturing Sam's model..."
                  : mod::Cfg()->GetBool("diag.sam_shadow", false) ? "Capture Sam's model (after loading a level)"
                                                                   : "Capture Sam's model (click, load a level, click)",
                  false, false});
  // 7m: Sam's own hands (fingers that grip) instead of the mod's gloves, and the axis his fingers bend about.
  rows.push_back({"Sam's own hands (fingers grip)", true, SamHandsOn() == 1});
  rows.push_back({std::string("  Finger bend axis: ") + kAxes[FingerAxis()] + " (click: next)", false, false});
  rows.push_back({std::string("  Thumb bend axis: ") + kAxes[ThumbAxis()] + " (click: next)", false, false});
  rows.push_back({FingerSpace() == 2 ? "  Fingers: own pose (click: on top of the game's animation)" : "  Fingers: on top of the game's animation (click: own pose)", false, false});
  rows.push_back({"  Copy left hand's position onto the right (mirrored)", false, false});
  rows.push_back({"  Copy right hand's position onto the left (mirrored)", false, false});
  rows.push_back({"Pipes: hand grips the way the controller is turned", true, PipeGrip()});
  rows.push_back({"Start level:", false, false});
  for (const char* l : kLevels) rows.push_back({l, false, false});
  return rows;
}

unsigned Version() { return g_version; }
bool DragBodies() {
  static bool loaded = false;  // 6w: the switch as saved last time.
  if (!loaded) loaded = true, g_drag = mod::Cfg()->GetBool("debug.drag_bodies", true);
  return g_drag;
}
bool StiffLimbs() {
  static bool loaded = false;  // 7d: remembered like the drag switch.
  if (!loaded) loaded = true, g_stiff = mod::Cfg()->GetBool("debug.stiff_limbs", true);
  return g_stiff;
}
bool FreezeLimbs() {
  static bool loaded = false;  // 7g: remembered like the drag switch.
  if (!loaded) loaded = true, g_freeze = mod::Cfg()->GetBool("debug.freeze_limbs", false);
  return g_freeze;
}

bool HoldGrabbedLimb() {  // 7j: on unless switched off (remembered).
  static bool loaded = false;
  if (!loaded) loaded = true, g_holdLimb = mod::Cfg()->GetBool("debug.hold_grabbed_limb", true);
  return g_holdLimb;
}

void Click(int index, double across) {
  if (index <= kTitle || index == kLevelHeader) return;
  if (index >= kSliderFirst && index < kSliderFirst + kSliderCount) {  // Left half lowers, right half raises.
    const Slider& s = kSliders[index - kSliderFirst];
    double v = mod::Cfg()->GetFloat(s.key, s.min);
    {
      std::lock_guard<std::mutex> lock(g_queueMutex);
      auto it = g_sliderShown.find(s.key);
      if (it != g_sliderShown.end()) v = it->second;
      v = std::clamp(std::round((v + (across < 0.5 ? -s.step : s.step)) / s.step) * s.step, s.min, s.max);
      g_sliderShown[s.key] = v;
    }
    WriteUserSetting(s.key, v);
    ++g_version;
    return;
  }
  std::lock_guard<std::mutex> lock(g_queueMutex);
  g_queue.push_back(index);
  ++g_pending;
}

void OnGameThread() {
  static DWORD lastCapCheck = GetTickCount();  // 8h: the widescreen fix's level-load rewrite undone (two small files).
  if (GetTickCount() - lastCapCheck > 5000) {
    lastCapCheck = GetTickCount();
    if (WantedFps() > 0) SyncFrameRateCap();
    else SyncRenderShape();  // 9b: the picture shape is kept too.
  }
  if (!g_pending && !g_god) return;  // Called on every ProcessEvent: nothing to do most of the time.
  std::vector<int> todo;
  {
    std::lock_guard<std::mutex> lock(g_queueMutex);
    todo.swap(g_queue);
    g_pending = 0;
  }
  for (int row : todo) Run(row);
  static DWORD last = 0;
  if (g_god && GetTickCount() - last > 500) last = GetTickCount(), ApplyGod();  // Levels reload Sam: keep it on.
  static DWORD lastInv = 0;
  static bool invWas = false;
  if ((g_invisible || invWas) && GetTickCount() - lastInv > 500) lastInv = GetTickCount(), ApplyInvisible(), invWas = g_invisible;
}

bool RunCommand(const std::string& command) { return Console(command); }

}  // namespace scctvr::debugmenu
