// SCCT-VR Hand Tool (8h; user: "build a custom tool so I could control the hands and how they wrap around guns and
// items ... something outside of the actual game itself"). A small desktop window, run beside the game: pick an item
// and move sliders for how closed each finger is round it, where the item sits in the hand and how it's turned. Each
// change goes straight into the mod's user.json (written whole and swapped in, so the game never reads half a file);
// the mod reloads that file while the game runs (every 0.25 s), so the hands change in the headset as the slider moves.
// The in-game adjustment (hold X, tap X) writes the same settings; the window reads them back when the file changes.
// Plain Win32, no other files needed. It never touches the game itself - only the mod's settings file.
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <commctrl.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "shell32.lib")
// Windows' current look for the sliders and buttons (common controls 6).
#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {

constexpr double kPi = 3.14159265358979323846;

// --- Settings files (user.json, overrides; defaults.json, the mod's defaults) -------------------------------------

std::wstring g_dir, g_userPath, g_defaultsPath;
std::string g_defaultsText;
FILETIME g_userTime{};

bool ReadFile(const std::wstring& path, std::string& out) {
  out.clear();
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"rb") || !f) return false;
  char buf[8192];
  for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) out.append(buf, n);
  fclose(f);
  return true;
}

FILETIME WriteTimeOf(const std::wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA d{};
  GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d);
  return d.ftLastWriteTime;
}

// The value text after "key": in a settings file (empty if the key isn't there).
std::string FindValue(const std::string& text, const std::string& key) {
  const std::string quoted = "\"" + key + "\"";
  for (size_t at = text.find(quoted); at != std::string::npos; at = text.find(quoted, at + 1)) {
    size_t i = at + quoted.size();
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
    if (i >= text.size() || text[i] != ':') continue;  // A value that happens to be this text, not a key.
    ++i;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
    const size_t end = text.find_first_of(",\r\n}", i);
    std::string v = text.substr(i, end == std::string::npos ? std::string::npos : end - i);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
    return v;
  }
  return {};
}

// Sets "key": value in a settings file's text, keeping everything else as it was.
void SetValue(std::string& text, const std::string& key, const std::string& value) {
  const std::string quoted = "\"" + key + "\"";
  for (size_t at = text.find(quoted); at != std::string::npos; at = text.find(quoted, at + 1)) {
    size_t colon = at + quoted.size();
    while (colon < text.size() && (text[colon] == ' ' || text[colon] == '\t')) ++colon;
    if (colon >= text.size() || text[colon] != ':') continue;
    const size_t end = text.find_first_of(",\r\n}", colon);
    if (end == std::string::npos) return;
    text.replace(colon + 1, end - colon - 1, " " + value);
    return;
  }
  const size_t close = text.rfind('}');
  if (close == std::string::npos) return;
  const size_t last = close ? text.find_last_not_of(" \t\r\n", close - 1) : std::string::npos;
  const bool empty = last == std::string::npos || text[last] == '{';
  const std::string nl = text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
  text.insert(last == std::string::npos ? close : last + 1, std::string(empty ? "" : ",") + nl + "  " + quoted + ": " + value);
}

double Number(const std::string& v, double fallback) {
  if (v.empty()) return fallback;
  char* end = nullptr;
  const double d = strtod(v.c_str(), &end);
  return end == v.c_str() ? fallback : d;
}

// A setting as the mod sees it: user.json, else defaults.json, else `fallback`.
double Get(const std::string& userText, const std::string& key, double fallback) {
  const std::string u = FindValue(userText, key);
  if (!u.empty()) return Number(u, fallback);
  return Number(FindValue(g_defaultsText, key), fallback);
}

