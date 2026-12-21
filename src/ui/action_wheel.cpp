#include "ui/action_wheel.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "comfort/comfort.h"
#include "core/mod.h"
#include "core/ue_reflect.h"
#include "core/xr_math.h"
#include "diagnostics/log.h"
#include "input/action_map.h"
#include "input/buttons.h"
#include "input/xr_session.h"
#include "interact/doors.h"
#include "interact/grab_takedown.h"
#include "interact/touch.h"
#include "ui/action_wheel_logic.h"

namespace scctvr::camera {
bool TrackingToWorld(const xrmath::Vec3& xrPos, xrmath::Vec3& world);
bool WorldToTracking(const xrmath::Vec3& world, xrmath::Vec3& xrPos);
bool CallFunction(uintptr_t object, uintptr_t function, void* parms);
}

namespace scctvr::actionwheel {
namespace {

using xrmath::Vec3;
Vec3 Plus(const Vec3& a, const Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }

int g_offLocation = -2;
void Resolve() {
  if (g_offLocation == -2) g_offLocation = ue::OffsetOf("Actor", "Location");
}
Vec3 ActorLocation(uintptr_t a) {
  return {ue::Read<float>(a + g_offLocation), ue::Read<float>(a + g_offLocation + 4), ue::Read<float>(a + g_offLocation + 8)};
}
std::string ClassOf(uintptr_t o) { return o && ue::IsLive(o) ? ue::ObjName(ue::ObjClass(o)) : std::string(); }

// The index of `interaction` in what the game offers now, or -1.
int OfferedIndex(uintptr_t controller, uintptr_t interaction) {
  for (int i = 0, n = touch::InteractionCount(controller); i < n; ++i)
    if (touch::InteractionAt(controller, i) == interaction) return i;
  return -1;
}

// The game's interaction runs: chosen in its list, then its Interaction key tapped (as touch does).
bool Use(uintptr_t controller, uintptr_t interaction, const char* why) {
  const int i = OfferedIndex(controller, interaction);
  if (i < 0) {
    LOG_I("wheel", "%s: %s is no longer offered", why, ue::ObjName(interaction).c_str());
    return false;
  }
  touch::RunInteraction(controller, interaction, i);  // 9h: a tap runs only the game's first; others by holding.
  LOG_I("wheel", "%s: %s (%d of %d)", why, ue::ObjName(interaction).c_str(), i + 1, touch::InteractionCount(controller));
  return true;
}

// The words for a choice: the game's own (GetDescription) - in this game they're empty, so from its class
// (EPickLockInteraction -> PICK LOCK).
std::string LabelFor(uintptr_t o) {
  const std::string t = touch::InteractionText(o);
  if (!t.empty()) return t;
  const std::string c = ClassOf(o);
  if (c.find("PickLock") != std::string::npos) return "PICK LOCK";
  if (c.find("Optic") != std::string::npos) return "OPTIC CABLE";
  if (c.find("Break") != std::string::npos || c.find("Force") != std::string::npos) return "BREAK LOCK";
  if (c.find("Bash") != std::string::npos) return "BASH DOOR";
  if (c.find("Stealth") != std::string::npos) return "OPEN DOOR STEALTH";
  if (c.find("KeyPad") != std::string::npos) return "KEYPAD";
  if (c.find("Slash") != std::string::npos) return "CUT";
  if (c == "EDoorInteraction") return "OPEN DOOR";
  std::string s = c;  // EFooBarInteraction -> FOO BAR
  if (s.size() > 11 && s.compare(s.size() - 11, 11, "Interaction") == 0) s.resize(s.size() - 11);
  if (s.size() > 1 && s[0] == 'E' && std::isupper(static_cast<unsigned char>(s[1]))) s.erase(0, 1);
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (i && std::isupper(static_cast<unsigned char>(s[i])) && !std::isupper(static_cast<unsigned char>(s[i - 1]))) out += ' ';
    out += static_cast<char>(std::toupper(static_cast<unsigned char>(s[i])));
  }
  return out;
}

// --- The game's door menu (9d). Read from the game's own packages (EchelonIngredient.u / Echelon.u):
//   the menu's rows are EDoorInteraction.eDoorActions (Open, OpenSlide, Stealth, Bash, Break, Close, CloseSlide, Pick,
//   Optic) - not eOpenDoorType, which 9c asked about (that is only the opening animation: Normal/Side/Cautious/Kick,
//   hence "no" for every door). The menu itself is built in the game's C++ (its script source is stripped), from the
//   door's own settings: EBaseDoor.eLocked and ESwingingDoor.LockPickRestriction (both an eDoorSide: None, Front, Back,
//   Both), ESwingingDoor.NoOpticCable and NoStealthOpening, EBaseDoor.bBrokenLock. The rows it built sit in
//   EPlayerController.m_arrMenus while the menu is up; the macro reads them to scroll to the right row.
//   The menu is worked as the stealth door does it: Interaction held, the wheel one notch down per row, let go.

// A script property of a class, readable on objects of that class or its children.
struct Prop {
  int off = -1;
  uint32_t mask = 0;  // A bool's bit (UBoolProperty::BitMask, 0x10 after its Offset field); 0 for other kinds.
  uintptr_t owner = 0;
  bool byte = false;
};
Prop FindProp(const char* cls, const char* name) {
  Prop p;
  const uintptr_t prop = ue::FindProperty(cls, name);
  if (!prop) return p;
  p.off = ue::PropertyOffset(prop), p.owner = ue::ObjOuter(prop);
  const std::string kind = ue::ObjName(ue::ObjClass(prop));
  if (kind == "BoolProperty") p.mask = ue::Read<uint32_t>(prop + ue::GetLayout().propOffset + 0x10);
  p.byte = kind == "ByteProperty";
  return p;
}
// -1: not known for this object (the property is missing, or the object isn't of its class).
int ReadProp(uintptr_t obj, const Prop& p) {
  if (!obj || p.off < 0 || !ue::IsLive(obj)) return -1;
  bool isA = false;
  int depth = 0;
  for (uintptr_t c = ue::ObjClass(obj); c && depth < 32 && !isA; c = ue::Read<uintptr_t>(c + 0x28), ++depth) isA = c == p.owner;
  if (!isA) return -1;
  if (p.byte) return ue::Read<uint8_t>(obj + p.off);
  if (p.mask) return (ue::Read<uint32_t>(obj + p.off) & p.mask) ? 1 : 0;
  return ue::Read<int32_t>(obj + p.off);
}

// What a door allows, from its own settings. Sides: 0 none, 1 front, 2 back, 3 both (eDoorSide); -1 unknown.
struct DoorFacts {
  uintptr_t door = 0;
  bool swinging = false;  // 9e: an ESwingingDoor (the only kind with the game's door menu).
  int side = -1;  // The side Sam is on: this interaction's handle's, else the nearer of the door's two openers.
  int locked = -1, broken = -1, noOptic = -1, noStealth = -1, pickSide = -1;
  // 9e (user: "check the HUD for what options are given"): eLocked is a side too - a door locked on the front opens
  // from the back, so the game offers its lock rows only on the locked side. A broken lock is no lock. Unknown: locked.
  bool LockedHere() const {
    if (broken == 1 || locked == 0) return false;
    return locked < 0 || locked == 3 || side < 1 || locked == side;
  }
  bool PickHere() const { return pickSide <= 0 || pickSide == 3 || side < 1 || pickSide == side; }
  bool OpticHere() const { return noOptic != 1; }
  bool StealthHere() const { return noStealth != 1; }
};
DoorFacts FactsOf(uintptr_t controller, uintptr_t interaction) {
  static const Prop myDoor = FindProp("EDoorInteraction", "MyDoor"), myOpener = FindProp("EDoorInteraction", "MyOpener");
  static const Prop front = FindProp("EBaseDoor", "FrontOpener"), back = FindProp("EBaseDoor", "BackOpener");
  static const Prop locked = FindProp("EBaseDoor", "eLocked"), broken = FindProp("EBaseDoor", "bBrokenLock");
  static const Prop noOptic = FindProp("ESwingingDoor", "NoOpticCable"), noStealth = FindProp("ESwingingDoor", "NoStealthOpening");
  static const Prop pickSide = FindProp("ESwingingDoor", "LockPickRestriction");
  DoorFacts f;
  auto object = [](uintptr_t o, const Prop& p) {
    return p.off >= 0 && ReadProp(o, p) != -1 ? ue::Read<uintptr_t>(o + p.off) : uintptr_t{0};
  };
  f.door = object(interaction, myDoor);
  if (!f.door) {  // (Or by the handle: the interaction's Owner is the handle, the handle's the door.)
    static const int offOwner = ue::OffsetOf("Actor", "Owner");
    const uintptr_t knob = offOwner >= 0 ? ue::Read<uintptr_t>(interaction + offOwner) : 0;
    f.door = knob && ue::IsLive(knob) ? ue::Read<uintptr_t>(knob + offOwner) : 0;
  }
  if (!f.door || !ue::IsLive(f.door)) return DoorFacts{};
  {
    int depth = 0;
    for (uintptr_t c = ue::ObjClass(f.door); c && depth < 32 && !f.swinging; c = ue::Read<uintptr_t>(c + 0x28), ++depth)
      f.swinging = ue::ObjName(c) == "ESwingingDoor";
  }
  const uintptr_t opener = object(interaction, myOpener);
  const uintptr_t frontOpener = object(f.door, front), backOpener = object(f.door, back);
  if (opener) f.side = opener == frontOpener ? 1 : opener == backOpener ? 2 : -1;
  // 9e: the logs had the handle's side unknown at every door (-1), so a lock or lock pick for one side only was offered on
  // both. Sam's side is then the opener (the handle on each face) he is nearer to.
  static const int offPawn = ue::OffsetOf("Controller", "Pawn");
  const uintptr_t pawn = offPawn >= 0 && controller ? ue::Read<uintptr_t>(controller + offPawn) : 0;
  Resolve();
  if (f.side < 1 && g_offLocation >= 0 && pawn && ue::IsLive(pawn) && frontOpener && backOpener && ue::IsLive(frontOpener) && ue::IsLive(backOpener)) {
    const Vec3 p = ActorLocation(pawn), a = ActorLocation(frontOpener), b = ActorLocation(backOpener);
    const double da = std::hypot(p.x - a.x, p.y - a.y), db = std::hypot(p.x - b.x, p.y - b.y);
    if (std::fabs(da - db) > 1.0) f.side = da < db ? 1 : 2;
  }
  f.locked = ReadProp(f.door, locked), f.broken = ReadProp(f.door, broken);
  f.noOptic = ReadProp(f.door, noOptic), f.noStealth = ReadProp(f.door, noStealth), f.pickSide = ReadProp(f.door, pickSide);
  static uintptr_t told = 0;
  static int toldSide = -2;
  if (told != f.door || toldSide != f.side) {
    told = f.door, toldSide = f.side;
    LOG_I("wheel", "door %s (%s): Sam's side %d, eLocked %d (locked here: %s), bBrokenLock %d, NoOpticCable %d, NoStealthOpening %d, LockPickRestriction %d",
          ue::ObjName(f.door).c_str(), ClassOf(f.door).c_str(), f.side, f.locked, f.LockedHere() ? "yes" : "no", f.broken, f.noOptic, f.noStealth,
          f.pickSide);
  }
  return f;
}

// The door stands open (away from its closed angle), as the door module judges it.
bool DoorOpen(uintptr_t door) {
  static const int offRot = ue::OffsetOf("Actor", "Rotation"), offClosed = ue::OffsetOf("EBaseDoor", "ClosedRotation");
  return door && offRot >= 0 && offClosed >= 0 && ue::IsLive(door) &&
         doors::IsOpenYaw(ue::Read<int32_t>(door + offRot + 4), ue::Read<int32_t>(door + offClosed + 4));
}

// The rows of the menu the game has built (eDoorActions, in menu order), or empty when that list isn't one.
std::vector<int> GameMenuList(uintptr_t controller) {
  static const int off = ue::OffsetOf("EPlayerController", "m_arrMenus");
  std::vector<int> rows;
  if (off < 0 || !controller) return rows;
  const uintptr_t data = ue::Read<uintptr_t>(controller + off);
  const int32_t num = ue::Read<int32_t>(controller + off + 4);
  std::string list;
  bool sane = data && num >= 1 && num <= 9;
  for (int i = 0; sane && i < num; ++i) {
    const int32_t v = ue::Read<int32_t>(data + 4u * static_cast<uintptr_t>(i), -1);
    // 9e: the logs only ever showed one big number here - a pointer, not a row. If it is one of the game's objects, its
    // name and class are logged, to learn what the list really holds.
    const uintptr_t asObj = static_cast<uintptr_t>(static_cast<uint32_t>(v));
    if (v > 0x10000 && ue::IsLive(asObj)) list += (i ? "," : "") + ue::ObjName(asObj) + " (" + ClassOf(asObj) + ")";
    else list += (i ? "," : "") + std::to_string(v);
    sane = v >= kActOpen && v <= kActOptic && std::find(rows.begin(), rows.end(), v) == rows.end();
    rows.push_back(v);
  }
  static std::string last = "?";
  const std::string now = std::to_string(num) + ":" + list;
  if (now != last) {
    last = now;
    LOG_I("wheel", "game menu list (EPlayerController.m_arrMenus): %d entries [%s]%s", num, list.c_str(), sane ? "" : " - not door rows, not used");
  }
  if (!sane) rows.clear();
  return rows;
}

const char* ActionLabel(int action) {
  switch (action) {
    case kActOpen: case kActOpenSlide: return "OPEN DOOR";
    case kActStealth: return "OPEN DOOR STEALTH";
    case kActBash: return "BASH DOOR";
    case kActBreak: return "BREAK LOCK";
    case kActClose: case kActCloseSlide: return "CLOSE DOOR";
    case kActPick: return "PICK LOCK";
    case kActOptic: return "OPTIC CABLE";
    default: return "DOOR";
  }
}

void SendKey(WORD vk, bool down) {
  INPUT in{};
  in.type = INPUT_KEYBOARD;
  in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
  in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
  SendInput(1, &in, sizeof(in));
}
void SendWheel(int notches) {
  INPUT in{};
  in.type = INPUT_MOUSE;
  in.mi.dwFlags = MOUSEEVENTF_WHEEL;
  in.mi.mouseData = static_cast<DWORD>(notches * WHEEL_DELTA);
  SendInput(1, &in, sizeof(in));
}

// --- The wheel.
// 9c (user: the circle "appeared on the door everytime I pressed the grip button, make it so it only appears if you hold
// the grip down for longer than 2 seconds"): kArming - the grip held at the door, the wheel not up yet; let go sooner and
// it's the game's own action, as a plain grip always was.
enum class Phase { kClosed, kArming, kOpen, kMacro, kSpent };
struct Wheel {
  Phase phase = Phase::kClosed;
  int hand = -1;
  bool doorMenu = false;     // Its lenses are the game's door menu rows (chosen through that menu).
  bool stealthMenu = false;  // 9c: an unlocked door's: OPEN DOOR STEALTH / BASH DOOR (the door module runs them).
  uintptr_t door = 0, quick = 0;  // The door (stealth menu); the interaction a quick grip uses (arming).
  int menuRow = 0, notchesSent = 0;
  int action = -1;           // 9d: the chosen door action (eDoorActions), its row checked in the game's built menu once.
  bool rowChecked = false;
  DWORD since = 0, missingSince = 0;
  std::vector<uintptr_t> items;  // What has to stay offered (the door's interaction, or each choice).
  std::vector<int> actions, rows;  // 9d: door lenses: each one's eDoorActions value and expected menu row.
  xr::WheelView view;
} g_wheel;
void LogProps(uintptr_t obj);  // (The tarp's recon, below: every property of an object, once.)
DWORD HoldMs() { return static_cast<DWORD>(std::max(0.0, double(mod::Cfg()->GetFloat("input.door_wheel_hold_ms", 1000)))); }

// The wheel at the hand, facing the head (upright).
bool PlaceWheel() {
  const xr::HeadPose& g = xr::Hand(g_wheel.hand).grip;
  const xr::HeadPose& head = xr::Head();
  if (!g.valid || !head.valid) return false;
  g_wheel.view.centre = g.position;
  const Vec3 z = xrmath::Normalize(xrmath::Sub(head.position, g.position));
  Vec3 x = xrmath::Cross({0, 1, 0}, z);
  x = xrmath::Length(x) < 0.1 ? Vec3{1, 0, 0} : xrmath::Normalize(x);
  g_wheel.view.orientation = xrmath::QuatFromBasis(x, xrmath::Cross(z, x), z);
  g_wheel.view.size = mod::Cfg()->GetFloat("input.door_wheel_size_m", 0.32f);
  g_wheel.view.cursor = g.position;
  g_wheel.phase = Phase::kOpen, g_wheel.missingSince = 0;
  return true;
}

void AddLens(const std::string& label, int icon, std::string& names) {
  g_wheel.view.icons.push_back(icon);
  g_wheel.view.labels.push_back(label);
  g_wheel.view.key += label + "|" + std::to_string(icon) + ";";
  names += (names.empty() ? "" : ", ") + label;
}

// The lenses from what the game lists now (several interactions offered at once).
bool BuildFromList(uintptr_t controller) {
  const int n = touch::InteractionCount(controller);
  if (n < 2 || n > 8) return false;
  std::string names;
  for (int i = 0; i < n; ++i) {
    const uintptr_t o = touch::InteractionAt(controller, i);
    const std::string label = LabelFor(o);
    g_wheel.items.push_back(o);
    AddLens(label, wheel::IconFor(label, ClassOf(o)), names);
  }
  if (!PlaceWheel()) return false;
  LOG_I("wheel", "door wheel opened at the %s hand: %s", g_wheel.hand == input::kLeft ? "left" : "right", names.c_str());
  return true;
}

// A door lens: its action and the row the game's menu should have it on.
void AddDoorLens(int action, int row, std::string& names) {
  AddLens(ActionLabel(action), action == kActStealth ? wheel::kOpenStealth : wheel::IconFor(ActionLabel(action), ""), names);
  g_wheel.actions.push_back(action), g_wheel.rows.push_back(row);
}

// 9d: the menu rows as the game would build them for this door, from its own settings (in its menu order: the user's
// picture of a locked door's menu - PICK LOCK, BREAK LOCK, OPTIC CABLE; an unlocked door's opens, then OPEN DOOR STEALTH
// one notch down and BASH DOOR below it, then OPTIC CABLE). Rows the door rules out (NoOpticCable, NoStealthOpening, a
// lock pickable only from the other side) are left out, so a door that only has the optic cable shows only that. When
// the game's built menu is readable it decides instead.
std::vector<int> DoorActionsFor(uintptr_t controller, const DoorFacts& f, bool locked, std::vector<int>& rows) {
  std::vector<int> actions;
  rows.clear();
  if (locked) {
    if (f.PickHere()) actions.push_back(kActPick);
    actions.push_back(kActBreak);
  } else {
    actions.push_back(kActOpen);
    if (f.StealthHere()) actions.push_back(kActStealth);
    actions.push_back(kActBash);
  }
  // 9e (user: "check the HUD for what options are given and give circles appropriate to the available options"): the
  // game's menu has OPTIC CABLE at any door that doesn't rule it out (NoOpticCable), locked or not - so the circle does.
  if (f.OpticHere()) actions.push_back(kActOptic);
  for (size_t i = 0; i < actions.size(); ++i) rows.push_back(static_cast<int>(i));
  const std::vector<int> game = GameMenuList(controller);
  if (!game.empty()) {  // The game's own list: exactly its rows.
    actions = game, rows.clear();
    for (size_t i = 0; i < actions.size(); ++i) rows.push_back(static_cast<int>(i));
  }
  if (!locked) {  // The door opens with the plain grip: the wheel holds the rest.
    for (size_t i = actions.size(); i-- > 0;)
      if (actions[i] == kActOpen || actions[i] == kActOpenSlide || actions[i] == kActClose || actions[i] == kActCloseSlide)
        actions.erase(actions.begin() + static_cast<long>(i)), rows.erase(rows.begin() + static_cast<long>(i));
  }
  return actions;
}

// The lenses from the game's menu for this (locked) door.
bool BuildFromDoor(uintptr_t controller, uintptr_t interaction) {
  const DoorFacts f = FactsOf(controller, interaction);
  std::vector<int> rows;
  const std::vector<int> actions = DoorActionsFor(controller, f, true, rows);
  std::string names;
  for (size_t i = 0; i < actions.size(); ++i) AddDoorLens(actions[i], rows[i], names);
  // 9d (user: "if a door only had lockpick it would only show lock pick"): one row is a wheel of one.
  if (actions.empty() || actions.size() > 8) {
    LOG_I("wheel", "door menu here has %zu row(s): no wheel, the game's own action", actions.size());
    return false;
  }
  g_wheel.items = {interaction}, g_wheel.doorMenu = true;
  if (!PlaceWheel()) return false;
  LOG_I("wheel", "door wheel opened at the %s hand over the game's door menu: %s", g_wheel.hand == input::kLeft ? "left" : "right", names.c_str());
  return true;
}

// 9c (user: "On this context sensitive circle add an option for Open Door Stealth"): an unlocked door held 2 s - its
// stealth opening and its bash (run by the door module: the stealth one is then pushed open by the hand on its handle)
// and, 9d, its optic cable - each only when the door has it.
bool BuildStealth(uintptr_t controller, uintptr_t door, uintptr_t interaction) {
  DoorFacts f = FactsOf(controller, interaction);
  if (!f.door) f.door = door;
  std::vector<int> rows;
  const std::vector<int> actions = DoorActionsFor(controller, f, false, rows);
  std::string names;
  for (size_t i = 0; i < actions.size(); ++i) AddDoorLens(actions[i], rows[i], names);
  if (actions.empty()) return false;
  g_wheel.items = {interaction}, g_wheel.stealthMenu = true, g_wheel.door = door;
  if (!PlaceWheel()) return false;
  LOG_I("wheel", "door wheel opened at the %s hand at an unlocked door: %s", g_wheel.hand == input::kLeft ? "left" : "right", names.c_str());
  return true;
}

// The hand's offset on the wheel's face (metres, x right, y up), and its dot (kept on the wheel).
void HandOnWheel(double& x, double& y, Vec3& onFace) {
  x = y = 0, onFace = g_wheel.view.centre;
  const xr::HeadPose& g = xr::Hand(g_wheel.hand).grip;
  if (!g.valid) return;
  const Vec3 d = xrmath::Sub(g.position, g_wheel.view.centre);
  const Vec3 ax = xrmath::Rotate(g_wheel.view.orientation, {1, 0, 0}), ay = xrmath::Rotate(g_wheel.view.orientation, {0, 1, 0});
  x = xrmath::Dot(d, ax), y = xrmath::Dot(d, ay);
  const double r = g_wheel.view.size / 2 * 0.8, len = std::hypot(x, y), k = len > r ? r / len : 1.0;
  onFace = Plus(g_wheel.view.centre, Plus(xrmath::Scale(ax, x * k), xrmath::Scale(ay, y * k)));
}

void WheelTick(uintptr_t controller, const bool grips[2]) {
  const int hand = g_wheel.hand;
  const DWORD now = GetTickCount();
  switch (g_wheel.phase) {
    case Phase::kClosed:
      return;
    case Phase::kSpent:  // Done: the grip stays the wheel's until it's let go of (no second press from it).
      if (!grips[hand]) g_wheel = Wheel{};
      return;
    case Phase::kArming: {  // Held long enough: the wheel; let go sooner: the game's own action (a plain grip).
      const uintptr_t quick = g_wheel.quick ? g_wheel.quick : touch::InteractionAt(controller, 0);
      // 9d (user: "when I pressed grip on a locked door it pulled up the lockpick icon, change that so it doesn't do that
      // anymore"): at a locked door a quick grip does nothing - its choices are on the wheel (held input.door_wheel_hold_ms).
      const DoorFacts f = quick && ClassOf(quick).find("DoorInteraction") != std::string::npos ? FactsOf(controller, quick) : DoorFacts{};
      const bool lockedDoor = f.door && f.LockedHere();
      // 9d (user: "when opening doors it slides the player into place"): an unlocked door is swung by the mod (Sam stays
      // put) - the game's own opening walks him to the handle first.
      const bool swing = f.door && !f.LockedHere() && mod::Cfg()->GetBool("input.door_quick_swing", true);
      if (!grips[hand] && swing && doors::SwingDoor(controller, f.door)) {
        LOG_I("wheel", "door, quick grip: swung by the mod (no walk to the handle)");
        g_wheel = Wheel{};
        return;
      }
      if (!grips[hand]) {
        if (quick && !lockedDoor) Use(controller, quick, "door (a quick grip: the game's own action)");
        else if (lockedDoor) LOG_I("wheel", "locked door, quick grip: nothing (hold for the wheel)");
        g_wheel = Wheel{};
        return;
      }
      if (now - g_wheel.since < HoldMs()) return;
      // 9e (user: "check the HUD for what options are given"): an open door's menu in the game is only its closing -
      // nothing to choose, so no circle; letting go closes it as a quick grip does.
      if (f.door && touch::InteractionCount(controller) < 2 && DoorOpen(f.door)) {
        static uintptr_t toldOpen = 0;
        if (toldOpen != f.door) toldOpen = f.door, LOG_I("wheel", "%s is open: no door wheel (the game only offers closing it)", ue::ObjName(f.door).c_str());
        return;
      }
      const int n = touch::InteractionCount(controller);
      bool ok = false;
      if (n >= 2) ok = BuildFromList(controller);
      else if (quick && f.door && !f.LockedHere()) ok = BuildStealth(controller, f.door, quick);  // 9d: an unlocked door's rows.
      else if (quick) ok = BuildFromDoor(controller, quick);
      if (!ok) {
        if (quick && !lockedDoor) Use(controller, quick, "door (no wheel: the game's own action)");
        g_wheel.phase = Phase::kSpent;
        return;
      }
      xr::Pulse(hand, 0.35f, 0.05f);
      xr::SetWheel(g_wheel.view);
      return;
    }
    case Phase::kMacro: {  // The game's door menu: Interaction held, down to the row, let go (as the stealth door does).
      const DWORD t = now - g_wheel.since;
      if (!g_wheel.rowChecked && t >= 250u) {  // The menu is up: the row the game gave the action, if it can be read.
        g_wheel.rowChecked = true;
        const int row = g_wheel.action >= 0 ? GameMenuRow(controller, g_wheel.action) : -1;
        if (row >= 0 && row != g_wheel.menuRow) {
          LOG_I("wheel", "door menu: %s is row %d in the game's menu (expected %d)", ActionLabel(g_wheel.action), row + 1, g_wheel.menuRow + 1);
          g_wheel.menuRow = row;
        }
      }
      if (!g_wheel.rowChecked) return;
      if (g_wheel.notchesSent < g_wheel.menuRow && t >= 250u + 150u * static_cast<DWORD>(g_wheel.notchesSent)) SendWheel(-1), ++g_wheel.notchesSent;
      if (g_wheel.notchesSent >= g_wheel.menuRow && t >= 400u + 150u * static_cast<DWORD>(g_wheel.menuRow)) {
        SendKey(VK_SPACE, false);
        LOG_I("wheel", "door menu: row %d chosen (%s)", g_wheel.menuRow + 1, g_wheel.action >= 0 ? ActionLabel(g_wheel.action) : "?");
        if (grips[hand]) g_wheel.phase = Phase::kSpent;
        else g_wheel = Wheel{};
      }
      return;
    }
    case Phase::kOpen:
      break;
  }
  bool any = false;
  for (uintptr_t it : g_wheel.items) any |= OfferedIndex(controller, it) >= 0;
  if (any) g_wheel.missingSince = 0;
  else if (!g_wheel.missingSince) g_wheel.missingSince = now;
  if (g_wheel.missingSince && now - g_wheel.missingSince > 600) {
    LOG_I("wheel", "door wheel put away: the door is no longer offered");
    g_wheel.phase = Phase::kSpent;
    return;
  }
  double x = 0, y = 0;
  Vec3 onFace;
  HandOnWheel(x, y, onFace);
  const int n = static_cast<int>(g_wheel.view.icons.size());
  const int pick = wheel::Pick(x, y, n, mod::Cfg()->GetFloat("input.door_wheel_deadzone_m", 0.045f));
  if (pick != g_wheel.view.highlight) {
    g_wheel.view.highlight = pick;
    if (pick >= 0) xr::Pulse(hand, 0.2f, 0.02f);
  }
  g_wheel.view.cursor = onFace;
  if (!grips[hand]) {  // Let go: the lit lens is chosen; in the middle, nothing.
    if (pick < 0) {
      LOG_I("wheel", "door wheel let go in the middle: nothing chosen");
      g_wheel = Wheel{};
      return;
    }
    xr::Pulse(hand, 0.6f, 0.06f);
    const int action = pick < static_cast<int>(g_wheel.actions.size()) ? g_wheel.actions[pick] : -1;
    const int row = pick < static_cast<int>(g_wheel.rows.size()) ? g_wheel.rows[pick] : pick;
    if (g_wheel.stealthMenu && (action == kActStealth || action == kActBash)) {  // The door module runs these two.
      LOG_I("wheel", "door wheel: %s chosen (menu row %d)", g_wheel.view.labels[pick].c_str(), row + 1);
      doors::BeginMenuOption(controller, hand, g_wheel.door, action == kActBash, row);
      g_wheel = Wheel{};
      return;
    }
    if (g_wheel.doorMenu || g_wheel.stealthMenu) {
      g_wheel.menuRow = row, g_wheel.action = action, g_wheel.rowChecked = false;
      g_wheel.notchesSent = 0, g_wheel.since = now, g_wheel.phase = Phase::kMacro;
      SendKey(VK_SPACE, true);  // Hold Interaction: the game's door menu opens.
      return;
    }
    Use(controller, g_wheel.items[pick], "door wheel");
    g_wheel = Wheel{};
    return;
  }
  xr::SetWheel(g_wheel.view);
}

// --- The tarp cut.
struct TarpCut {
  uintptr_t interaction = 0;
  bool armed = false;
  Vec3 top{}, bottom{}, n{}, right{}, up{0, 1, 0};  // Tracking space, fixed when shown (no jitter from Sam's moves).
  double yaw = 0;
  Vec3 armedAtW{};
  DWORD lastSeen = 0, doneAt = 0;
  wheel::Cut cut;
  int buzzStep = 0;
  // 9c (user: "When activating the interactable pull the player in like it would when completing it"): Sam slides up to
  // the tarp first (world, his Location), then the circle is shown on it.
  bool pulling = false, placeNext = false, gameStarted = false;
  DWORD pullAt = 0;
  uintptr_t pawn = 0;
  Vec3 pawnFrom{}, pawnTo{};
} g_tarp;
bool g_tarpOffered = false;
uintptr_t g_toldTarp = 0;

bool IsTarp(uintptr_t o) {
  const std::string cls = ClassOf(o);
  return cls.find("Slash") != std::string::npos || (cls.find("Door") == std::string::npos && wheel::IconFor(touch::InteractionText(o), cls) == wheel::kKnife);
}
uintptr_t OfferedTarp(uintptr_t controller) {
  for (int i = 0, n = touch::InteractionCount(controller); i < n; ++i) {
    const uintptr_t o = touch::InteractionAt(controller, i);
    if (!o || !IsTarp(o)) continue;
    if (o != g_toldTarp) g_toldTarp = o, LOG_I("wheel", "tarp cut offered: %s (%s)", ue::ObjName(o).c_str(), ClassOf(o).c_str());
    return o;
  }
  return 0;
}

// The circle on the tarp: on the line from the head to the cut's spot, a few cm short of it, at head height; placed once
// in tracking space.
bool Place(uintptr_t interaction) {
  const xr::HeadPose& head = xr::Head();
  Vec3 t, headW;
  if (!head.valid || !camera::WorldToTracking(ActorLocation(interaction), t) || !camera::TrackingToWorld(head.position, headW)) return false;
  auto cfg = mod::Cfg();
  double dx = t.x - head.position.x, dz = t.z - head.position.z;
  const double dist = std::hypot(dx, dz);
  if (dist < 0.05) {  // On top of it: straight ahead instead.
    const Vec3 f = xrmath::Rotate(head.orientation, {0, 0, -1});
    dx = f.x, dz = f.z;
  }
  const double len = std::max(1e-3, std::hypot(dx, dz));
  dx /= len, dz /= len;
  const double along = std::clamp(dist - cfg->GetFloat("input.knife_cut_inset_m", 0.03f), double(cfg->GetFloat("input.knife_cut_near_m", 0.3f)),
                                  double(cfg->GetFloat("input.knife_cut_far_m", 1.0f)));
  g_tarp.top = {head.position.x + dx * along, head.position.y + cfg->GetFloat("input.knife_cut_above_head_m", 0.0f), head.position.z + dz * along};
  g_tarp.bottom = {g_tarp.top.x, g_tarp.top.y - cfg->GetFloat("input.knife_cut_length_m", 0.55f), g_tarp.top.z};
  g_tarp.n = {-dx, 0, -dz};
  g_tarp.up = {0, 1, 0};
  g_tarp.right = xrmath::Normalize(xrmath::Cross(g_tarp.up, g_tarp.n));
  g_tarp.yaw = std::atan2(g_tarp.n.x, g_tarp.n.z);
  g_tarp.armedAtW = headW;
  g_tarp.interaction = interaction, g_tarp.armed = true, g_tarp.lastSeen = GetTickCount();
  g_tarp.cut = {}, g_tarp.buzzStep = 0;
  LOG_I("wheel", "tarp cut circle shown %.0f cm ahead at head height (the cut's spot %.0f cm away)", along * 100, dist * 100);
  return true;
}

// 9c recon (for opening the tarp the instant the cut is done): every property of the slash interaction and what its object
// ones point at, logged once per interaction.
void LogProps(uintptr_t obj) {
  static uintptr_t told = 0;
  if (!obj || obj == told || !ue::IsLive(obj)) return;
  told = obj;
  std::string out;
  for (uintptr_t cls = ue::ObjClass(obj); cls; cls = 0) {  // Its own class's properties.
    for (int i = 0, n = ue::ObjectCount(); i < n; ++i) {
      const uintptr_t p = ue::ObjectAt(i);
      if (!p || ue::ObjOuter(p) != cls) continue;
      const std::string pc = ue::ObjName(ue::ObjClass(p));
      if (pc.find("Property") == std::string::npos) continue;
      const int off = ue::PropertyOffset(p);
      if (off < 0) continue;
      std::string v;
      if (pc == "ObjectProperty") {
        const uintptr_t o = ue::Read<uintptr_t>(obj + off);
        v = o && ue::IsLive(o) ? ue::ObjName(o) + " (" + ue::ObjName(ue::ObjClass(o)) + ")" : "none";
      } else if (pc == "FloatProperty") {
        v = std::to_string(ue::Read<float>(obj + off));
      } else {
        v = std::to_string(ue::Read<int32_t>(obj + off));
      }
      out += " " + ue::ObjName(p) + "=" + v + ";";
    }
  }
  LOG_I("wheel", "tarp recon: %s (%s):%s", ue::ObjName(obj).c_str(), ClassOf(obj).c_str(), out.c_str());
}

// Sam slid up to the tarp (Actor.SetLocation, his height kept), so the circle sits on it within arm's reach.
bool StartPull(uintptr_t controller, uintptr_t interaction) {
  static const int offPawn = ue::OffsetOf("Controller", "Pawn");
  static const uintptr_t setLocation = ue::FindObject("SetLocation", "Function", "Actor");
  const uintptr_t pawn = offPawn >= 0 ? ue::Read<uintptr_t>(controller + offPawn) : 0;
  Vec3 headW;
  if (!pawn || !setLocation || !xr::Head().valid || !camera::TrackingToWorld(xr::Head().position, headW)) return false;
  const Vec3 spot = ActorLocation(interaction), p = ActorLocation(pawn);
  double dx = spot.x - headW.x, dy = spot.y - headW.y;
  const double dist = std::hypot(dx, dy);
  if (dist < 1) return false;
  dx /= dist, dy /= dist;
  const double stand = mod::Cfg()->GetFloat("input.knife_cut_stand_m", 0.3f) * 100.0;
  const double move = dist - stand;  // Along the line to the tarp (never backwards past where he is).
  if (move < 3) return false;  // Already that close.
  g_tarp.pawn = pawn, g_tarp.pawnFrom = p, g_tarp.pawnTo = {p.x + dx * move, p.y + dy * move, p.z};
  g_tarp.pulling = true, g_tarp.pullAt = GetTickCount();
  g_tarp.interaction = interaction, g_tarp.lastSeen = GetTickCount();
  LOG_I("wheel", "tarp: Sam pulled in %.0f cm to the tarp", move);
  return true;
}

void PullTick() {
  static const uintptr_t setLocation = ue::FindObject("SetLocation", "Function", "Actor");
  const double ms = std::max(50.0, double(mod::Cfg()->GetFloat("input.knife_cut_pull_ms", 250)));
  const double s = std::min(1.0, (GetTickCount() - g_tarp.pullAt) / ms), e = s * s * (3 - 2 * s);
  if (!ue::IsLive(g_tarp.pawn)) return void(g_tarp.pulling = false);
  // (This game's SetLocation has a bNoCheck after the location - left 0: he's not pushed into the tarp - and its return
  // value after that; the whole buffer is big enough for both.)
  alignas(8) uint8_t parms[64] = {};
  const float loc[3] = {float(g_tarp.pawnFrom.x + (g_tarp.pawnTo.x - g_tarp.pawnFrom.x) * e), float(g_tarp.pawnFrom.y + (g_tarp.pawnTo.y - g_tarp.pawnFrom.y) * e),
                        float(g_tarp.pawnFrom.z)};
  memcpy(parms, loc, sizeof loc);
  camera::CallFunction(g_tarp.pawn, setLocation, parms);
  if (s >= 1) g_tarp.pulling = false;
}

// 9d (user's clip: "a massive pause from when the knife cut is done to when the player can actually move"; the log: Sam
// stayed in the game's cut, s_CutSB, 5.2 s): the game's cut is its animation, whose notifies do the work
// (EPlayerController.s_CutSB.NotifyAction / NotifyKnife, Echelon.u). Once Sam is in it, its NotifyAction is sent straight
// away (input.knife_cut_notify_ms) unless the game already sent it, and input.knife_cut_release_ms later Sam goes back to
// walking (GotoState) - no waiting for the rest of the animation. The game's own notifies are logged as they come.
void StartHaste(uintptr_t controller);

struct Haste {
  bool on = false;
  DWORD since = 0, cutAt = 0, tornAt = 0;
  bool sentOurs = false;
  std::string lastState;
} g_haste;
bool g_watchEvents = false;  // The game's cut notifies are watched (camera_hook's ProcessEvent).

struct CutFns {
  bool tried = false;
  uintptr_t notifyAction = 0, notifyKnife = 0, gotoState = 0;
  int32_t walking = -1;
} g_cutFns;
void ResolveCutFns() {
  if (g_cutFns.tried) return;
  g_cutFns.tried = true;
  g_cutFns.notifyAction = ue::FindObject("NotifyAction", "Function", "s_CutSB");
  g_cutFns.notifyKnife = ue::FindObject("NotifyKnife", "Function", "s_CutSB");
  g_cutFns.gotoState = ue::FindObject("GotoState", "Function", "Object");
  for (int i = 0, n = ue::NameCount(); i < n && g_cutFns.walking < 0; ++i)
    if (ue::NameOf(i) == "s_PlayerWalking") g_cutFns.walking = i;
  LOG_I("wheel", "tarp cut: s_CutSB.NotifyAction %s, NotifyKnife %s, GotoState %s, s_PlayerWalking name %d", g_cutFns.notifyAction ? "ok" : "MISSING",
        g_cutFns.notifyKnife ? "ok" : "MISSING", g_cutFns.gotoState ? "ok" : "MISSING", g_cutFns.walking);
}

void EndHaste(const char* why) {
  if (!g_haste.on) return;
  LOG_I("wheel", "tarp cut: the game's own cut took %lu ms (%s)", GetTickCount() - g_haste.since, why);
  g_haste = Haste{};
  g_watchEvents = false;
}

void StartHaste(uintptr_t controller) {
  ResolveCutFns();
  g_haste = Haste{};
  g_haste.on = true, g_haste.since = GetTickCount(), g_haste.lastState = comfort::LiveState(controller);
  g_watchEvents = true;
}

void HasteTick(uintptr_t controller) {
  if (!g_haste.on) return;
  auto cfg = mod::Cfg();
  const std::string& st = comfort::LiveState(controller);
  if (st != g_haste.lastState) LOG_I("wheel", "tarp cut: Sam %s -> %s", g_haste.lastState.c_str(), st.c_str()), g_haste.lastState = st;
  const DWORD now = GetTickCount(), t = now - g_haste.since;
  if (t > 300 && st == "s_PlayerWalking") return EndHaste("Sam walking again");
  if (t > 8000) return EndHaste("time's up");
  if (st != "s_CutSB" || !cfg->GetBool("input.knife_cut_quick_end", true)) return;
  if (!g_haste.cutAt) g_haste.cutAt = now;
  if (!g_haste.tornAt && now - g_haste.cutAt >= static_cast<DWORD>(cfg->GetFloat("input.knife_cut_notify_ms", 250)) && g_cutFns.notifyAction) {
    alignas(8) uint8_t parms[64] = {};
    g_haste.sentOurs = true;
    g_haste.tornAt = now;  // (Before the call: the watch sees it go by.)
    camera::CallFunction(controller, g_cutFns.notifyAction, parms);
    LOG_I("wheel", "tarp cut: the cut's NotifyAction sent %lu ms into it (the tarp opens now)", now - g_haste.cutAt);
  }
  if (g_haste.tornAt && now - g_haste.tornAt >= static_cast<DWORD>(cfg->GetFloat("input.knife_cut_release_ms", 150)) && g_cutFns.gotoState &&
      g_cutFns.walking >= 0) {
    struct {
      int32_t newState, label;
      uint8_t rest[56];
    } p{g_cutFns.walking, 0, {}};
    camera::CallFunction(controller, g_cutFns.gotoState, &p);
    EndHaste("Sam let go to walk");
  }
}

void TarpTick(uintptr_t controller, bool interactPressed) {
  HasteTick(controller);

  auto cfg = mod::Cfg();
  const uintptr_t offered = cfg->GetBool("input.knife_cut", true) ? OfferedTarp(controller) : 0;
  g_tarpOffered = offered != 0;
  const DWORD now = GetTickCount();
  if (offered && offered == g_tarp.interaction) g_tarp.lastSeen = now;
  if (g_tarp.doneAt) {  // Cut: nothing shown while the game plays it.
    if (now - g_tarp.doneAt > 1500) g_tarp = {};
    return;
  }
  if (interactPressed && offered && !g_tarp.armed && !g_tarp.pulling) ArmTarp(controller, offered);  // The interact button too.
  if (g_tarp.pulling) {  // Sam sliding up to the tarp; the circle once he's there (the next tick, with the view moved).
    PullTick();
    if (!g_tarp.pulling) g_tarp.placeNext = true;
    return;
  }
  if (g_tarp.placeNext) g_tarp.placeNext = false, Place(g_tarp.interaction);
  if (!g_tarp.armed) return;
  if (now - g_tarp.lastSeen > 800) {
    LOG_I("wheel", "tarp cut circle put away: the cut is no longer offered");
    g_tarp = {};
    return;
  }
  Vec3 headW;
  if (xr::Head().valid && camera::TrackingToWorld(xr::Head().position, headW) &&
      std::hypot(headW.x - g_tarp.armedAtW.x, headW.y - g_tarp.armedAtW.y) > 120 && g_tarp.cut.state == wheel::CutState::kWaiting) {
    LOG_I("wheel", "tarp cut circle put away: Sam moved off");
    g_tarp = {};
    return;
  }
  const xr::HeadPose& g = xr::Hand(input::kRight).grip;
  wheel::CutRules rules;
  rules.length = xrmath::Length(xrmath::Sub(g_tarp.top, g_tarp.bottom));
  if (g.valid) {
    const Vec3 tip = Plus(g.position, xrmath::Rotate(g.orientation, {0, 0, -cfg->GetFloat("input.knife_tip_m", 0.2f)}));
    const Vec3 d = xrmath::Sub(tip, g_tarp.top);
    wheel::CutStep(g_tarp.cut, xrmath::Dot(d, g_tarp.right), xrmath::Dot(d, g_tarp.up), xrmath::Dot(d, g_tarp.n), takedown::KnifeDrawn(), rules);
  }
  const wheel::Cut& c = g_tarp.cut;
  if (c.plunged) xr::Pulse(input::kRight, 0.8f, 0.08f), LOG_I("wheel", "knife plunged into the tarp's circle");
  if (c.slipped) xr::Pulse(input::kRight, 0.5f, 0.12f), g_tarp.buzzStep = 0, LOG_I("wheel", "knife came off the cut line: start again at the circle");
  if (c.state == wheel::CutState::kCutting && static_cast<int>(c.progress * 10) > g_tarp.buzzStep)
    g_tarp.buzzStep = static_cast<int>(c.progress * 10), xr::Pulse(input::kRight, 0.3f, 0.025f);  // The blade tearing through.
  // 9c (user: "that pause after the cut from the player was completed to when the tarp actually cut? Get rid of that dead
  // air"; the log: the tarp has no tearing of its own to call - its Trigger did nothing, 400 ms were waited, then Sam's
  // 2.5 s s_CutSB): the game's own cut is started while the knife is still on its way down (input.knife_cut_start_at of
  // the line), so its tear lands about when the stroke ends.
  if (!g_tarp.gameStarted && (c.state == wheel::CutState::kDone ||
                              (c.state == wheel::CutState::kCutting && c.progress >= cfg->GetFloat("input.knife_cut_start_at", 0.3f)))) {
    g_tarp.gameStarted = Use(controller, g_tarp.interaction, "tarp cut by knife");
    if (g_tarp.gameStarted) StartHaste(controller);  // (Watched: Sam's states through it.)
  }
  if (c.state == wheel::CutState::kDone) {
    xr::Pulse(input::kRight, 1.0f, 0.15f);
    g_tarp.doneAt = now;
    return;
  }
  xr::SetCutGuide({g_tarp.top, g_tarp.bottom, g_tarp.yaw, c.progress, c.state == wheel::CutState::kCutting});
}

}  // namespace

