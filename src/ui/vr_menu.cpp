#include "ui/vr_menu.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "audio/menu_sounds.h"
#include "body/glove_swap.h"
#include "body/sam_hands.h"
#include "core/mod.h"
#include "debug/debug_menu.h"
#include "diagnostics/log.h"
#include "render/hud_font.h"
#include "ui/vr_menu_logic.h"

namespace scctvr::camera {
bool InMainMenu();
bool InPauseMenu();  // 9b.
bool ScreenContext();
bool ResetHeight();  // 9a: the head's height now is Sam's eye height from now on (false: the headset isn't tracked).
}
namespace scctvr::render {
HRESULT RawSetFVF(IDirect3DDevice9* dev, DWORD fvf);
HRESULT RawSetTexture(IDirect3DDevice9* dev, DWORD stage, IDirect3DBaseTexture9* tex);
HRESULT RawSetVertexShader(IDirect3DDevice9* dev, IDirect3DVertexShader9* vs);
HRESULT RawSetRenderTarget(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* rt);
HRESULT RawDrawPrimitiveUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT prims, const void* data, UINT stride);
HRESULT RawStretchRect(IDirect3DDevice9* dev, IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst, const RECT* dr, D3DTEXTUREFILTERTYPE f);
}

namespace scctvr::vrmenu {
namespace {

// --- The look, from the game's pause menu (clip 2026-11-15_01-01-05): light grey capitals on see-through grey bars,
// right-aligned in a column, the page's title in pale green at the top left, green rules along the frame.
struct Rgb {
  uint8_t r, g, b;
};
constexpr Rgb kText{205, 210, 200}, kTextHover{232, 255, 205}, kTitle{170, 225, 125}, kOn{165, 235, 120}, kOff{150, 155, 148},
    kHelp{165, 172, 160}, kBar{175, 180, 170}, kBarHover{140, 205, 95}, kRule{120, 190, 90}, kPanel{4, 7, 4};
constexpr double kBarAlpha = 0.24, kBarHoverAlpha = 0.42, kPanelAlpha = 0.88;

enum Page { kClosed, kMain, kComfort, kHeight, kWrist, kGrip, kGraphics, kHands };
const char* PageName(Page p) {
  return p == kMain ? "VR SETTINGS" : p == kComfort ? "COMFORT" : p == kHeight ? "HEIGHT" : p == kWrist ? "WRIST HUD" : p == kGrip ? "GUN GRIP" : p == kGraphics ? "GRAPHICS" : p == kHands ? "HANDS" : "closed";
}

Page g_page = kClosed;
bool g_shown = false;
DWORD g_shownAt = 0, g_menuSince = 0;
bool g_entryHover = false;
int g_hover = -1;  // The page's row under the laser.
double g_u = 0, g_v = 0;
bool g_dirty = true;  // The picture needs drawing again.
int g_flashRow = -1;  // A row showing a short answer (RESET HEIGHT: DONE) until g_flashUntil.
std::string g_flashText;
DWORD g_flashUntil = 0;

// --- Settings: written to user.json (the mod reloads it a moment later); until then the page shows what was chosen.
struct Pending {
  std::string text;
  DWORD at = 0;
};
std::map<std::string, Pending> g_pending;
const std::string* Fresh(const std::string& key) {
  const auto it = g_pending.find(key);
  return it != g_pending.end() && GetTickCount() - it->second.at < 3000 ? &it->second.text : nullptr;
}
bool GetB(const std::string& key, bool def) {
  if (const std::string* p = Fresh(key)) return *p == "true";
  return mod::Cfg()->GetBool(key, def);
}
double GetF(const std::string& key, double def) {
  if (const std::string* p = Fresh(key)) return atof(p->c_str());
  return mod::Cfg()->GetFloat(key, def);
}
std::string GetE(const std::string& key, const std::string& def) {
  if (const std::string* p = Fresh(key)) return p->size() >= 2 ? p->substr(1, p->size() - 2) : *p;
  return mod::Cfg()->GetEnum(key, def);
}
void Put(const std::string& key, const std::string& text) {
  debugmenu::SetUserSetting(key, text);
  g_pending[key] = {text, GetTickCount()};
  g_dirty = true;
  LOG_I("vrmenu", "%s = %s", key.c_str(), text.c_str());
}
void PutB(const std::string& key, bool v) { Put(key, v ? "true" : "false"); }
void PutF(const std::string& key, double v) {
  char b[32];
  snprintf(b, sizeof b, "%g", std::fabs(v) < 1e-9 ? 0.0 : v);
  Put(key, b);
}
void PutE(const std::string& key, const std::string& v) { Put(key, "\"" + v + "\""); }

// --- Rows.
struct Row {
  enum Kind { kLink, kChoice, kSlider, kButton };
  Kind kind = kButton;
  std::string label, value, help;
  bool on = false;  // The value drawn green (an ON or a chosen side).
  std::function<void(int dir)> act;
};

Row Link(const char* label, const char* help, std::function<void()> go) {
  Row r;
  r.kind = Row::kLink, r.label = label, r.help = help, r.act = [go](int) { go(); };
  return r;
}
Row Toggle(const char* label, const char* help, const std::string& key, bool def) {
  Row r;
  r.kind = Row::kChoice, r.label = label, r.help = help;
  r.on = GetB(key, def), r.value = r.on ? "ON" : "OFF";
  r.act = [key, def](int) { PutB(key, !GetB(key, def)); };
  return r;
}
// A number picked from a few choices, shown by name.
Row Choices(const char* label, const char* help, const std::string& key, double def, std::vector<std::pair<double, std::string>> opts) {
  Row r;
  r.kind = Row::kChoice, r.label = label, r.help = help;
  std::vector<double> vals;
  for (const auto& o : opts) vals.push_back(o.first);
  const int at = NearestIndex(vals, GetF(key, def));
  r.value = opts[at].second, r.on = opts[at].first != 0;
  r.act = [key, vals, at](int dir) { PutF(key, vals[StepIndex(at, static_cast<int>(vals.size()), dir, true)]); };
  return r;
}
Row EnumChoices(const char* label, const char* help, const std::string& key, const std::string& def,
                std::vector<std::pair<std::string, std::string>> opts) {
  Row r;
  r.kind = Row::kChoice, r.label = label, r.help = help;
  const std::string cur = GetE(key, def);
  int at = 0;
  for (int i = 0; i < static_cast<int>(opts.size()); ++i)
    if (opts[i].first == cur) at = i;
  r.value = opts[at].second, r.on = true;
  std::vector<std::string> vals;
  for (const auto& o : opts) vals.push_back(o.first);
  r.act = [key, vals, at](int dir) { PutE(key, vals[StepIndex(at, static_cast<int>(vals.size()), dir, true)]); };
  return r;
}
// A number stepped up or down: the bar's "<" half lowers it, its ">" half (or the label) raises it.
Row Slider(const char* label, const char* help, std::function<double()> get, std::function<void(double)> set, double step, double lo,
           double hi, const char* fmt) {
  Row r;
  r.kind = Row::kSlider, r.label = label, r.help = help;
  const double v = get();
  char b[48];
  snprintf(b, sizeof b, fmt, std::fabs(v) < 1e-9 ? 0.0 : v);
  r.value = b, r.on = true;
  r.act = [get, set, step, lo, hi](int dir) { set(StepValue(get(), step, lo, hi, dir)); };
  return r;
}
Row SliderKey(const char* label, const char* help, const std::string& key, double def, double step, double lo, double hi, const char* fmt) {
  return Slider(
      label, help, [key, def] { return GetF(key, def); }, [key](double v) { PutF(key, v); }, step, lo, hi, fmt);
}
Row Button(const char* label, const char* help, std::function<void()> go) {
  Row r;
  r.kind = Row::kButton, r.label = label, r.help = help, r.act = [go](int) { go(); };
  return r;
}

void Go(Page p) {
  if (p != g_page) LOG_I("vrmenu", "page: %s", PageName(p));
  g_page = p, g_hover = -1, g_dirty = true, g_flashRow = -1;
}

// A wrist piece's place, as the page shows it: along the arm, out from the wrist (the side the back of that hand faces:
// hud.*_out_cm is in the grip's frame, so its sign is mirrored between the hands), sideways, and its size.
struct Piece {
  const char* name;      // "watch" / "health"
  const char* handKey;   // hud.watch_hand / hud.health_hand
  const char* defHand;
  double defWidth, minWidth, maxWidth;
};
constexpr Piece kWatch{"watch", "hud.watch_hand", "left", 8, 4, 20}, kHealth{"health", "hud.health_hand", "right", 9, 3, 25};
std::string Key(const Piece& p, const char* what) { return std::string("hud.") + p.name + "_" + what; }
double OutSign(const Piece& p) { return GetE(p.handKey, p.defHand) == "left" ? -1.0 : 1.0; }
// Back to where it starts out on its wrist (as the mod first placed it), turned as at first.
void ResetPlace(const Piece& p, const std::string& hand) {
  PutF(Key(p, "out_cm"), hand == "left" ? -4.0 : 4.0), PutF(Key(p, "up_cm"), 0), PutF(Key(p, "back_cm"), 9);
  PutF(Key(p, "rot_x"), 0), PutF(Key(p, "rot_y"), 0), PutF(Key(p, "rot_z"), 0), PutF(Key(p, "rot_w"), 1);
}

void PieceRows(std::vector<Row>& rows, const Piece& p, bool health) {
  const std::string hand = GetE(p.handKey, p.defHand);
  if (!health) {
    Row r = EnumChoices("WATCH  -  LIGHT METER AND ITEMS", "WHICH WRIST THE WATCH IS ON. THE OTHER HAND PICKS ON IT AND CAN GRAB IT TO MOVE IT",
                        p.handKey, p.defHand, {{"left", "LEFT WRIST"}, {"right", "RIGHT WRIST"}});
    r.act = [p, hand](int) {
      const std::string to = hand == "left" ? "right" : "left";
      PutE(p.handKey, to), ResetPlace(p, to);
    };
    rows.push_back(r);
  } else {
    const bool shown = GetB("hud.health_wrist", true);
    Row r;
    r.kind = Row::kChoice, r.label = "HEALTH BAR";
    r.help = "WHICH WRIST THE HEALTH BAR IS ON, OR OFF. THE OTHER HAND CAN GRAB IT TO MOVE IT";
    r.value = !shown ? "OFF" : hand == "left" ? "LEFT WRIST" : "RIGHT WRIST", r.on = shown;
    r.act = [p, shown, hand](int) {  // Left wrist -> right wrist -> off -> left wrist.
      if (!shown) PutB("hud.health_wrist", true), PutE(p.handKey, "left"), ResetPlace(p, "left");
      else if (hand == "left") PutE(p.handKey, "right"), ResetPlace(p, "right");
      else PutB("hud.health_wrist", false);
    };
    rows.push_back(r);
  }
  rows.push_back(SliderKey("   ALONG THE ARM","TOWARDS THE ELBOW (MORE) OR THE HAND (LESS)", Key(p, "back_cm"), 9, 1, -10, 30, "%.0f CM"));
  const std::string outKey = Key(p, "out_cm");
  const double defOut = hand == "left" ? -4 : 4;
  rows.push_back(Slider(
      "   OUT FROM THE WRIST", "HOW FAR IT SITS OUT FROM THE BACK OF THE WRIST",
      [p, outKey, defOut] { return GetF(outKey, defOut) * OutSign(p); }, [p, outKey](double v) { PutF(outKey, v * OutSign(p)); }, 1, -10, 15,
      "%.0f CM"));
  rows.push_back(SliderKey("   SIDEWAYS", "TOWARDS THE THUMB (MORE) OR THE LITTLE FINGER (LESS)", Key(p, "up_cm"), 0, 1, -15, 15, "%.0f CM"));
  rows.push_back(SliderKey("   SIZE", "HOW WIDE IT IS", Key(p, "width_cm"), p.defWidth, 1, p.minWidth, p.maxWidth, "%.0f CM"));
  rows.push_back(Button(health ? "   RESET HEALTH BAR PLACE" : "   RESET WATCH PLACE", "BACK TO WHERE IT FIRST SAT, TURNED AS AT FIRST",
                        [p, hand] { ResetPlace(p, hand); }));
}

std::vector<Row> BuildRows(Page page) {
  std::vector<Row> rows;
  switch (page) {
    case kMain:
      rows.push_back(Link("COMFORT", "TURNING, VIGNETTES, CROUCHING AND OTHER COMFORT OPTIONS", [] { Go(kComfort); }));
      rows.push_back(Link("HEIGHT", "RESET YOUR HEIGHT, OR RAISE OR LOWER YOUR VIEW", [] { Go(kHeight); }));
      rows.push_back(Link("GUN GRIP", "HOW THE GUNS SIT IN YOUR HANDS FOR COMFORTABLE SHOOTING", [] { Go(kGrip); }));
      rows.push_back(Link("WRIST HUD", "WHICH WRIST THE WATCH AND THE HEALTH BAR ARE ON, AND WHERE ON IT", [] { Go(kWrist); }));
      rows.push_back(Link("HANDS", "THE SAME GLOVES ON EVERY LEVEL", [] { Go(kHands); }));
      rows.push_back(Link("GRAPHICS", "SMOOTHER EDGES: ANTI-ALIASING AND SUPERSAMPLING", [] { Go(kGraphics); }));
      rows.push_back(Link("BACK", "BACK TO THE MAIN MENU", [] { Go(kClosed); }));
      break;
    case kGrip: {
      // 9b (user: "bring back the old hold to adjust hand thing but where the hand lays it doesn't adjust the pre-made
      // model adjustments I made. Or anything that'll make it easier to adjust how comfy it is to shoot"): hold X in a
      // mission moves the hand and gun together on the controller (body.hand_offset_*), never the hand editor's placement
      // of the gun in his hand (weapons.adjust_*). Here: switch it, keep the rifle in his grip in two hands, start over,
      // or copy one hand's grips onto the other.
      auto flash = [](int row, const char* text) { g_flashRow = row, g_flashText = text, g_flashUntil = GetTickCount() + 2000, g_dirty = true; };
      rows.push_back(Toggle("HOLD X TO ADJUST YOUR GRIP", "WITH A GUN IN HAND, HOLD X: IT STAYS STILL. MOVE YOUR HAND TO A COMFY GRIP, THEN TAP X TO SAVE",
                            "body.hand_adjust", true));
      rows.push_back(Toggle("FRONT HAND STEERS THE RIFLE", "OFF: THE RIFLE GOES EXACTLY WHERE YOUR TRIGGER HAND POINTS AND YOUR OTHER HAND JUST HOLDS IT. ON: YOUR OTHER HAND STEERS IT",
                            "weapons.two_hand_steer", true));  // 9b
      {
        Row r;
        const bool keep = GetB("weapons.two_hand_keep_grip", true);
        r.kind = Row::kChoice, r.label = "RIFLE IN TWO HANDS", r.on = true;
        r.value = keep ? "HAND TURNS WITH GUN" : "GUN TURNS IN HAND";
        r.help = "HAND TURNS WITH GUN KEEPS THE RIFLE WHERE YOUR HAND EDITOR PUT IT IN SAMS HAND WHILE YOUR OTHER HAND STEERS IT";
        r.act = [keep](int) { PutB("weapons.two_hand_keep_grip", !keep); };
        rows.push_back(r);
      }
      struct Reset {
        const char* label;
        const char* what;
        const char* hand;
      };
      static const Reset kResets[] = {{"RESET PISTOL GRIP  -  RIGHT HAND", "pistol", "r"}, {"RESET PISTOL GRIP  -  LEFT HAND", "pistol", "l"},
                                      {"RESET RIFLE GRIP  -  RIGHT HAND", "rifle", "r"}, {"RESET RIFLE GRIP  -  LEFT HAND", "rifle", "l"}};
      for (const Reset& rs : kResets) {
        const int row = static_cast<int>(rows.size());
        rows.push_back(Button(rs.label, "BACK TO HOW THE GUN FIRST SAT ON YOUR CONTROLLER. YOUR HAND EDITOR PLACEMENTS ARE NOT CHANGED", [rs, row, flash] {
          static const char* const parts[] = {"x", "y", "z", "qx", "qy", "qz", "qw"};
          for (const char* p : parts) PutF(std::string("body.hand_offset_") + rs.what + "_" + rs.hand + "_" + p, p[1] == 'w' ? 1.0 : 0.0);
          flash(row, "DONE");
        }));
      }
      const int copyR = static_cast<int>(rows.size());
      rows.push_back(Button("COPY RIGHT HAND GRIPS ONTO LEFT", "THE LEFT HAND GETS THE RIGHT HANDS GRIPS, MIRRORED", [copyR, flash] {
        body::CopyHandOffset(1);
        flash(copyR, "DONE");
      }));
      rows.push_back(Button("COPY LEFT HAND GRIPS ONTO RIGHT", "THE RIGHT HAND GETS THE LEFT HANDS GRIPS, MIRRORED", [copyR, flash] {
        body::CopyHandOffset(0);
        flash(copyR + 1, "DONE");
      }));
      rows.push_back(Link("BACK", "BACK TO VR SETTINGS", [] { Go(kMain); }));
      break;
    }
    case kComfort:
      rows.push_back(EnumChoices("TURNING", "SNAP TURNS IN STEPS, SMOOTH TURNS GLIDE ROUND", "comfort.turn_mode", "snap",
                                 {{"snap", "SNAP"}, {"smooth", "SMOOTH"}}));
      rows.push_back(Choices("SNAP TURN ANGLE", "HOW FAR EACH SNAP TURN GOES", "comfort.snap_degrees", 45,
                             {{15, "15 DEG"}, {30, "30 DEG"}, {45, "45 DEG"}, {60, "60 DEG"}, {90, "90 DEG"}}));
      rows.push_back(Choices("SMOOTH TURN SPEED", "HOW FAST SMOOTH TURNING GOES", "comfort.smooth_turn_dps", 120,
                             {{60, "SLOW"}, {90, "GENTLE"}, {120, "MEDIUM"}, {180, "FAST"}, {240, "VERY FAST"}}));
      rows.push_back(EnumChoices("MOVE TOWARDS", "THE STICK MOVES SAM WHERE THE CONTROLLER POINTS, OR WHERE YOU LOOK", "comfort.move_direction",
                                 "controller", {{"controller", "CONTROLLER"}, {"head", "HEAD"}}));
      rows.push_back(Choices("VIGNETTE WHEN MOVING", "DARKENS THE EDGES OF YOUR VIEW WHILE SAM MOVES OR TURNS", "comfort.vignette", 0.5,
                             {{0, "OFF"}, {0.3, "LOW"}, {0.5, "MEDIUM"}, {0.8, "HIGH"}}));
      rows.push_back(Choices("TUNNEL WHEN CLIMBING", "NARROWS YOUR VIEW ON LADDERS, PIPES, LEDGES AND PULL-UPS", "comfort.climb_tunnel", 0.8,
                             {{0, "OFF"}, {0.4, "LOW"}, {0.6, "MEDIUM"}, {0.8, "HIGH"}}));
      rows.push_back(Toggle("DIM VIEW DURING GRABS", "THE WHOLE VIEW DIMS WHILE SAM GRABS A LEDGE OR PULLS HIMSELF UP", "comfort.animation_fade", false));
      rows.push_back(Choices("GLIDE ONTO LADDERS AND LEDGES", "THE VIEW GLIDES INTO PLACE INSTEAD OF JUMPING THERE", "comfort.traversal_glide_ms",
                             180, {{0, "OFF"}, {180, "ON"}}));
      rows.push_back(Choices("SMOOTH HEIGHT CHANGES", "CROUCHING AND STANDING EASE YOUR VIEW UP AND DOWN INSTEAD OF SNAPPING",
                             "comfort.eye_height_smoothing_ms", 120, {{0, "OFF"}, {120, "ON"}}));
      rows.push_back(EnumChoices("PLAY MODE", "STANDING OR SEATED PLAY", "comfort.play_mode", "standing",
                                 {{"standing", "STANDING"}, {"seated", "SEATED"}}));
      rows.push_back(Toggle("CROUCH FOR REAL", "CROUCHING DOWN IN YOUR ROOM CROUCHES SAM", "comfort.physical_crouch", true));
      rows.push_back(Toggle("WALK IN YOUR ROOM", "WALKING ROUND YOUR ROOM WALKS SAM", "comfort.roomscale_walk", true));
      rows.push_back(Link("BACK", "BACK TO VR SETTINGS", [] { Go(kMain); }));
      break;
    case kHeight: {
      Row reset = Button("RESET HEIGHT", "STAND UP STRAIGHT (OR SIT AS YOU WILL PLAY) AND LOOK AHEAD, THEN PULL THE TRIGGER", [] {
        const bool ok = camera::ResetHeight();
        g_flashRow = 0, g_flashText = ok ? "DONE" : "HEADSET NOT TRACKED", g_flashUntil = GetTickCount() + 2500, g_dirty = true;
      });
      rows.push_back(reset);
      rows.push_back(SliderKey("RAISE OR LOWER YOUR VIEW", "MOVES YOUR VIEW UP OR DOWN IN THE GAME", "comfort.height_offset_m", 0, 0.05, -0.5, 0.5,
                               "%+.2f M"));
      rows.push_back(EnumChoices("PLAY MODE", "STANDING OR SEATED PLAY", "comfort.play_mode", "standing",
                                 {{"standing", "STANDING"}, {"seated", "SEATED"}}));
      rows.push_back(Link("BACK", "BACK TO VR SETTINGS", [] { Go(kMain); }));
      break;
    }
    case kWrist:
      PieceRows(rows, kWatch, false);
      PieceRows(rows, kHealth, true);
      rows.push_back(Link("BACK", "BACK TO VR SETTINGS", [] { Go(kMain); }));
      break;
    case kGraphics:  // 9b (user: "in the VR settings see if it's possible for you to add any kind of additional anti-aliasing").
      // 9c (user: "add the option for the 60 or 90hz option but make it known that Splinter Cell was intended for 60hz and 90hz
      // might lead to problems"): vr.fps_limit, kept in the Widescreen Fix's FPSLimit and the game's MAXFPS (debug_menu
      // SyncFrameRateCap; they're read at launch) and, at 90, the frames to the headset paced at 90 (xr CapFrameRate).
      rows.push_back(Choices("FRAME RATE", "SPLINTER CELL WAS MADE FOR 60. 90 IS SMOOTHER IN THE HEADSET BUT MAY CAUSE PROBLEMS: GUARDS FINDING THEIR WAY, PHYSICS OBJECTS AND SOME ANIMATIONS CAN MISBEHAVE. FROM THE NEXT TIME YOU START THE GAME",
                             "vr.fps_limit", 60, {{60, "60 HZ"}, {90, "90 HZ (RISKY)"}}));
      rows.push_back(Toggle("SMOOTH EDGES  -  FXAA", "SOFTENS JAGGED EDGES AS EACH PICTURE GOES TO THE HEADSET. ALMOST NO COST", "vr.fxaa", false));
      // 9b (user: "Could you add more settings for the anti-aliasing?").
      rows.push_back(Choices("FXAA STRENGTH", "HOW MANY EDGES IT SMOOTHS AND HOW MUCH. HIGHER IS SMOOTHER BUT SOFTER. ALMOST NO COST",
                             "vr.fxaa_strength", 3, {{1, "LOW"}, {2, "MEDIUM"}, {3, "HIGH"}, {4, "ULTRA"}}));
      rows.push_back(Choices("SHARPEN", "MAKES DETAIL CRISPER AFTER SMOOTHING OR SUPERSAMPLING. WORKS WITH FXAA ON OR OFF. ALMOST NO COST",
                             "vr.sharpen", 0, {{0, "OFF"}, {0.25, "LOW"}, {0.5, "MEDIUM"}, {0.75, "HIGH"}, {1.0, "MAX"}}));
      // 9b (user: "Yes, try it" - the squarer picture, for 90 Hz).
      rows.push_back(Toggle("SQUARE PICTURE  -  FASTER", "THE GAME DRAWS A 4:3 PICTURE THAT FITS THE HEADSET'S VIEW, NOT A WIDE ONE THAT'S PARTLY NEVER SEEN: ABOUT A QUARTER LESS WORK. FROM THE NEXT TIME YOU START THE GAME",
                            "vr.square_picture", true));
      rows.push_back(Choices("SUPERSAMPLING", "THE GAME DRAWS A BIGGER PICTURE AND SHRINKS IT: SMOOTHER AND SHARPER, BUT MUCH SLOWER (1.5 X IS TWICE THE WORK). FROM THE NEXT LEVEL YOU LOAD",
                             "vr.supersample", 1.0,
                             {{1.0, "OFF"}, {1.1, "1.1 X"}, {1.2, "1.2 X"}, {1.3, "1.3 X"}, {1.5, "1.5 X"}, {1.75, "1.75 X"}, {2.0, "2 X"}}));
      rows.push_back(Link("BACK", "BACK TO VR SETTINGS", [] { Go(kMain); }));
      break;
    case kHands: {  // 9b (user: "Any level that loads different hands I want these hands on it").
      Row save = Button("USE THESE HANDS ON EVERY LEVEL", "SAVES THE GLOVES SAM WEARS ON THIS LEVEL. IF YOU ARE IN A MENU THEY ARE SAVED WHEN YOU GO BACK TO PLAYING", [] {
        gloveswap::RequestSave();
        g_flashRow = 0, g_flashText = "SAVING", g_flashUntil = GetTickCount() + 2500, g_dirty = true;
      });
      save.value = gloveswap::SavePending() ? "SAVING" : gloveswap::HaveSaved() ? "SAVED" : "";
      rows.push_back(save);
      rows.push_back(Toggle("LEVEL 1 OUTFIT ON EVERY LEVEL", "SAM WEARS HIS LEVEL 1 OUTFIT EVERYWHERE, SO HIS HANDS LOOK THE SAME ON EVERY LEVEL. FROM THE NEXT LEVEL YOU LOAD", "body.force_outfit", true));  // 9b
      rows.push_back(Toggle("SAVED GLOVES DRAWN OVER OTHERS", "ON: LEVELS WITH DIFFERENT GLOVES DRAW THE SAVED ONES INSTEAD (EXPERIMENTAL: CAN LOOK BLACK OR BROKEN). OFF: EACH LEVEL'S OWN", "body.glove_swap", false));
      rows.push_back(Button("FORGET THE SAVED HANDS", "DELETES THE SAVED GLOVES: EVERY LEVEL SHOWS ITS OWN AGAIN", [] {
        gloveswap::Forget();
        g_flashRow = 3, g_flashText = "DONE", g_flashUntil = GetTickCount() + 2000, g_dirty = true;
      }));
      // 9c (user: level 1's hand "the wrong hand", the freshly measured levels' the right one).
      rows.push_back(Button("MEASURE THIS LEVEL'S HANDS AGAIN", "SAM'S HANDS ON THIS LEVEL ARE MEASURED AFRESH (A FEW SECONDS, HANDS HIDDEN). USE IT IF THEY LOOK DIFFERENT FROM OTHER LEVELS. IN A MENU: WHEN YOU GO BACK TO PLAYING", [] {
        body::RemeasureHands();
        g_flashRow = 4, g_flashText = "DONE", g_flashUntil = GetTickCount() + 2000, g_dirty = true;
      }));
      rows.push_back(Link("BACK", "BACK TO VR SETTINGS", [] { Go(kMain); }));
      break;
    }
    case kClosed:
      break;
  }
  if (g_flashRow >= 0 && g_flashRow < static_cast<int>(rows.size()) && GetTickCount() < g_flashUntil) rows[g_flashRow].value = g_flashText;
  return rows;
}

// --- The picture: BGRA, not premultiplied, half the back buffer's size, drawn over the game's frame.
int g_w = 0, g_h = 0;
std::vector<uint8_t> g_px;

// --- Layout (fractions of the screen down; across, fractions of the game's menu picture - MX).
// 9b (user: "the VR menu appeared in the wrong spot"; menu_dump.bmp): the game draws its menus as a 4:3 picture in the
// middle of the wide screen, black either side - the entry had been put out in the black. Its own buttons (GAME MODE
// SELECTION: SOLO .. EXIT) are bars from 0.454 to 0.917 across that picture, 0.0296 of the screen tall, 0.0397 apart, the
// first at 0.474 down; the entry is a sixth one under EXIT, and the VR main page's list sits exactly where the game's is.
bool g_pause = false;  // 9b: shown on the in-mission (pause) menu, not the main menu.
double MX(double mu) {
  const double aw = g_w > 0 ? std::min(1.0, g_h * 4.0 / 3.0 / g_w) : 1.0;
  return (1 - aw) / 2 + mu * aw;
}
constexpr double kBarL = 0.4536, kBarR = 0.9169, kGameTop = 0.4738, kGamePitch = 0.0397, kGameBarH = 0.0296;
constexpr double kEntryH = kGameBarH, kTextFrac = 0.60, kValueW = 0.20;
ListLayout PageLayout(Page p) {
  ListLayout l;
  if (p == kMain) l.x0 = MX(kBarL), l.x1 = MX(kBarR), l.top = kGameTop, l.pitch = kGamePitch, l.height = kGameBarH;
  else l.x0 = MX(0.06), l.x1 = MX(0.94), l.top = 0.19, l.pitch = 0.048, l.height = 0.040;
  return l;
}
double ValueW() { return kValueW * (MX(1) - MX(0)) / 0.88; }  // The slider's value zone, as wide on any screen.

// 9b (user: "when using the VR settings menu the framerate would jitter a ton when hovering between options"): every hover
// change redrew the whole half-size picture on the CPU (about a million blended pixels, every line of lettering scaled
// again from the font sheet, the help text measured word by word, each measure building the line afresh) and sent all
// 4 MB of it to the GPU, inside the frame. Now a hover redraws only the strips that changed (the two rows, the help
// lines), from lettering kept ready-scaled, and only those strips are copied up (a system-memory copy of the picture,
// UpdateTexture with their dirty rectangles - no waiting on the GPU). Drawing is clipped to the strip being redrawn.
struct Clip {
  int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};
Clip g_clip;  // Pixels outside aren't touched.
Clip Whole() { return {0, 0, g_w, g_h}; }

void Blend(int x, int y, Rgb c, float a) {
  if (x < g_clip.x0 || y < g_clip.y0 || x >= g_clip.x1 || y >= g_clip.y1 || a <= 0) return;
  uint8_t* p = &g_px[(size_t(y) * g_w + x) * 4];
  if (p[3] == 0) {  // Onto nothing (the panel, mostly): the colour itself.
    p[0] = c.b, p[1] = c.g, p[2] = c.r, p[3] = static_cast<uint8_t>(a * 255 + 0.5f);
    return;
  }
  const float da = p[3] * (1 / 255.f), oa = a + da * (1 - a), k = da * (1 - a);
  const float inv = 1 / oa;
  p[0] = static_cast<uint8_t>((c.b * a + p[0] * k) * inv + 0.5f), p[1] = static_cast<uint8_t>((c.g * a + p[1] * k) * inv + 0.5f);
  p[2] = static_cast<uint8_t>((c.r * a + p[2] * k) * inv + 0.5f), p[3] = static_cast<uint8_t>(oa * 255 + 0.5f);
}
void Fill(double u0, double v0, double u1, double v1, Rgb c, double a) {
  const int x0 = std::max(g_clip.x0, static_cast<int>(std::lround(u0 * g_w))), x1 = std::min(g_clip.x1, static_cast<int>(std::lround(u1 * g_w)));
  const int y0 = std::max(g_clip.y0, static_cast<int>(std::lround(v0 * g_h))), y1 = std::min(g_clip.y1, static_cast<int>(std::lround(v1 * g_h)));
  for (int y = y0; y < y1; ++y)
    for (int x = x0; x < x1; ++x) Blend(x, y, c, static_cast<float>(a));
}
// A line of the game's lettering scaled to its drawn height once (bilinear, so the sheet's smooth edges stay smooth at
// any size) and kept: coverage 0-255, w x h pixels. Kept per text, height and weight; forgotten when the size changes.
struct Lettering {
  int w = 0, h = 0;
  std::vector<uint8_t> a;
};
std::map<std::string, Lettering> g_letters;
std::map<std::string, double> g_widths;  // Measured widths (the help text's wrapping tries many part-lines).
std::string LetterKey(const std::string& text, double hFrac, bool bold) {
  return std::to_string(std::lround(hFrac * g_h * 8)) + (bold ? "b|" : "|") + text;
}
const Lettering& Letters(const std::string& text, double hFrac, bool bold) {
  const std::string key = LetterKey(text, hFrac, bold);
  if (const auto it = g_letters.find(key); it != g_letters.end()) return it->second;
  if (g_letters.size() > 512) g_letters.clear();
  Lettering& out = g_letters[key];
  std::vector<uint8_t> cov;
  int w = 0, h = 0;
  if (!hudfont::MenuLine(text, bold, cov, w, h) || !h) return out;
  const double scale = hFrac * g_h / h;
  out.w = static_cast<int>(std::ceil(w * scale)), out.h = static_cast<int>(std::ceil(h * scale));
  out.a.assign(size_t(out.w) * out.h, 0);
  auto at = [&](int x, int y) { return x < 0 || y < 0 || x >= w || y >= h ? 0.0 : cov[size_t(y) * w + x] / 255.0; };
  for (int oy = 0; oy < out.h; ++oy)
    for (int ox = 0; ox < out.w; ++ox) {
      const double sx = (ox + 0.5) / scale - 0.5, sy = (oy + 0.5) / scale - 0.5;
      const int ix = static_cast<int>(std::floor(sx)), iy = static_cast<int>(std::floor(sy));
      const double fx = sx - ix, fy = sy - iy;
      const double a = at(ix, iy) * (1 - fx) * (1 - fy) + at(ix + 1, iy) * fx * (1 - fy) + at(ix, iy + 1) * (1 - fx) * fy + at(ix + 1, iy + 1) * fx * fy;
      out.a[size_t(oy) * out.w + ox] = a > 0.01 ? static_cast<uint8_t>(std::min(1.0, a * 1.15) * 255 + 0.5) : 0;
    }
  return out;
}
// The width (fraction of the screen) `text` takes at height `hFrac`.
double Measure(const std::string& text, double hFrac, bool bold) {
  const std::string key = LetterKey(text, hFrac, bold);
  if (const auto it = g_widths.find(key); it != g_widths.end()) return it->second;
  if (g_widths.size() > 4096) g_widths.clear();
  std::vector<uint8_t> cov;
  int w = 0, h = 0;
  const double width = hudfont::MenuLine(text, bold, cov, w, h) && h ? double(w) * (hFrac * g_h / h) / std::max(1, g_w) : 0;
  return g_widths[key] = width;
}
// `text` in the game's lettering, its top at v, `hFrac` of the screen tall; align 0 left of u, 1 right of u.
void Text(double u, double v, double hFrac, const std::string& text, Rgb c, bool bold, int align) {
  // Skipped without scaling anything if it can't reach the strip being drawn (its height is known before its width).
  const int y0 = static_cast<int>(std::lround(v * g_h));
  if (y0 >= g_clip.y1 || y0 + static_cast<int>(std::ceil(hFrac * g_h)) + 1 <= g_clip.y0) return;
  const Lettering& l = Letters(text, hFrac, bold);
  if (!l.w) return;
  const int x0 = static_cast<int>(std::lround(u * g_w)) - (align == 1 ? l.w : 0);
  const int ys = std::max(0, g_clip.y0 - y0), ye = std::min(l.h, g_clip.y1 - y0);
  const int xs = std::max(0, g_clip.x0 - x0), xe = std::min(l.w, g_clip.x1 - x0);
  for (int oy = ys; oy < ye; ++oy) {
    const uint8_t* row = &l.a[size_t(oy) * l.w];
    for (int ox = xs; ox < xe; ++ox)
      if (row[ox]) Blend(x0 + ox, y0 + oy, c, row[ox] * (1 / 255.f));
  }
}
// Words wrapped to `width`, up to `maxLines` lines.
void TextWrapped(double u, double v, double hFrac, double width, const std::string& text, Rgb c, int maxLines) {
  std::string line, word;
  int lines = 0;
  auto flush = [&] {
    if (!line.empty() && lines < maxLines) Text(u, v + lines * hFrac * 1.35, hFrac, line, c, false, 0), ++lines;
    line.clear();
  };
  for (size_t i = 0; i <= text.size(); ++i) {
    if (i < text.size() && text[i] != ' ') {
      word += text[i];
      continue;
    }
    if (word.empty()) continue;
    const std::string tryLine = line.empty() ? word : line + " " + word;
    if (!line.empty() && Measure(tryLine, hFrac, false) > width) flush(), line = word;
    else line = tryLine;
    word.clear();
  }
  flush();
}

struct EntryBox {
  double u0, v0, u1, v1;
};
EntryBox FixedEntry() {  // The set spot (only if the picture of the game's buttons can't be made).
  auto cfg = mod::Cfg();
  const double top = g_pause ? std::clamp(cfg->GetFloat("ui.vr_menu_pause_y", 0.80), 0.0, 0.95)
                             : std::clamp(cfg->GetFloat("ui.vr_menu_button_y", kGameTop + 5 * kGamePitch), 0.0, 0.95);
  return {MX(kBarL), top, MX(kBarR), top + kEntryH};  // The game's own button column.
}

// 9b (user, menu clips: VR SETTINGS "is over every screen and in wrong spots on certain areas. It covers over the profile
// button entirely"; then "the VR settings menu is appearing in areas it shouldn't"): the game's menus (GAME MODE
// SELECTION, its MAIN MENU, the PAUSE MENU - menu_dump.bmp, pause_dump.bmp) all start their buttons at the same place
// with the same spacing; only how many differs (5, 7, 6). Other screens (LOAD GAME, settings) have no such list. The game
// draws them where the mod's hooks don't see, so the mod looks at the picture: every 0.15 s a small copy of its button
// column (and the strip left of it) is made on the GPU and read back once ready, without waiting; the buttons are
// counted there (CountMenuButtons) and the entry goes one row under the last of them - none, none shown. (If the copy
// can't be made at all, the set spot.)
constexpr int kProbeRpp = 20, kProbePitches = 11, kProbeCols = 16, kProbeOut = 4, kProbeRows = kProbeRpp * kProbePitches;
constexpr int kMinButtons = 4;  // 9b: a list of fewer isn't one of the game's menus (a loading screen's bars counted 2).
IDirect3DSurface9* g_probeRt = nullptr;
bool g_probePending = false, g_probeFailed = false;
DWORD g_probeAt = 0;
int g_buttons = -1;  // The game's buttons on this screen (-1: not looked yet).
int g_slot = kSlotHide;  // 9c: the row VR SETTINGS is on (MenuSlot), or hidden.
ButtonCountFilter g_buttonFilter;

void Probe(IDirect3DDevice9* dev, IDirect3DSurface9* bb, const D3DSURFACE_DESC& d, DWORD now) {
  if (g_probeFailed) return;
  if (!g_probeRt && FAILED(dev->CreateRenderTarget(kProbeCols, kProbeRows, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, TRUE, &g_probeRt, nullptr))) {
    LOG_W("vrmenu", "couldn't make the picture of the game's buttons: VR SETTINGS stays in its set spot"), g_probeFailed = true, g_probeRt = nullptr;
    return;
  }
  if (g_probePending) {
    D3DLOCKED_RECT lr{};
    const HRESULT hr = g_probeRt->LockRect(&lr, nullptr, D3DLOCK_READONLY | D3DLOCK_DONOTWAIT);
    if (hr == D3DERR_WASSTILLDRAWING) {  // Not ready: tried again next frame (never waited on).
      if (now - g_probeAt > 1000) g_probePending = false;
      return;
    }
    if (FAILED(hr)) {
      LOG_W("vrmenu", "couldn't read the picture of the game's buttons (0x%08lX): VR SETTINGS stays in its set spot", hr), g_probeFailed = true;
      return;
    }
    std::vector<float> lum(static_cast<size_t>(kProbeRows) * kProbeCols);
    for (int r = 0; r < kProbeRows; ++r) {
      const uint8_t* row = static_cast<const uint8_t*>(lr.pBits) + static_cast<size_t>(r) * lr.Pitch;
      for (int c = 0; c < kProbeCols; ++c) lum[static_cast<size_t>(r) * kProbeCols + c] = 0.114f * row[c * 4] + 0.587f * row[c * 4 + 1] + 0.299f * row[c * 4 + 2];
    }
    g_probeRt->UnlockRect();
    g_probePending = false;
    const int n = CountMenuButtons(lum, kProbeRows, kProbeCols, kProbeOut, kProbeRpp, kGameBarH / kGamePitch);
    if (FilterButtonCount(g_buttonFilter, n)) {  // A list sliding in, the pointer's highlight: FilterButtonCount.
      g_buttons = g_buttonFilter.shown;
      const int slot = MenuSlot(g_buttons, g_pause);  // 9c: only the game menus' own set spots; an odd count stays put.
      if (slot != kSlotKeep && slot != g_slot) {
        g_slot = slot, g_entryHover = false, g_dirty = true;
        LOG_I("vrmenu", "%d of the game's buttons on this screen: VR SETTINGS %s", n, slot >= 0 ? ("on row " + std::to_string(slot + 1)).c_str() : "not shown here");
      }
    }
    return;
  }
  if (now - g_probeAt < 150) return;
  const double W = d.Width, H = d.Height;
  const LONG y0 = std::lround(kGameTop * H), y1 = std::lround(std::min(1.0, kGameTop + kProbePitches * kGamePitch) * H);
  const RECT out{std::lround(MX(0.36) * W), y0, std::lround(MX(0.44) * W), y1}, in{std::lround(MX(0.48) * W), y0, std::lround(MX(0.90) * W), y1};
  const RECT dOut{0, 0, kProbeOut, kProbeRows}, dIn{kProbeOut, 0, kProbeCols, kProbeRows};
  if (FAILED(render::RawStretchRect(dev, bb, &out, g_probeRt, &dOut, D3DTEXF_LINEAR)) ||
      FAILED(render::RawStretchRect(dev, bb, &in, g_probeRt, &dIn, D3DTEXF_LINEAR))) {
    LOG_W("vrmenu", "couldn't copy the game's button column: VR SETTINGS stays in its set spot"), g_probeFailed = true;
    return;
  }
  g_probePending = true, g_probeAt = now;
}
EntryBox Entry() {
  if (g_probeFailed) return FixedEntry();
  // 9b (user: "the VR settings button is still really jumpy"): the pause menu always has its 6 buttons, so there the
  // count only says whether its list is up (shown) or another screen is (hidden) - the place never moves.
  // 9b (user's picture: VR SETTINGS on a mission's loading screen - its progress bar and a line counted as 2 buttons): the game's
  // menus have 5 to 7; fewer is some other screen.
  // 9c: one of the set spots (MenuSlot) - under EXIT, under EXTRAS, under the pause list - never anywhere between.
  const double top = kGameTop + g_slot * kGamePitch;
  if (g_slot < 0 || top + kGameBarH > 0.905) return {0, 0, 0, 0};
  return {MX(kBarL), top, MX(kBarR), top + kGameBarH};
}

void Bar(double u0, double v0, double u1, double v1, bool hover) {
  Fill(u0, v0, u1, v1, hover ? kBarHover : kBar, hover ? kBarHoverAlpha : kBarAlpha);
  Fill(u0, v1 - 0.003, u1, v1, kPanel, 0.35);  // The darker line under each of the game's bars.
}

int g_rowCount = 0;  // The page's rows when last drawn (the laser asks every frame; building them each time cost).

// The picture drawn again inside g_clip only.
void Render() {
  for (int y = g_clip.y0; y < g_clip.y1; ++y) memset(&g_px[(size_t(y) * g_w + g_clip.x0) * 4], 0, size_t(g_clip.x1 - g_clip.x0) * 4);
  if (g_page == kClosed) {
    const EntryBox e = Entry();
    if (e.u1 <= e.u0) return;  // 9b: not on this screen.
    Bar(e.u0, e.v0, e.u1, e.v1, g_entryHover);
    const double eh = e.v1 - e.v0, th = eh * kTextFrac;
    Text(e.u1 - 0.006, e.v0 + (eh - th) / 2, th, "VR SETTINGS", g_entryHover ? kTextHover : kText, false, 1);
    return;
  }
  // The page: a dark panel over the game's menu, green rules top and bottom like its frame, the title top left.
  Fill(MX(0), 0.08, MX(1), 0.92, kPanel, kPanelAlpha);
  Fill(MX(0), 0.08, MX(1), 0.084, kRule, 0.85), Fill(MX(0), 0.916, MX(1), 0.92, kRule, 0.85);
  Fill(MX(0), 0.155, MX(1), 0.157, kRule, 0.35);
  Text(MX(0.087), 0.103, 0.030, g_page == kMain ? "VR SETTINGS" : std::string("VR SETTINGS  -  ") + PageName(g_page), kTitle, true, 0);
  Text(MX(0.94), 0.110, 0.022, "B  -  BACK", kHelp, false, 1);
  const std::vector<Row> rows = BuildRows(g_page);
  g_rowCount = static_cast<int>(rows.size());
  const ListLayout l = PageLayout(g_page);
  const double th = l.height * kTextFrac;
  for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
    const Row& r = rows[i];
    const double v0 = l.top + i * l.pitch, v1 = v0 + l.height, tv = v0 + (l.height - th) / 2;
    if (static_cast<int>(std::lround(v1 * g_h)) <= g_clip.y0 || static_cast<int>(std::lround(v0 * g_h)) >= g_clip.y1) continue;  // Not in the strip.
    const bool hover = i == g_hover;
    Bar(l.x0, v0, l.x1, v1, hover);
    const Rgb tc = hover ? kTextHover : kText;
    if (g_page == kMain || r.kind == Row::kLink) {
      Text(l.x1 - (g_page == kMain ? 0.006 : 0.015), tv, th, r.label, tc, false, 1);  // Right-aligned, as the game lists its own.
      continue;
    }
    Text(l.x0 + 0.015, tv, th, r.label, tc, false, 0);
    if (r.kind == Row::kSlider) {
      Text(l.x1 - ValueW() + 0.010, tv, th, "<", tc, false, 0);
      Text(l.x1 - 0.012, tv, th, ">", tc, false, 1);
      Text(l.x1 - 0.045, tv, th, r.value, hover ? kTextHover : kOn, false, 1);
    } else if (!r.value.empty()) {
      Text(l.x1 - 0.015, tv, th, r.value, r.on ? kOn : kOff, false, 1);
    }
  }
  const std::string help = g_hover >= 0 && g_hover < static_cast<int>(rows.size()) ? rows[g_hover].help
                           : g_page == kWrist ? "IN A MISSION YOU CAN ALSO GRAB THE WATCH OR THE HEALTH BAR WITH YOUR OTHER HAND TO MOVE AND TURN IT"
                           : g_page == kGrip  ? "IN A MISSION, HOLD X WITH A GUN IN HAND, MOVE YOUR HAND TO A COMFY GRIP AND TAP X. ONLY THE GRIP ON YOUR CONTROLLER CHANGES"
                                              : "POINT AT AN OPTION AND PULL THE TRIGGER";
  if (g_clip.y1 > static_cast<int>(0.842 * g_h)) TextWrapped(MX(0.06), 0.842, 0.022, MX(0.94) - MX(0.06), help, kHelp, 2);
}

// --- The strips a hover change redraws (pixels, a little margin round each).
std::vector<Clip> g_strips;
Clip StripOf(double u0, double v0, double u1, double v1) {
  Clip c{static_cast<int>(std::floor(u0 * g_w)) - 2, static_cast<int>(std::floor(v0 * g_h)) - 2, static_cast<int>(std::ceil(u1 * g_w)) + 2,
         static_cast<int>(std::ceil(v1 * g_h)) + 2};
  c.x0 = std::clamp(c.x0, 0, g_w), c.x1 = std::clamp(c.x1, 0, g_w), c.y0 = std::clamp(c.y0, 0, g_h), c.y1 = std::clamp(c.y1, 0, g_h);
  return c;
}
void RedrawRow(int i) {
  if (i < 0) return;
  const ListLayout l = PageLayout(g_page);
  g_strips.push_back(StripOf(l.x0, l.top + i * l.pitch, l.x1, l.top + i * l.pitch + l.height));
}
void RedrawHelp() { g_strips.push_back(StripOf(MX(0.06), 0.842, MX(0.94), 0.842 + 0.022 * 2.4)); }

// --- On the device.
IDirect3DTexture9* g_tex = nullptr;  // On the GPU (drawn from).
IDirect3DTexture9* g_sys = nullptr;  // 9b: its copy in system memory (written; UpdateTexture sends the changed parts).
IDirect3DStateBlock9* g_sb = nullptr;
IDirect3DDevice9* g_dev = nullptr;
bool g_texFailed = false;

void Release() {
  if (g_tex) g_tex->Release();
  if (g_sys) g_sys->Release();
  if (g_sb) g_sb->Release();
  if (g_probeRt) g_probeRt->Release();  // 9b.
  g_probeRt = nullptr, g_probePending = false;
  g_tex = nullptr, g_sys = nullptr, g_sb = nullptr, g_dev = nullptr, g_dirty = true, g_strips.clear();
}

// 9b: how long the redraws take ([perf] once a menu visit's worst is known, every 10 s while it's open).
double g_worstMs = 0, g_lastMs = 0;
int g_redraws = 0, g_partial = 0;
DWORD g_perfAt = 0;

bool Upload(IDirect3DDevice9* dev) {
  if (!g_tex || !g_sys) {
    if (g_texFailed) return false;
    if (g_tex) g_tex->Release(), g_tex = nullptr;
    if (g_sys) g_sys->Release(), g_sys = nullptr;
    if (FAILED(dev->CreateTexture(g_w, g_h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_tex, nullptr)) || !g_tex ||
        FAILED(dev->CreateTexture(g_w, g_h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &g_sys, nullptr)) || !g_sys) {
      LOG_W("vrmenu", "couldn't make its %dx%d textures: VR SETTINGS isn't shown", g_w, g_h);
      if (g_tex) g_tex->Release();
      if (g_sys) g_sys->Release();
      g_texFailed = true, g_tex = nullptr, g_sys = nullptr;
      return false;
    }
    g_dirty = true;
  }
  if (!g_dirty && g_strips.empty()) return true;
  LARGE_INTEGER f, t0, t1;
  QueryPerformanceFrequency(&f), QueryPerformanceCounter(&t0);
  std::vector<Clip> parts;
  if (g_dirty) parts.push_back(Whole());
  else parts.swap(g_strips);
  for (const Clip& c : parts) {
    if (c.x1 <= c.x0 || c.y1 <= c.y0) continue;
    g_clip = c;
    Render();
    const RECT r{c.x0, c.y0, c.x1, c.y1};
    D3DLOCKED_RECT lr{};  // (Locking a part of a system-memory texture marks it dirty for UpdateTexture.)
    if (FAILED(g_sys->LockRect(0, &lr, &r, 0))) continue;
    for (int y = c.y0; y < c.y1; ++y)
      memcpy(static_cast<uint8_t*>(lr.pBits) + size_t(y - c.y0) * lr.Pitch, &g_px[(size_t(y) * g_w + c.x0) * 4], size_t(c.x1 - c.x0) * 4);
    g_sys->UnlockRect(0);
  }
  g_clip = Whole();
  dev->UpdateTexture(g_sys, g_tex);
  QueryPerformanceCounter(&t1);
  g_lastMs = double(t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart;
  g_worstMs = std::max(g_worstMs, g_lastMs), ++g_redraws, g_partial += g_dirty ? 0 : 1;
  g_dirty = false, g_strips.clear();
  return true;
}

// The picture over the whole back buffer, alpha-blended, with the game's own state put back after.
void DrawQuad(IDirect3DDevice9* dev, IDirect3DSurface9* bb, UINT bw, UINT bh) {
  if (!g_sb && FAILED(dev->CreateStateBlock(D3DSBT_ALL, &g_sb))) return;
  g_sb->Capture();
  IDirect3DSurface9 *oldRT = nullptr, *oldDS = nullptr;
  dev->GetRenderTarget(0, &oldRT);
  dev->GetDepthStencilSurface(&oldDS);
  render::RawSetRenderTarget(dev, 0, bb);  // Also sets the viewport to the whole back buffer.
  dev->SetDepthStencilSurface(nullptr);
  const bool began = SUCCEEDED(dev->BeginScene());
  render::RawSetVertexShader(dev, nullptr);
  dev->SetPixelShader(nullptr);
  const std::pair<D3DRENDERSTATETYPE, DWORD> rs[] = {
      {D3DRS_ZENABLE, FALSE}, {D3DRS_ZWRITEENABLE, FALSE}, {D3DRS_ALPHATESTENABLE, FALSE}, {D3DRS_ALPHABLENDENABLE, TRUE},
      {D3DRS_SRCBLEND, D3DBLEND_SRCALPHA}, {D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA}, {D3DRS_BLENDOP, D3DBLENDOP_ADD},
      {D3DRS_SEPARATEALPHABLENDENABLE, FALSE}, {D3DRS_CULLMODE, D3DCULL_NONE}, {D3DRS_FOGENABLE, FALSE}, {D3DRS_LIGHTING, FALSE},
      {D3DRS_STENCILENABLE, FALSE}, {D3DRS_SCISSORTESTENABLE, FALSE}, {D3DRS_COLORWRITEENABLE, 0x7}, {D3DRS_SRGBWRITEENABLE, FALSE},
      {D3DRS_FILLMODE, D3DFILL_SOLID}};
  for (const auto& [k, v] : rs) dev->SetRenderState(k, v);
  dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1), dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
  dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1), dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
  dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0), dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
  dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE), dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
  dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR), dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
  dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE), dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, 0);
  dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP), dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
  render::RawSetTexture(dev, 0, g_tex);
  render::RawSetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX1);
  struct V {
    float x, y, z, rhw, u, v;
  };
  const float w = float(bw) - 0.5f, h = float(bh) - 0.5f;
  const V quad[4] = {{-0.5f, -0.5f, 0, 1, 0, 0}, {w, -0.5f, 0, 1, 1, 0}, {-0.5f, h, 0, 1, 0, 1}, {w, h, 0, 1, 1, 1}};
  render::RawDrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, quad, sizeof(V));
  if (began) dev->EndScene();
  render::RawSetRenderTarget(dev, 0, oldRT);
  dev->SetDepthStencilSurface(oldDS);
  if (oldRT) oldRT->Release();
  if (oldDS) oldDS->Release();
  g_sb->Apply();
}

