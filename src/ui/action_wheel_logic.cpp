#include "ui/action_wheel_logic.h"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace scctvr::wheel {
namespace {

constexpr double kPi = 3.14159265358979323846;

double SegDist(double px, double py, double x0, double y0, double x1, double y1) {
  const double dx = x1 - x0, dy = y1 - y0, len2 = dx * dx + dy * dy;
  const double t = len2 > 0 ? std::clamp(((px - x0) * dx + (py - y0) * dy) / len2, 0.0, 1.0) : 0.0;
  return std::hypot(px - (x0 + dx * t), py - (y0 + dy * t));
}

// Icon paths are built in lens units, then placed.
struct Pen {
  Canvas& c;
  double cx, cy, s, thick;
  Colour col;
  double cs = 1, sn = 0;  // 9c: a turn (the knife drawn at a slant).
  double X(double u, double v = 0) const { return cx + (u * cs - v * sn) * s; }
  double Y(double v, double u = 0) const { return cy + (u * sn + v * cs) * s; }
  void Path(std::initializer_list<double> uv, bool closed = false) const { Path(std::vector<double>(uv), closed); }
  void Path(const std::vector<double>& uv, bool closed = false) const {
    std::vector<double> xy(uv.size());
    for (size_t i = 0; i + 1 < uv.size(); i += 2) xy[i] = X(uv[i], uv[i + 1]), xy[i + 1] = Y(uv[i + 1], uv[i]);
    c.Polyline(xy, thick, col, closed);
  }
  void Seg(double u0, double v0, double u1, double v1) const { c.Line(X(u0, v0), Y(v0, u0), X(u1, v1), Y(v1, u1), thick, col); }
  void Circle(double u, double v, double r) const { c.Ring(X(u, v), Y(v, u), r * s, thick, col); }
  void Dot(double u, double v, double r) const { c.Disc(X(u, v), Y(v, u), r * s, col); }
  // Dashes along a segment (lens units: on, off).
  void Dashed(double u0, double v0, double u1, double v1, double on, double off) const {
    const double len = std::hypot(u1 - u0, v1 - v0);
    for (double t = 0; t < len; t += on + off) {
      const double a = t / len, b = std::min(len, t + on) / len;
      Seg(u0 + (u1 - u0) * a, v0 + (v1 - v0) * a, u0 + (u1 - u0) * b, v0 + (v1 - v0) * b);
    }
  }
  void DashedArc(double u, double v, double r, double a0, double a1, int dashes) const {
    for (int i = 0; i < dashes; ++i) {
      const double t0 = a0 + (a1 - a0) * i / dashes, t1 = t0 + (a1 - a0) / dashes * 0.45;
      std::vector<double> p;
      for (int k = 0; k <= 4; ++k) {
        const double t = t0 + (t1 - t0) * k / 4;
        p.push_back(u + r * std::cos(t)), p.push_back(v + r * std::sin(t));
      }
      Path(p);
    }
  }
};

// Appends an arc (lens units, y down: angles from +x towards +y) to a path.
void Arc(std::vector<double>& p, double u, double v, double r, double a0, double a1, int steps) {
  for (int k = 0; k <= steps; ++k) {
    const double t = a0 + (a1 - a0) * k / steps;
    p.push_back(u + r * std::cos(t)), p.push_back(v + r * std::sin(t));
  }
}

void Shackle(const Pen& pen, double rightEnd) {
  std::vector<double> p{-11, -2, -11, -12};
  Arc(p, 0, -12, 11, kPi, 2 * kPi, 14);
  p.push_back(11), p.push_back(rightEnd);
  pen.Path(p);
}

bool Has(const std::string& s, const char* what) { return s.find(what) != std::string::npos; }
// As a whole word ("CUT" in "CUT TARP", not in "EXECUTE").
bool HasWord(const std::string& s, const std::string& word) {
  for (size_t at = s.find(word); at != std::string::npos; at = s.find(word, at + 1)) {
    const bool startOk = at == 0 || !std::isalpha(static_cast<unsigned char>(s[at - 1]));
    const size_t end = at + word.size();
    if (startOk && (end >= s.size() || !std::isalpha(static_cast<unsigned char>(s[end])))) return true;
  }
  return false;
}

}  // namespace