bool OpenAtDoor(uintptr_t controller, int hand, uintptr_t chosen) {
  if (!mod::Cfg()->GetBool("input.door_wheel", true) || g_wheel.phase != Phase::kClosed) return false;
  const int n = touch::InteractionCount(controller);
  if (n > 8 || n < 1) return false;
  const uintptr_t only = n == 1 ? touch::InteractionAt(controller, 0) : 0;
  if (n == 1 && ClassOf(only).find("Door") == std::string::npos) return false;  // One thing that isn't a door: as before.
  // 9e (user, level 2: "the interaction circle on doors not working correctly ... Only show the circles for things that would
  // be in the HUD in the game"; the log: a sliding door - ESlidingDoorInteraction, unlocked - got PICK LOCK, BREAK LOCK,
  // OPTIC CABLE, and each of them only opened it): only a swinging door has the game's door menu. Any other door is the
  // game's own action on the grip, no wheel.
  if (n == 1 && ClassOf(only).find("DoorInteraction") != std::string::npos) {
    const DoorFacts f = FactsOf(controller, only);
    if (!f.swinging) {
      static uintptr_t told = 0;
      if (told != f.door) told = f.door, LOG_I("wheel", "%s isn't a swinging door: no door wheel there, the game's own action", f.door ? ue::ObjName(f.door).c_str() : "the door");
      return false;
    }
  }
  g_wheel = Wheel{};
  g_wheel.hand = hand, g_wheel.since = GetTickCount(), g_wheel.phase = Phase::kArming;
  g_wheel.quick = chosen ? chosen : only;
  return true;  // The grip is the wheel's now: up after input.door_wheel_hold_ms, else the game's own action on let-go.
}