// Writes the changed settings: the whole file to a side file, then swapped in (the game reads it at any moment).
bool WriteSettings(const std::map<std::string, std::string>& changes) {
  static std::mutex m;  // 8h: the window and the 3D editor both write it.
  std::lock_guard<std::mutex> lock(m);
  for (int attempt = 0; attempt < 5; ++attempt) {
    std::string text;
    if (!ReadFile(g_userPath, text) || text.find('{') == std::string::npos) text = "{\n}\n";
    for (const auto& [k, v] : changes) SetValue(text, k, v);
    const std::wstring tmp = g_userPath + L".handtool";
    FILE* f = nullptr;
    if (!_wfopen_s(&f, tmp.c_str(), L"wb") && f) {
      const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
      fclose(f);
      if (ok && MoveFileExW(tmp.c_str(), g_userPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        g_userTime = WriteTimeOf(g_userPath);
        return true;
      }
    }
    Sleep(30);  // The game was reading it: try again.
  }
  return false;
}

// --- Items ------------------------------------------------------------------------------------------------------

enum Kind { kGun, kMag, kFront, kKnife };
struct Item {
  const wchar_t* name;
  Kind kind;
  const char* job;  // body.curl_<job>, body.finger_<job>_*
  const char* gun;  // weapons.adjust_<gun>_*, weapons.mag_adjust_<gun>_*
  const wchar_t* note;
};
const Item kItems[] = {
    {L"Pistol (the hand holding it)", kGun, "pistol", "pistol", L"The index finger is where it rests; the trigger still pulls it in."},
    {L"SC-20K (the hand holding it)", kGun, "rifle", "rifle", L"The index finger is where it rests; the trigger still pulls it in."},
    {L"SC-20K front grip (your other hand)", kFront, "front", "rifle",
     L"Place: save the front hand once in the game first (hold X, put the hand on the front, tap X)."},
    {L"Magazine for the pistol", kMag, "mag", "pistol", L"Finger settings are shared by both magazines."},
    {L"Magazine for the SC-20K", kMag, "mag", "rifle", L"Finger settings are shared by both magazines."},
    {L"Knife", kKnife, "knife", "", L""},
};
constexpr int kItemCount = sizeof kItems / sizeof kItems[0];

const char* const kFingerKeys[4] = {"thumb", "index", "middle", "ring"};
const char* const kAxes[3] = {"x", "y", "z"};

std::string CurlKey(const Item& it) { return std::string("body.curl_") + it.job; }
std::string FingerKey(const Item& it, int f) { return std::string("body.finger_") + it.job + "_" + kFingerKeys[f]; }
std::string PosKey(const Item& it, int a) {
  switch (it.kind) {
    case kGun: return std::string("weapons.adjust_") + it.gun + "_" + kAxes[a];
    case kMag: return std::string("weapons.mag_adjust_") + it.gun + "_" + kAxes[a];
    case kFront: return std::string("weapons.support_") + kAxes[a];
    default: {
      const char* const knife[3] = {"body.knife_right_cm", "body.knife_up_cm", "body.knife_back_cm"};
      return knife[a];
    }
  }
}
std::string QuatKey(const Item& it, int c) {  // c: 0 qx, 1 qy, 2 qz, 3 qw
  const char* const q[4] = {"qx", "qy", "qz", "qw"};
  switch (it.kind) {
    case kGun: return std::string("weapons.adjust_") + it.gun + "_" + q[c];
    case kMag: return std::string("weapons.mag_adjust_") + it.gun + "_" + q[c];
    case kFront: return std::string("weapons.support_") + q[c];
    default: return std::string("body.knife_adjust_") + q[c];
  }
}
std::vector<std::string> ItemKeys(const Item& it) {
  std::vector<std::string> k{CurlKey(it)};
  for (int f = 0; f < 4; ++f) k.push_back(FingerKey(it, f));
  for (int a = 0; a < 3; ++a) k.push_back(PosKey(it, a));
  for (int c = 0; c < 4; ++c) k.push_back(QuatKey(it, c));
  if (it.kind == kFront) k.push_back("weapons.support_saved");
  return k;
}

// Turns: the item's turn as tilt (about its right axis), turn (about up) and roll (about forward), in that frame
// (+X right, +Y up, +Z back): q = turn(Y) * tilt(X) * roll(Z).
struct Quat {
  double x, y, z, w;
};
Quat Mul(const Quat& a, const Quat& b) {
  return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
          a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
Quat FromAngles(double tiltDeg, double turnDeg, double rollDeg) {
  const double p = tiltDeg * kPi / 360, y = turnDeg * kPi / 360, r = rollDeg * kPi / 360;
  return Mul(Mul({0, std::sin(y), 0, std::cos(y)}, {std::sin(p), 0, 0, std::cos(p)}), {0, 0, std::sin(r), std::cos(r)});
}
void ToAngles(Quat q, double& tilt, double& turn, double& roll) {
  const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
  if (n < 1e-9) q = {0, 0, 0, 1};
  else q = {q.x / n, q.y / n, q.z / n, q.w / n};
  const double m02 = 2 * (q.x * q.z + q.y * q.w), m22 = 1 - 2 * (q.x * q.x + q.y * q.y);
  const double m10 = 2 * (q.x * q.y + q.z * q.w), m11 = 1 - 2 * (q.x * q.x + q.z * q.z), m12 = 2 * (q.y * q.z - q.x * q.w);
  tilt = std::asin(std::clamp(-m12, -1.0, 1.0)) * 180 / kPi;
  turn = std::atan2(m02, m22) * 180 / kPi;
  roll = std::atan2(m10, m11) * 180 / kPi;
}

// --- Window -----------------------------------------------------------------------------------------------------

enum RowType { kCurl, kFinger, kPos, kAngle };
struct Row {
  RowType type;
  int index;
  const wchar_t* label;
  double min, max, step;
  HWND bar = nullptr, value = nullptr, autoBox = nullptr;
  double v = 0;
  bool isAuto = false;
};
Row g_rows[] = {
    {kCurl, 0, L"Whole hand", 0, 100, 1},
    {kFinger, 0, L"Thumb", 0, 100, 1},
    {kFinger, 1, L"Index finger", 0, 100, 1},
    {kFinger, 2, L"Middle finger", 0, 100, 1},
    {kFinger, 3, L"Ring + little", 0, 100, 1},
    {kPos, 0, L"Right (+) / left (-)", -30, 30, 0.1},
    {kPos, 1, L"Up (+) / down (-)", -30, 30, 0.1},
    {kPos, 2, L"Back (+) / forward (-)", -30, 30, 0.1},
    {kAngle, 0, L"Tilt (nose up/down)", -180, 180, 0.5},
    {kAngle, 1, L"Turn (left/right)", -180, 180, 0.5},
    {kAngle, 2, L"Roll (twist)", -180, 180, 0.5},
};
constexpr int kRowCount = sizeof g_rows / sizeof g_rows[0];

enum { kIdItem = 100, kIdUndo = 500, kIdReset, kIdEditor, kIdBar = 1000, kIdAuto = 2000, kTimerFlush = 1, kTimerWatch = 2 };

HWND g_wnd, g_itemBox, g_note, g_status, g_frontWarn;
HFONT g_font, g_bold;
int g_item = 0;
double g_scale = 1;
std::map<std::string, std::string> g_pending;  // Changes waiting for the next write (every 60 ms while sliding).
std::map<std::string, std::string> g_undo;     // The item's settings as they were when it was picked.
bool g_dragging = false;

int S(int px) { return static_cast<int>(px * g_scale + 0.5); }

std::string Fmt(double v, int decimals) {
  char b[32];
  snprintf(b, sizeof b, "%.*f", decimals, v);
  return b;
}

void SetStatus(const std::wstring& s) { SetWindowTextW(g_status, s.c_str()); }

void ShowValue(Row& r) {
  wchar_t b[32];
  if (r.isAuto) wcscpy_s(b, L"auto");
  else if (r.type == kPos) swprintf_s(b, L"%+.1f cm", r.v);
  else if (r.type == kAngle) swprintf_s(b, L"%+.1f\u00B0", r.v);
  else swprintf_s(b, L"%.0f%% closed", r.v);
  SetWindowTextW(r.value, b);
}

int ToTicks(const Row& r, double v) { return static_cast<int>(std::lround((std::clamp(v, r.min, r.max) - r.min) / r.step)); }

bool FrontUnsaved(const std::string& userText) { return kItems[g_item].kind == kFront && Get(userText, "weapons.support_saved", 0) < 0.5; }

// Fills the sliders from the settings for the picked item.
void LoadItem(bool resetUndo) {
  const Item& it = kItems[g_item];
  std::string user;
  ReadFile(g_userPath, user);
  double angles[3];
  ToAngles({Get(user, QuatKey(it, 0), 0), Get(user, QuatKey(it, 1), 0), Get(user, QuatKey(it, 2), 0), Get(user, QuatKey(it, 3), 1)}, angles[0],
           angles[1], angles[2]);
  const bool noPlace = FrontUnsaved(user);
  for (Row& r : g_rows) {
    double v = 0;
    r.isAuto = false;
    if (r.type == kCurl || r.type == kFinger) {
      const double c = Get(user, r.type == kCurl ? CurlKey(it) : FingerKey(it, r.index), -1);
      r.isAuto = c < 0;
      v = r.isAuto ? 80 : c * 100;
    } else if (r.type == kPos) {
      v = Get(user, PosKey(it, r.index), it.kind == kKnife && r.index == 2 ? 10 : 0);
    } else {
      v = angles[r.index];
    }
    r.v = v;
    SendMessageW(r.bar, TBM_SETPOS, TRUE, ToTicks(r, v));
    if (r.autoBox) SendMessageW(r.autoBox, BM_SETCHECK, r.isAuto ? BST_CHECKED : BST_UNCHECKED, 0);
    EnableWindow(r.bar, !r.isAuto && !((r.type == kPos || r.type == kAngle) && noPlace));
    ShowValue(r);
  }
  ShowWindow(g_frontWarn, noPlace ? SW_SHOW : SW_HIDE);
  SetWindowTextW(g_note, it.note);
  if (resetUndo) {
    g_undo.clear();
    for (const std::string& k : ItemKeys(it)) {
      const std::string v = FindValue(user, k);
      g_undo[k] = v.empty() ? FindValue(g_defaultsText, k) : v;
    }
  }
}

// Queues the setting(s) behind one row.
void QueueRow(const Row& r) {
  const Item& it = kItems[g_item];
  if (r.type == kCurl || r.type == kFinger) {
    g_pending[r.type == kCurl ? CurlKey(it) : FingerKey(it, r.index)] = r.isAuto ? "-1" : Fmt(r.v / 100, 3);
  } else if (r.type == kPos) {
    g_pending[PosKey(it, r.index)] = Fmt(r.v, 4);
    if (it.kind == kFront) g_pending["weapons.support_saved"] = "1";
  } else {
    double a[3] = {0, 0, 0};
    for (const Row& o : g_rows)
      if (o.type == kAngle) a[o.index] = o.v;
    const Quat q = FromAngles(a[0], a[1], a[2]);
    const double c[4] = {q.x, q.y, q.z, q.w};
    for (int i = 0; i < 4; ++i) g_pending[QuatKey(it, i)] = Fmt(c[i], 5);
    if (it.kind == kFront) g_pending["weapons.support_saved"] = "1";
  }
}

void Flush() {
  if (g_pending.empty()) return;
  if (WriteSettings(g_pending)) {
    SetStatus(L"Saved - the game shows it straight away (hold the item in the game to see it).");
    g_pending.clear();
  } else {
    SetStatus(L"Couldn't save just now (the file was busy) - trying again...");
  }
}

void Build(HWND w) {
  const int x0 = S(16), labelW = S(170), barW = S(330), valueW = S(110), autoW = S(60), rowH = S(34);
  int y = S(14);
  auto text = [&](const wchar_t* s, int x, int yy, int ww, int hh, HFONT f, DWORD style = 0) {
    HWND h = CreateWindowExW(0, L"STATIC", s, WS_CHILD | WS_VISIBLE | style, x, yy, ww, hh, w, nullptr, nullptr, nullptr);
    SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
    return h;
  };
  {  // 8h: the 3D editor (in the web browser, on this computer).
    HWND b = CreateWindowExW(0, L"BUTTON", L"Open 3D editor (see the models and place hands and items)", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                             x0, y, labelW + barW + valueW + autoW, S(36), w, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdEditor)), nullptr, nullptr);
    SendMessageW(b, WM_SETFONT, reinterpret_cast<WPARAM>(g_bold), TRUE);
    y += S(48);
  }
  text(L"Item in your hand:", x0, y + S(4), labelW, S(22), g_bold);
  g_itemBox = CreateWindowExW(0, WC_COMBOBOXW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, x0 + labelW, y, barW + valueW,
                              S(300), w, reinterpret_cast<HMENU>(kIdItem), nullptr, nullptr);
  SendMessageW(g_itemBox, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
  for (const Item& it : kItems) SendMessageW(g_itemBox, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(it.name));
  SendMessageW(g_itemBox, CB_SETCURSEL, 0, 0);
  y += S(36);
  g_note = text(L"", x0, y, labelW + barW + valueW + autoW, S(22), g_font);
  y += S(28);
  const wchar_t* heading[4] = {L"How closed each finger is (untick auto to set it)", nullptr, L"Where the item sits in your hand",
                               L"How the item is turned in your hand"};
  for (int i = 0; i < kRowCount; ++i) {
    Row& r = g_rows[i];
    const bool first = i == 0 || g_rows[i - 1].type != r.type;
    const int h = r.type == kCurl ? 0 : r.type == kFinger ? 1 : r.type == kPos ? 2 : 3;
    if (first && heading[h]) {
      y += S(6);
      text(heading[h], x0, y, labelW + barW + valueW + autoW, S(22), g_bold);
      y += S(26);
      if (h == 2) {
        g_frontWarn = text(L"Save the front hand once in the game first (hold X, hand on the front, tap X) - then fine-tune it here.", x0, y,
                           labelW + barW + valueW + autoW, S(22), g_font);
        y += S(24);
      }
    }
    text(r.label, x0, y + S(6), labelW, S(22), g_font);
    r.bar = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_HORZ | TBS_NOTICKS, x0 + labelW, y, barW, S(30), w,
                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBar + i)), nullptr, nullptr);
    SendMessageW(r.bar, TBM_SETRANGEMIN, FALSE, 0);
    SendMessageW(r.bar, TBM_SETRANGEMAX, TRUE, ToTicks(r, r.max));
    SendMessageW(r.bar, TBM_SETLINESIZE, 0, 1);
    SendMessageW(r.bar, TBM_SETPAGESIZE, 0, r.type == kPos ? 10 : r.type == kAngle ? 10 : 5);
    r.value = text(L"", x0 + labelW + barW + S(8), y + S(6), valueW - S(8), S(22), g_font);
    if (r.type == kCurl || r.type == kFinger) {
      r.autoBox = CreateWindowExW(0, L"BUTTON", L"auto", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, x0 + labelW + barW + valueW, y + S(4),
                                  autoW, S(24), w, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdAuto + i)), nullptr, nullptr);
      SendMessageW(r.autoBox, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
    }
    y += rowH;
  }
  y += S(10);
  auto button = [&](const wchar_t* s, int id, int x) {
    HWND h = CreateWindowExW(0, L"BUTTON", s, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, x, y, S(250), S(32), w,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
    SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
  };
  button(L"Undo my changes to this item", kIdUndo, x0);
  button(L"Reset this item to the default", kIdReset, x0 + S(266));
  y += S(44);
  g_status = text(L"Changes save as you move a slider; the game picks them up while it runs.", x0, y, labelW + barW + valueW + autoW, S(22), g_font);
  y += S(34);
  RECT rc{0, 0, x0 * 2 + labelW + barW + valueW + autoW, y};
  AdjustWindowRect(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
  SetWindowPos(w, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER);
}

void OpenEditor();  // 8h, below.

LRESULT CALLBACK WndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CREATE:
      g_wnd = w;
      Build(w);
      LoadItem(true);
      SetTimer(w, kTimerFlush, 60, nullptr);
      SetTimer(w, kTimerWatch, 500, nullptr);
      return 0;
    case WM_HSCROLL: {
      const int id = GetDlgCtrlID(reinterpret_cast<HWND>(lp));
      if (id < kIdBar || id >= kIdBar + kRowCount) break;
      Row& r = g_rows[id - kIdBar];
      g_dragging = LOWORD(wp) == TB_THUMBTRACK;
      const int ticks = static_cast<int>(SendMessageW(r.bar, TBM_GETPOS, 0, 0));
      r.v = r.min + ticks * r.step;
      ShowValue(r);
      QueueRow(r);
      return 0;
    }
    case WM_COMMAND: {
      const int id = LOWORD(wp);
      if (id == kIdItem && HIWORD(wp) == CBN_SELCHANGE) {
        Flush();
        g_item = static_cast<int>(SendMessageW(g_itemBox, CB_GETCURSEL, 0, 0));
        LoadItem(true);
        SetStatus(L"Changes save as you move a slider; the game picks them up while it runs.");
      } else if (id >= kIdAuto && id < kIdAuto + kRowCount) {
        Row& r = g_rows[id - kIdAuto];
        r.isAuto = SendMessageW(r.autoBox, BM_GETCHECK, 0, 0) == BST_CHECKED;
        EnableWindow(r.bar, !r.isAuto);
        ShowValue(r);
        QueueRow(r);
      } else if (id == kIdEditor) {
        OpenEditor();
      } else if (id == kIdUndo || id == kIdReset) {
        g_pending.clear();
        std::map<std::string, std::string> put;
        for (const std::string& k : ItemKeys(kItems[g_item])) {
          std::string v = id == kIdUndo ? g_undo[k] : FindValue(g_defaultsText, k);
          if (!v.empty()) put[k] = v;
        }
        if (WriteSettings(put)) {
          LoadItem(id == kIdReset);
          SetStatus(id == kIdUndo ? L"Put back as it was when you picked this item." : L"This item is back to the mod's default.");
        } else {
          SetStatus(L"Couldn't save just now (the file was busy) - try again.");
        }
      }
      return 0;
    }
    case WM_TIMER:
      if (wp == kTimerFlush) Flush();
      if (wp == kTimerWatch && g_pending.empty() && !g_dragging) {
        // Saved from the game (the in-game adjustment) or by hand: show it.
        const FILETIME t = WriteTimeOf(g_userPath);
        if (CompareFileTime(&t, &g_userTime) != 0) {
          g_userTime = t;
          LoadItem(false);
          SetStatus(L"Updated from the game's settings file.");
        }
      }
      return 0;
    case WM_CTLCOLORSTATIC:
      if (reinterpret_cast<HWND>(lp) == g_frontWarn) {
        SetTextColor(reinterpret_cast<HDC>(wp), RGB(170, 60, 0));
        SetBkMode(reinterpret_cast<HDC>(wp), TRANSPARENT);
        return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));
      }
      break;
    case WM_CLOSE:
      Flush();
      DestroyWindow(w);
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(w, msg, wp, lp);
}