Canvas::Canvas(int w, int h) : w_(w), h_(h), px_(size_t(w) * h * 4, 0.f) {}

void Canvas::Blend(int x, int y, double cover, Colour c) {
  if (x < 0 || y < 0 || x >= w_ || y >= h_ || cover <= 0) return;
  float* p = &px_[(size_t(y) * w_ + x) * 4];
  const float a = static_cast<float>(std::min(1.0, cover) * c.a);
  const float outA = a + p[3] * (1 - a);
  if (outA <= 0) return;
  p[0] = (c.r * a + p[0] * p[3] * (1 - a)) / outA;
  p[1] = (c.g * a + p[1] * p[3] * (1 - a)) / outA;
  p[2] = (c.b * a + p[2] * p[3] * (1 - a)) / outA;
  p[3] = outA;
}

void Canvas::Disc(double cx, double cy, double r, Colour c) {
  for (int y = std::max(0, int(cy - r - 2)); y <= std::min(h_ - 1, int(cy + r + 2)); ++y)
    for (int x = std::max(0, int(cx - r - 2)); x <= std::min(w_ - 1, int(cx + r + 2)); ++x)
      Blend(x, y, std::clamp(r + 0.5 - std::hypot(x + 0.5 - cx, y + 0.5 - cy), 0.0, 1.0), c);
}

void Canvas::Ring(double cx, double cy, double r, double thick, Colour c) {
  const double out = r + thick / 2 + 2;
  for (int y = std::max(0, int(cy - out)); y <= std::min(h_ - 1, int(cy + out)); ++y)
    for (int x = std::max(0, int(cx - out)); x <= std::min(w_ - 1, int(cx + out)); ++x)
      Blend(x, y, std::clamp(thick / 2 + 0.5 - std::fabs(std::hypot(x + 0.5 - cx, y + 0.5 - cy) - r), 0.0, 1.0), c);
}

void Canvas::Line(double x0, double y0, double x1, double y1, double thick, Colour c) {
  const double m = thick / 2 + 2;
  for (int y = std::max(0, int(std::min(y0, y1) - m)); y <= std::min(h_ - 1, int(std::max(y0, y1) + m)); ++y)
    for (int x = std::max(0, int(std::min(x0, x1) - m)); x <= std::min(w_ - 1, int(std::max(x0, x1) + m)); ++x)
      Blend(x, y, std::clamp(thick / 2 + 0.5 - SegDist(x + 0.5, y + 0.5, x0, y0, x1, y1), 0.0, 1.0), c);
}

void Canvas::Polyline(const std::vector<double>& xy, double thick, Colour c, bool closed) {
  // Each pixel takes its nearest segment once (no doubled joints with see-through colours).
  const size_t n = xy.size() / 2;
  if (n < 2) return;
  double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
  for (size_t i = 0; i < n; ++i) x0 = std::min(x0, xy[i * 2]), x1 = std::max(x1, xy[i * 2]), y0 = std::min(y0, xy[i * 2 + 1]), y1 = std::max(y1, xy[i * 2 + 1]);
  const double m = thick / 2 + 2;
  const size_t segs = closed ? n : n - 1;
  for (int y = std::max(0, int(y0 - m)); y <= std::min(h_ - 1, int(y1 + m)); ++y)
    for (int x = std::max(0, int(x0 - m)); x <= std::min(w_ - 1, int(x1 + m)); ++x) {
      double d = 1e9;
      for (size_t s = 0; s < segs; ++s) {
        const size_t a = s, b = (s + 1) % n;
        d = std::min(d, SegDist(x + 0.5, y + 0.5, xy[a * 2], xy[a * 2 + 1], xy[b * 2], xy[b * 2 + 1]));
      }
      Blend(x, y, std::clamp(thick / 2 + 0.5 - d, 0.0, 1.0), c);
    }
}