// A picture of the game's own frame under the entry (SCCTVR\menu_dump*.bmp, half size), once: to line the entry up with
// the main menu's own list.
void Dump(IDirect3DDevice9* dev, IDirect3DSurface9* bb, const D3DSURFACE_DESC& d, const wchar_t* name) {
  if (d.Format != D3DFMT_X8R8G8B8 && d.Format != D3DFMT_A8R8G8B8) return;
  IDirect3DSurface9* sys = nullptr;
  if (FAILED(dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) || !sys) return;
  D3DLOCKED_RECT lr{};
  if (SUCCEEDED(dev->GetRenderTargetData(bb, sys)) && SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
    const int w = static_cast<int>(d.Width / 2), h = static_cast<int>(d.Height / 2);
    std::vector<uint8_t> px(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
      for (int x = 0; x < w; ++x) memcpy(&px[(size_t(y) * w + x) * 4], static_cast<uint8_t*>(lr.pBits) + size_t(y) * 2 * lr.Pitch + x * 8, 4);
    sys->UnlockRect();
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof ih, ih.biWidth = w, ih.biHeight = -h, ih.biPlanes = 1, ih.biBitCount = 32, ih.biCompression = BI_RGB;
    fh.bfType = 0x4D42, fh.bfOffBits = sizeof fh + sizeof ih, fh.bfSize = fh.bfOffBits + static_cast<DWORD>(px.size());
    FILE* f = nullptr;
    if (!_wfopen_s(&f, (mod::DataDir() + L"\\" + name).c_str(), L"wb") && f) {
      fwrite(&fh, sizeof fh, 1, f), fwrite(&ih, sizeof ih, 1, f), fwrite(px.data(), 1, px.size(), f);
      fclose(f);
      LOG_I("vrmenu", "the menu's picture saved (%ls, %dx%d)", name, w, h);
    }
  }
  sys->Release();
}
bool g_dumpOpen = false;

}  // namespace