// The mod's settings folder: this program's own folder when it's installed there (System\SCCTVR), else the usual
// Ubisoft Connect install.
bool FindSettings() {
  wchar_t exe[MAX_PATH];
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring dir = exe;
  dir = dir.substr(0, dir.find_last_of(L"\\/"));
  const std::wstring tries[] = {dir, dir + L"\\SCCTVR",
                                L"C:\\Program Files (x86)\\Ubisoft\\Ubisoft Game Launcher\\games\\Splinter Cell Chaos Theory\\System\\SCCTVR"};
  for (const std::wstring& d : tries)
    if (GetFileAttributesW((d + L"\\defaults.json").c_str()) != INVALID_FILE_ATTRIBUTES) {
      g_dir = d, g_userPath = d + L"\\user.json", g_defaultsPath = d + L"\\defaults.json";
      return true;
    }
  return false;
}

// --- 8h: the 3D hand editor (editor.html, beside this program), served on this computer only (127.0.0.1) ----------
// GET /             the editor page
// GET /api/models   the captured models (SCCTVR\models\*.json), by name
// GET /api/model?name=..   one of them
// GET /api/settings {"user": user.json, "defaults": defaults.json}
// GET /api/status   the last capture's message and time
// POST /api/set     "key=value" lines into user.json (hand settings only)
// POST /api/capture asks the game for a capture (diag.capture_models + 1)
int g_port = 0;
bool g_noBrowser = false;  // --no-browser: serve only (testing).