void Canvas::Text(const std::vector<uint8_t>& coverage, int w, int h, double cx, double cy, double height, Colour c) {
  if (w <= 0 || h <= 0 || coverage.size() < size_t(w) * h || height <= 0) return;
  const double s = height / h;  // Output pixels per source pixel.
  const int ow = std::max(1, int(std::lround(w * s))), oh = std::max(1, int(std::lround(h * s)));
  const int ox0 = int(std::lround(cx - ow / 2.0)), oy0 = int(std::lround(cy - oh / 2.0));
  constexpr int kSub = 4;
  for (int oy = 0; oy < oh; ++oy)
    for (int ox = 0; ox < ow; ++ox) {
      double sum = 0;
      for (int sy = 0; sy < kSub; ++sy)
        for (int sx = 0; sx < kSub; ++sx) {
          const int u = std::min(w - 1, int((ox + (sx + 0.5) / kSub) / s)), v = std::min(h - 1, int((oy + (sy + 0.5) / kSub) / s));
          sum += coverage[size_t(v) * w + u];
        }
      Blend(ox0 + ox, oy0 + oy, sum / (kSub * kSub * 255.0), c);
    }
}

std::vector<uint8_t> Canvas::Bgra() const {
  std::vector<uint8_t> out(size_t(w_) * h_ * 4);
  for (size_t i = 0; i < size_t(w_) * h_; ++i) {
    const float* p = &px_[i * 4];
    out[i * 4] = static_cast<uint8_t>(std::clamp(p[2], 0.f, 1.f) * 255 + 0.5f);
    out[i * 4 + 1] = static_cast<uint8_t>(std::clamp(p[1], 0.f, 1.f) * 255 + 0.5f);
    out[i * 4 + 2] = static_cast<uint8_t>(std::clamp(p[0], 0.f, 1.f) * 255 + 0.5f);
    out[i * 4 + 3] = static_cast<uint8_t>(std::clamp(p[3], 0.f, 1.f) * 255 + 0.5f);
  }
  return out;
}

Colour Canvas::At(int x, int y) const {
  if (x < 0 || y < 0 || x >= w_ || y >= h_) return {0, 0, 0, 0};
  const float* p = &px_[(size_t(y) * w_ + x) * 4];
  return {p[0], p[1], p[2], p[3]};
}

Icon IconFor(const std::string& text, const std::string& className) {
  std::string t = text;
  for (char& ch : t) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  if (Has(t, "OPTIC") || Has(t, "CABLE")) return kOpticCable;
  if (Has(t, "PICK") || Has(className, "PickLock")) return kPickLock;
  if (Has(t, "BREAK") || Has(t, "FORCE") || Has(t, "SMASH")) return kBreakLock;
  if (Has(t, "BASH")) return kBashDoor;
  if (Has(t, "STEALTH") || Has(t, "SLOW") || Has(t, "QUIET")) return kOpenStealth;
  if (Has(t, "CODE") || Has(t, "KEYPAD") || Has(className, "KeyPad")) return kKeypad;
  if (HasWord(t, "CUT") || HasWord(t, "SLASH") || HasWord(t, "TEAR") || Has(className, "Slash")) return kKnife;
  if (Has(t, "OPEN") || Has(t, "DOOR") || Has(className, "Door")) return kOpenDoor;
  return kGeneric;
}