bool OpenStealthWheel(uintptr_t controller, int hand, uintptr_t door, uintptr_t interaction) {
  if (!mod::Cfg()->GetBool("input.door_wheel", true) || g_wheel.phase != Phase::kClosed) return false;
  g_wheel = Wheel{};
  g_wheel.hand = hand, g_wheel.since = GetTickCount();
  if (!BuildStealth(controller, door, interaction)) {
    g_wheel = Wheel{};
    return false;
  }
  xr::Pulse(hand, 0.35f, 0.05f);
  xr::SetWheel(g_wheel.view);
  return true;
}

bool ArmTarp(uintptr_t controller, uintptr_t interaction) {
  (void)controller;
  Resolve();
  if (!mod::Cfg()->GetBool("input.knife_cut", true) || g_offLocation < 0 || !interaction || !IsTarp(interaction)) return false;
  if ((g_tarp.armed || g_tarp.pulling || g_tarp.placeNext) && g_tarp.interaction == interaction) return true;
  if (g_tarp.doneAt) return true;  // Just cut: the game's playing it.
  g_tarp = {};
  LogProps(interaction);
  return StartPull(controller, interaction) || Place(interaction);
}

bool WatchingEvents() { return g_watchEvents; }

void OnGameEvent(uintptr_t self, uintptr_t function) {
  (void)self;
  if (!g_haste.on || !function || (function != g_cutFns.notifyAction && function != g_cutFns.notifyKnife)) return;
  const DWORD now = GetTickCount();
  const bool action = function == g_cutFns.notifyAction;
  LOG_I("wheel", "tarp cut: the game's %s %lu ms into the cut%s", action ? "NotifyAction" : "NotifyKnife", g_haste.cutAt ? now - g_haste.cutAt : 0ul,
        action && g_haste.sentOurs ? " (ours)" : "");
  if (action && !g_haste.tornAt) g_haste.tornAt = now;
}

int GameMenuRow(uintptr_t controller, int action) {
  const std::vector<int> list = GameMenuList(controller);
  const auto at = std::find(list.begin(), list.end(), action);
  return at == list.end() ? -1 : static_cast<int>(at - list.begin());
}

bool Holding(int hand) { return g_wheel.phase != Phase::kClosed && g_wheel.hand == hand; }
bool TakesInteract() { return g_tarpOffered; }
bool TarpArmed() { return g_tarp.armed || g_tarp.pulling || g_tarp.placeNext; }

void OnPlayerTick(uintptr_t controller, const bool grips[2], bool interactPressed) {
  Resolve();
  if (g_offLocation < 0) return;
  WheelTick(controller, grips);
  TarpTick(controller, interactPressed);
}

void Close() {
  if (g_wheel.phase == Phase::kMacro) SendKey(VK_SPACE, false);  // Never left holding the game's Interaction.
  g_wheel = Wheel{};
  g_tarp = {};
  EndHaste("a menu");
}

}  // namespace scctvr::actionwheel