std::string Utf8(const std::wstring& w) {
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
  std::string s(n > 0 ? n - 1 : 0, '\0');
  if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
  return s;
}
std::wstring Wide(const std::string& s) {
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
  std::wstring w(n > 0 ? n - 1 : 0, L'\0');
  if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
  return w;
}
std::string NoBom(std::string s) {
  if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF && static_cast<unsigned char>(s[1]) == 0xBB && static_cast<unsigned char>(s[2]) == 0xBF)
    s.erase(0, 3);
  return s;
}
std::string UrlDecode(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '+') o += ' ';
    else if (s[i] == '%' && i + 2 < s.size()) o += static_cast<char>(strtol(s.substr(i + 1, 2).c_str(), nullptr, 16)), i += 2;
    else o += s[i];
  }
  return o;
}
std::string JsonStr(const std::string& s) {
  std::string o = "\"";
  for (char c : s) {
    if (c == '"' || c == '\\') o += '\\', o += c;
    else if (static_cast<unsigned char>(c) < 32) o += ' ';
    else o += c;
  }
  return o + "\"";
}
bool SafeName(const std::string& n) {
  return !n.empty() && n.find("..") == std::string::npos && n.find_first_of("/\\:*?\"<>|") == std::string::npos;
}


bool WriteSettingsLocked(const std::map<std::string, std::string>& changes) {

  return WriteSettings(changes);
}