void DrawIcon(Canvas& c, Icon icon, double cx, double cy, double scale, Colour col, double thick) {
  const Pen pen{c, cx, cy, scale, thick, col};
  switch (icon) {
    case kPickLock:
      Shackle(pen, -2);
      pen.Path({-17, -2, 17, -2, 17, 24, -17, 24}, true);
      pen.Circle(0, 8, 3.5);
      pen.Seg(0, 11.5, 0, 17);
      pen.Path({26, 26, 3, 12, 1, 8});
      pen.Seg(14, 30, 4, 16);
      break;
    case kBreakLock:
      Shackle(pen, -8);
      pen.Path({-17, -2, 17, -2, 17, 24, -17, 24}, true);
      pen.Path({-6, -2, -2, 7, -8, 13, -1, 24});
      pen.Seg(16, -14, 23, -19), pen.Seg(19, -7, 28, -8), pen.Seg(12, -19, 14, -27);
      break;
    case kOpticCable: {
      pen.Seg(2, -28, 2, 13);
      pen.Path({2, -28, 24, -28, 24, 13});
      pen.Seg(-30, 20, 30, 20);
      std::vector<double> p;  // The cable: a curve down from the left and along under the door.
      for (int k = 0; k <= 16; ++k) {
        const double t = k / 16.0, a = (1 - t) * (1 - t) * (1 - t), b = 3 * (1 - t) * (1 - t) * t, d = 3 * (1 - t) * t * t, e = t * t * t;
        p.push_back(a * -28 + b * -28 + d * -16 + e * -4), p.push_back(a * -14 + b * 8 + d * 16 + e * 16);
      }
      p.push_back(14), p.push_back(16);
      pen.Path(p);
      pen.Circle(18, 16, 3.5);
      pen.Dashed(22, 13, 32, 6, 2.5, 3), pen.Dashed(22, 19, 32, 24, 2.5, 3);
      break;
    }
    case kOpenDoor:
      pen.Path({-14, 20, -14, -20, 14, -20, 14, 20});
      pen.Path({-14, -20, 4, -14, 4, 24, -14, 20}, true);
      pen.Dot(0, 3, 1.8);
      break;
    case kOpenStealth: {  // 9c (user: "Give it your own Splinter Cell style"): the door barely ajar, Sam's trifocal goggles
                          // peering through the gap, and the quiet of it (soft dashes).
      pen.Path({-20, 22, -20, -22, 20, -22, 20, 22});
      pen.Path({-20, -22, -12, -20, -12, 24, -20, 22}, true);
      Pen g = pen;
      g.thick = std::max(1.0, pen.thick * 0.8);
      g.Circle(-2, -4, 3.2), g.Circle(5, -8, 3.2), g.Circle(5, 0, 3.2);  // The three lenses, as on his goggles.
      pen.Dot(-2, -4, 1.3), pen.Dot(5, -8, 1.3), pen.Dot(5, 0, 1.3);
      pen.DashedArc(-12, 1, 26, -kPi / 4, kPi / 4, 3);
      break;
    }
    case kBashDoor:
      pen.Path({-16, 20, -16, -20, 8, -20, 8, 20});
      for (int k = 0; k < 8; ++k) {  // An impact star on the door.
        const double a = k * kPi / 4 + kPi / 8, r1 = k % 2 ? 7.0 : 10.0;
        pen.Seg(-4 + 3 * std::cos(a), -2 + 3 * std::sin(a), -4 + r1 * std::cos(a), -2 + r1 * std::sin(a));
      }
      pen.Seg(14, -12, 22, -16), pen.Seg(16, 0, 25, 0), pen.Seg(14, 12, 22, 16);
      break;
    case kKeypad:
      pen.Path({-14, -24, 14, -24, 14, 24, -14, 24}, true);
      pen.Seg(-8, -16, 8, -16);
      for (int r = 0; r < 3; ++r)
        for (int k = 0; k < 3; ++k) pen.Dot(-7 + 7 * k, -4 + 9 * r, 2.2);
      break;
    case kKnife: {  // 9c (user: "Make the plus a Splinter Cell style knife"): Sam's combat knife - a clip-point blade with a
                    // serrated spine, a cross guard and a ridged grip - at a slant.
      Pen k = pen;
      k.cs = std::cos(0.6), k.sn = std::sin(0.6);
      k.Path({4, -6, 4, 16, 0, 30, -4, 20, -4, -6}, true);              // Blade, clip point at the tip.
      k.Path({-4, -3, -6.5, 0, -4, 3, -6.5, 6, -4, 9, -6.5, 12, -4, 15});  // Serrations on the spine.
      k.Seg(1, -2, 1, 18);                                                // Fuller.
      k.Seg(-11, -8, 11, -8);                                             // Guard.
      k.Path({-4, -10, -4, -29, 4, -29, 4, -10});                         // Grip.
      k.Seg(-4, -15, 4, -15), k.Seg(-4, -20, 4, -20), k.Seg(-4, -25, 4, -25);
      k.Seg(-5, -32, 5, -32);                                             // Pommel.
      break;
    }
    default:
      pen.Circle(0, 0, 16);
      pen.Seg(0, -8, 0, 8), pen.Seg(-8, 0, 8, 0);
      break;
  }
}