void OnDeviceLost() { Release(); }

void Draw(IDirect3DDevice9* dev) {
  auto cfg = mod::Cfg();
  // 9b (user: "VR settings appeared on the main menu but not in the pause menu"): also on the in-mission menus.
  const bool main = dev && cfg->GetBool("ui.vr_menu", true) && camera::InMainMenu() && camera::ScreenContext();
  const bool pause = dev && !main && cfg->GetBool("ui.vr_menu", true) && cfg->GetBool("ui.vr_menu_pause", true) && camera::InPauseMenu();
  menusound::SetListening(main);
  if (!main && !pause) {
    g_shown = false;
    return;
  }
  const DWORD now = GetTickCount();
  if (!g_shown || now - g_shownAt > 1000 || pause != g_pause) {  // A new menu moment (back from a mission, a pause): the entry, page closed.
    if (pause != g_pause) g_pause = pause, LOG_I("vrmenu", "on the %s menu", pause ? "in-mission (pause)" : "main");
    if (g_page != kClosed) Go(kClosed);
    g_menuSince = now, g_entryHover = false, g_dirty = true;
    g_buttons = -1, g_slot = kSlotHide, g_buttonFilter = {}, g_probeAt = 0;  // 9b: the game's buttons counted afresh.
    static bool installed = false;
    if (!installed) installed = true, menusound::Install();
  }
  g_shown = true, g_shownAt = now;
  if (dev != g_dev) Release(), g_dev = dev;

  IDirect3DSurface9* bb = nullptr;
  if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return;
  D3DSURFACE_DESC d{};
  bb->GetDesc(&d);
  static bool dumped = false, pauseDumped = false;
  if (!g_pause && !dumped && now - g_menuSince > 6000) dumped = true, Dump(dev, bb, d, L"menu_dump.bmp");
  // 9b: the pause menu's own picture once a session (pause_dump.bmp), to line the entry up with its list.
  if (g_pause && !pauseDumped && now - g_menuSince > 2500) pauseDumped = true, Dump(dev, bb, d, L"pause_dump.bmp");
  if (g_dumpOpen) g_dumpOpen = false, Dump(dev, bb, d, L"menu_dump_open.bmp");
  const int w = std::max(64, static_cast<int>(d.Width / 2)), h = std::max(36, static_cast<int>(d.Height / 2));
  if (w != g_w || h != g_h) {
    if (g_tex) g_tex->Release(), g_tex = nullptr;
    g_w = w, g_h = h, g_px.assign(size_t(w) * h * 4, 0), g_dirty = true, g_clip = Whole();
    g_letters.clear(), g_widths.clear(), g_strips.clear();  // Lettering was scaled for the old size.
  }
  static unsigned gen = 0;
  if (mod::CfgGeneration() != gen) gen = mod::CfgGeneration(), g_dirty = true;  // Settings changed (here or elsewhere).
  if (g_flashUntil && now >= g_flashUntil) g_flashUntil = 0, g_flashRow = -1, g_dirty = true;
  Probe(dev, bb, d, now);  // 9b: the game's buttons counted from its picture (before the mod draws over it).
  if (Upload(dev)) DrawQuad(dev, bb, d.Width, d.Height);
  if (g_redraws && now - g_perfAt > 10000) {  // 9b: what the redraws cost (a hover should be well under a millisecond).
    LOG_I("perf", "VR SETTINGS: %d redraws (%d of only the changed rows), worst %.2f ms, last %.2f ms", g_redraws, g_partial, g_worstMs, g_lastMs);
    g_perfAt = now, g_redraws = g_partial = 0, g_worstMs = 0;
  }
  bb->Release();
}