void Reply(SOCKET s, int code, const char* type, const std::string& body) {
  char head[256];
  snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
           code, code == 200 ? "OK" : code == 404 ? "Not Found" : "Error", type, body.size());
  const std::string all = head + body;
  for (size_t sent = 0; sent < all.size();) {
    const int n = send(s, all.data() + sent, static_cast<int>(std::min<size_t>(all.size() - sent, 1 << 16)), 0);
    if (n <= 0) break;
    sent += n;
  }
}

void Handle(SOCKET s) {
  std::string req;
  char buf[8192];
  size_t headerEnd = std::string::npos, need = 0;
  for (;;) {
    const int n = recv(s, buf, sizeof buf, 0);
    if (n <= 0) break;
    req.append(buf, n);
    if (headerEnd == std::string::npos && (headerEnd = req.find("\r\n\r\n")) != std::string::npos) {
      const size_t cl = req.find("Content-Length:");
      need = cl != std::string::npos && cl < headerEnd ? strtoul(req.c_str() + cl + 15, nullptr, 10) : 0;
    }
    if (headerEnd != std::string::npos && req.size() >= headerEnd + 4 + need) break;
    if (req.size() > (8u << 20)) break;
  }
  if (headerEnd == std::string::npos) return;
  const size_t sp1 = req.find(' '), sp2 = sp1 == std::string::npos ? std::string::npos : req.find(' ', sp1 + 1);
  if (sp2 == std::string::npos) return;
  const std::string method = req.substr(0, sp1), target = req.substr(sp1 + 1, sp2 - sp1 - 1);
  const size_t qm = target.find('?');
  const std::string path = target.substr(0, qm), query = qm != std::string::npos ? target.substr(qm + 1) : "";
  const std::string body = req.size() >= headerEnd + 4 ? req.substr(headerEnd + 4, need) : "";
  // Only pages from this computer's own editor (a web page elsewhere can't use it to change the settings).
  const size_t host = req.find("\r\nHost: ");
  if (host == std::string::npos || req.compare(host + 8, 10, "127.0.0.1:") != 0) return Reply(s, 403, "text/plain", "forbidden");
  const std::wstring models = g_dir + L"\\models";
  std::string text;
  if (path == "/" || path == "/index.html") {
    if (!ReadFile(g_dir + L"\\editor.html", text)) return Reply(s, 404, "text/plain", "editor.html is missing - install the mod again");
    return Reply(s, 200, "text/html; charset=utf-8", text);
  }
  if (path == "/api/models") {
    std::string out = "[";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((models + L"\\*.json").c_str(), &fd);
    for (bool more = h != INVALID_HANDLE_VALUE; more; more = FindNextFileW(h, &fd) != 0) {
      std::wstring n = fd.cFileName;
      n = n.substr(0, n.size() - 5);
      out += (out.size() > 1 ? "," : "") + JsonStr(Utf8(n));
    }
    if (h != INVALID_HANDLE_VALUE) FindClose(h);
    return Reply(s, 200, "application/json", out + "]");
  }
  if (path == "/api/model") {
    const std::string name = UrlDecode(query.rfind("name=", 0) == 0 ? query.substr(5) : "");
    if (!SafeName(name) || !ReadFile(models + L"\\" + Wide(name) + L".json", text)) return Reply(s, 404, "text/plain", "no such model");
    return Reply(s, 200, "application/json", NoBom(text));
  }
  if (path == "/api/settings") {
    std::string user, defs;
    ReadFile(g_userPath, user), ReadFile(g_defaultsPath, defs);
    user = NoBom(user), defs = NoBom(defs);
    if (user.find('{') == std::string::npos) user = "{}";
    if (defs.find('{') == std::string::npos) defs = "{}";
    return Reply(s, 200, "application/json", "{\"user\":" + user + ",\"defaults\":" + defs + "}");
  }
  if (path == "/api/status") {
    ReadFile(models + L"\\last_capture.txt", text);
    const FILETIME t = WriteTimeOf(models + L"\\last_capture.txt");
    char tb[64];
    snprintf(tb, sizeof tb, "%llu", (static_cast<unsigned long long>(t.dwHighDateTime) << 32) | t.dwLowDateTime);
    return Reply(s, 200, "application/json", std::string("{\"time\":\"") + tb + "\",\"text\":" + JsonStr(text) + "}");
  }
  if (path == "/api/set" && method == "POST") {
    std::map<std::string, std::string> changes;
    size_t at = 0;
    while (at < body.size()) {
      size_t end = body.find('\n', at);
      if (end == std::string::npos) end = body.size();
      const std::string line = body.substr(at, end - at);
      at = end + 1;
      const size_t eq = line.find('=');
      if (eq == std::string::npos) continue;
      const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
      char* e = nullptr;
      strtod(v.c_str(), &e);
      // Only the hand settings, and only numbers.
      const bool lockKey = k.rfind("body.lock_", 0) == 0 || k == "comfort.lock_ease_s";
      const bool allowed = k.rfind("weapons.adjust_", 0) == 0 || k.rfind("input.throw_adjust_", 0) == 0 || k.rfind("body.finger_", 0) == 0 || k.rfind("body.pose_", 0) == 0 || k.rfind("weapons.support_", 0) == 0 || k.rfind("weapons.mag_adjust_", 0) == 0 || k.rfind("body.knife_hand_", 0) == 0 || k.rfind("body.hand_offset_", 0) == 0 || k == "body.pinky_spread_deg" || lockKey;  // 9b: the empty hands' place on the controller, the little finger's spread; 8k: body.pose_ (finger joints); 8l: the rifle's front hand; 8n: a magazine
      if (k == "body.lock_mode" && (v == "anchor" || v == "animation")) {  // The lock-on mode (a string in the file).
        changes[k] = "\"" + v + "\"";
        continue;
      }
      if (lockKey && (v == "true" || v == "false") && k.find_first_of("\"\\ ") == std::string::npos) {  // The lock-on switches.
        changes[k] = v;
        continue;
      }
      if (allowed && !v.empty() && e && *e == '\0' && k.find_first_of("\"\\ ") == std::string::npos) changes[k] = v;
    }
    if (!changes.empty() && !WriteSettingsLocked(changes)) return Reply(s, 500, "text/plain", "user.json is busy");
    return Reply(s, 200, "text/plain", "ok");
  }
  if (path == "/api/capture" && method == "POST") {
    ReadFile(g_userPath, text);
    const double n = Get(text, "diag.capture_models", 0) + 1;
    if (!WriteSettingsLocked({{"diag.capture_models", Fmt(n, 0)}})) return Reply(s, 500, "text/plain", "user.json is busy");
    return Reply(s, 200, "text/plain", "ok");
  }
  Reply(s, 404, "text/plain", "not found");
}