Lens LensAt(int i, int n) {
  if (n <= 1) return {0, 0.55, 0.31};  // 9c: one choice at the top (the middle is for letting go to cancel).
  const double a = kPi / 2 - 2 * kPi * i / n;
  return {0.55 * std::cos(a), 0.55 * std::sin(a), std::min(0.31, 0.55 * std::sin(kPi / n) * 0.88)};
}

int Pick(double x, double y, int n, double deadzone) {
  if (n <= 0 || std::hypot(x, y) < deadzone) return -1;
  const double a = std::atan2(y, x);
  int best = -1;
  double bestD = 1e9;
  for (int i = 0; i < n; ++i) {
    const Lens l = LensAt(i, n);
    double d = std::fabs(std::atan2(l.y, l.x) - a);
    if (d > kPi) d = 2 * kPi - d;
    if (d < bestD) bestD = d, best = i;
  }
  return best;
}

namespace {
constexpr Colour kDark{0.04f, 0.06f, 0.035f, 0.82f}, kHousing{0.25f, 0.34f, 0.2f, 1}, kGroove{0.14f, 0.19f, 0.12f, 1};
constexpr Colour kLensFill{0.07f, 0.1f, 0.06f, 0.95f}, kLensRim{0.31f, 0.43f, 0.25f, 1}, kInk{0.58f, 0.78f, 0.44f, 1};
constexpr Colour kBright{0.79f, 0.95f, 0.64f, 1};
}  // namespace

void DrawWheel(Canvas& c, const std::vector<Icon>& icons, const std::vector<Label>& labels) {
  const double S = std::min(c.W(), c.H()), C = S / 2, R = S / 2 * 0.97;
  c.Disc(C, C, R, kDark);
  c.Ring(C, C, R - 6, 10, kHousing);
  c.Ring(C, C, R - 16, 2, kGroove);
  for (int i = 0; i < 36; ++i) {
    const double a = i * kPi / 18, r0 = i % 3 ? R - 12 : R - 18;
    c.Line(C + r0 * std::cos(a), C + r0 * std::sin(a), C + (R - 2) * std::cos(a), C + (R - 2) * std::sin(a), 2, kGroove);
  }
  const double hub = 0.12 * R;
  c.Disc(C, C, hub, {0.03f, 0.04f, 0.03f, 1});
  c.Ring(C, C, hub, 3, kHousing);
  c.Line(C - hub * 0.4, C - hub * 0.4, C + hub * 0.4, C + hub * 0.4, 3, kLensRim);
  c.Line(C + hub * 0.4, C - hub * 0.4, C - hub * 0.4, C + hub * 0.4, 3, kLensRim);
  const int n = static_cast<int>(icons.size());
  for (int i = 0; i < n; ++i) {
    const Lens l = LensAt(i, n);
    const double x = C + l.x * R, y = C - l.y * R, r = l.r * R, s = r / 60.0;
    c.Disc(x, y, r, kLensFill);
    c.Ring(x, y, r, std::max(2.0, r * 0.05), kLensRim);
    c.Ring(x, y, r * 0.85, 1.5, kGroove);
    const bool label = i < static_cast<int>(labels.size()) && !labels[i].coverage.empty();
    DrawIcon(c, icons[i], x, y - (label ? 10 * s : 0), s * (label ? 0.95 : 1.15), kInk, std::max(1.5, 2.6 * s));
    if (label) {
      const Label& lb = labels[i];
      const double maxW = r * 1.6, height = std::min(12.0 * s, maxW * lb.h / std::max(1, lb.w));
      c.Text(lb.coverage, lb.w, lb.h, x, y + 36 * s, height, kInk);
    }
  }
}