bool Shown() { return g_shown && GetTickCount() - g_shownAt < 500; }
bool IsOpen() { return Shown() && g_page != kClosed; }

bool Point(bool onScreen, double u, double v) {
  if (!Shown()) return false;
  g_u = u, g_v = v;
  if (g_page == kClosed) {
    const EntryBox e = Entry();
    const bool on = onScreen && e.u1 > e.u0 && u >= e.u0 && u <= e.u1 && v >= e.v0 && v <= e.v1;
    if (on != g_entryHover) {
      g_entryHover = on;
      g_strips.push_back(StripOf(e.u0, e.v0, e.u1, e.v1));  // 9b: only the entry drawn again.
      if (on) menusound::Play(menusound::kHover);
    }
    return on;
  }
  if (g_dirty) g_rowCount = static_cast<int>(BuildRows(g_page).size());  // (Else as last drawn.)
  const int rows = g_rowCount;
  const int row = onScreen ? RowAt(PageLayout(g_page), rows, u, v) : -1;
  if (row != g_hover) {
    RedrawRow(g_hover), RedrawRow(row), RedrawHelp();  // 9b: the two rows and the help, not the page.
    g_hover = row;
    if (row >= 0) menusound::Play(menusound::kHover);
  }
  return true;
}

void Select() {
  if (!Shown()) return;
  if (g_page == kClosed) {
    if (!g_entryHover) return;
    menusound::Play(menusound::kSelect);
    static bool once = false;
    if (!once) once = true, g_dumpOpen = true;  // The game's main menu as it is under the entry, for lining it up.
    Go(kMain);
    return;
  }
  std::vector<Row> rows = BuildRows(g_page);
  if (g_hover < 0 || g_hover >= static_cast<int>(rows.size())) return;
  Row& r = rows[g_hover];
  int dir = 1;
  const ListLayout l = PageLayout(g_page);
  if (r.kind == Row::kSlider && g_u >= l.x1 - ValueW()) dir = g_u < l.x1 - ValueW() / 2 ? -1 : 1;
  menusound::Play(menusound::kSelect);
  r.act(dir);
  g_dirty = true;
}

void Back() {
  if (!IsOpen()) return;
  menusound::Play(menusound::kSelect);
  Go(g_page == kMain ? kClosed : kMain);
}

}  // namespace scctvr::vrmenu