DWORD WINAPI Serve(void* listener) {
  const SOCKET l = reinterpret_cast<SOCKET>(listener);
  for (;;) {
    const SOCKET c = accept(l, nullptr, nullptr);
    if (c == INVALID_SOCKET) break;
    Handle(c);
    shutdown(c, SD_BOTH);
    closesocket(c);
  }
  return 0;
}

bool StartServer() {
  if (g_port) return true;
  WSADATA w;
  if (WSAStartup(MAKEWORD(2, 2), &w)) return false;
  const SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (l == INVALID_SOCKET) return false;
  for (int port = 47821; port < 47841; ++port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<u_short>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(l, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && listen(l, 8) == 0) {
      g_port = port;
      CloseHandle(CreateThread(nullptr, 0, Serve, reinterpret_cast<void*>(l), 0, nullptr));
      return true;
    }
  }
  closesocket(l);
  return false;
}

void OpenEditor() {
  if (!StartServer()) {
    MessageBoxW(g_wnd, L"Couldn't start the editor on this computer (no free port).", L"SCCT-VR Hand Tool", MB_ICONERROR);
    return;
  }
  wchar_t url[64];
  swprintf_s(url, L"http://127.0.0.1:%d/", g_port);
  if (!g_noBrowser) ShellExecuteW(g_wnd, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmd, int show) {
  g_noBrowser = cmd && wcsstr(cmd, L"--no-browser");
  SetProcessDPIAware();
  if (!FindSettings()) {
    MessageBoxW(nullptr,
                L"Couldn't find the SCCT-VR settings (defaults.json).\n\nRun this from the game's System\\SCCTVR folder, where the mod's "
                L"installer puts it.",
                L"SCCT-VR Hand Tool", MB_ICONERROR);
    return 1;
  }
  ReadFile(g_defaultsPath, g_defaultsText);
  g_userTime = WriteTimeOf(g_userPath);
  INITCOMMONCONTROLSEX icc{sizeof icc, ICC_BAR_CLASSES | ICC_STANDARD_CLASSES};
  InitCommonControlsEx(&icc);
  HDC dc = GetDC(nullptr);
  const int dpi = GetDeviceCaps(dc, LOGPIXELSY);
  ReleaseDC(nullptr, dc);
  g_scale = dpi / 96.0;
  g_font = CreateFontW(-MulDiv(10, dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  g_bold = CreateFontW(-MulDiv(10, dpi, 72), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  WNDCLASSW wc{};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
  wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  wc.lpszClassName = L"SCCTVRHandTool";
  RegisterClassW(&wc);
  HWND w = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"SCCT-VR Hand Tool", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                           CW_USEDEFAULT, CW_USEDEFAULT, 600, 600, nullptr, nullptr, inst, nullptr);
  ShowWindow(w, show);
  MSG m;
  while (GetMessageW(&m, nullptr, 0, 0) > 0) {
    if (IsDialogMessageW(w, &m)) continue;
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  return 0;
}