void DrawHighlight(Canvas& c) {
  const double S = std::min(c.W(), c.H()), C = S / 2, r = S / 2 * 0.86;
  c.Disc(C, C, r, {0.6f, 0.85f, 0.45f, 0.10f});
  c.Ring(C, C, r, S * 0.035, kBright);
  c.Ring(C, C, S / 2 * 0.94, S * 0.02, {kBright.r, kBright.g, kBright.b, 0.45f});
}

void DrawCursor(Canvas& c) {
  const double S = std::min(c.W(), c.H()), C = S / 2;
  c.Disc(C, C, S / 2 * 0.9, {0.03f, 0.04f, 0.03f, 1});
  c.Disc(C, C, S / 2 * 0.68, kBright);
}

void CutStep(Cut& cut, double x, double y, double z, bool knife, const CutRules& rules) {
  cut.slipped = cut.plunged = false;
  if (cut.state == CutState::kDone) return;
  if (cut.state == CutState::kWaiting) {
    if (knife && std::hypot(x, y) < rules.plungeR && z < rules.plungeDepth && z > -0.3) cut.state = CutState::kCutting, cut.progress = 0, cut.plunged = true;
    return;
  }
  if (!knife || std::fabs(x) > rules.sideSlip || z > rules.pullOut || y > rules.plungeR * 2) {
    cut.state = CutState::kWaiting, cut.progress = 0, cut.slipped = true;
    return;
  }
  cut.progress = std::max(cut.progress, std::clamp(-y / std::max(0.05, rules.length), 0.0, 1.0));
  if (cut.progress >= rules.doneAt) cut.state = CutState::kDone, cut.progress = 1;
}

void DrawGuide(Canvas& c) {
  const double x = kGuideW / 2.0;
  const Colour dash{kInk.r, kInk.g, kInk.b, 0.9f};
  for (double y = kGuideTop + 52; y < kGuideBottom - 8; y += 18) c.Line(x, y, x, std::min<double>(y + 6, kGuideBottom - 8), 4, dash);
  c.Polyline({x - 18, kGuideBottom - 6.0, x, kGuideBottom + 14.0, x + 18, kGuideBottom - 6.0}, 5, kInk);
}

void DrawCircleAtlas(Canvas& c) {
  const double h = kCircleCell / 2.0;
  for (int k = 0; k < kPulseFrames; ++k) {  // A ring swelling out and fading.
    const double t = k / double(kPulseFrames - 1);
    c.Ring(k * kCircleCell + h, h, 38 + 22 * t, 3, {0.66f, 0.85f, 0.5f, static_cast<float>(0.9 * (1 - t))});
  }
  for (int k = 0; k < 2; ++k) {  // Idle, then plunged (filled).
    const double x = (kPulseFrames + k) * kCircleCell + h;
    c.Disc(x, h, 38, k ? Colour{0.25f, 0.37f, 0.18f, 0.95f} : Colour{0.08f, 0.13f, 0.07f, 0.8f});
    c.Ring(x, h, 44, 3, {kBright.r, kBright.g, kBright.b, 0.35f});
    c.Ring(x, h, 38, k ? 7 : 5, kBright);
    DrawIcon(c, kKnife, x, h, 1.0, kBright, 2.8);  // 9c: a knife in the circle (was a plus).
  }
}

}  // namespace scctvr::wheel
