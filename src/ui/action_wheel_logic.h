#pragma once
#include <cstdint>
#include <string>
#include <vector>

// 9c (user: "Anytime the second style context menu pops up with doors have those options be in something like [a circle
// with three circles] ... Splinter Cell style ... interacting with the door with grip will pull up the circle and you
// select whatever by gliding your hand"; and: "anytime Sam is able to cut tarp ... a splinter cell styled glowing green
// circle at the top and the player has to plunge his knife into it and slide it down"). The pure parts, unit-tested:
// a small anti-aliased canvas, the icons, the wheel's layout and picking, and the knife cut's progress.
namespace scctvr::wheel {

// --- A BGRA canvas drawn with anti-aliased strokes (1 px soft edge), colours as 0..1 floats.
struct Colour {
  float r = 0, g = 0, b = 0, a = 1;
};
class Canvas {
 public:
  Canvas(int w, int h);
  int W() const { return w_; }
  int H() const { return h_; }
  void Disc(double cx, double cy, double r, Colour c);                       // Filled circle.
  void Ring(double cx, double cy, double r, double thick, Colour c);         // Circle outline (thick centred on r).
  void Line(double x0, double y0, double x1, double y1, double thick, Colour c);  // Round-capped segment.
  void Polyline(const std::vector<double>& xy, double thick, Colour c, bool closed = false);
  // Coverage (0..255, w x h) drawn centred at (cx, cy), scaled to `height` pixels tall (box-filtered).
  void Text(const std::vector<uint8_t>& coverage, int w, int h, double cx, double cy, double height, Colour c);
  std::vector<uint8_t> Bgra() const;  // Straight (unpremultiplied) alpha.
  Colour At(int x, int y) const;      // For the checks.

 private:
  void Blend(int x, int y, double cover, Colour c);
  int w_, h_;
  std::vector<float> px_;  // r, g, b, a (straight alpha).
};

// --- The icons, drawn in the night-vision green (lens units: the lens is 60 across its radius, y down).
enum Icon : int { kGeneric = 0, kPickLock, kBreakLock, kOpticCable, kOpenDoor, kOpenStealth, kBashDoor, kKeypad, kKnife, kIcons };
// The icon for one of the game's interactions, from its words (GetDescription, upper case) and its class name.
Icon IconFor(const std::string& text, const std::string& className);
// Draws `icon` with its lens centre at (cx, cy) and `scale` pixels per lens unit.
void DrawIcon(Canvas& c, Icon icon, double cx, double cy, double scale, Colour col, double thick);

// --- The wheel: lens i of n sits round the centre, the first at the top, the rest clockwise.
struct Lens {
  double x = 0, y = 0;  // Fraction of the wheel's radius from its centre (x right, y up).
  double r = 0;         // Its radius, a fraction of the wheel's radius.
};
Lens LensAt(int i, int n);
// The lens a hand at (x, y) from the wheel's centre (any unit; y up) is gliding towards: the nearest by direction, or
// -1 inside `deadzone` (the centre: let go there to cancel).
int Pick(double x, double y, int n, double deadzone);

// A label for the drawn wheel: the game's words as coverage (hudfont::MenuLine), or empty.
struct Label {
  std::vector<uint8_t> coverage;
  int w = 0, h = 0;
};
// The whole wheel (goggle housing, lenses, icons, labels) into a square canvas.
void DrawWheel(Canvas& c, const std::vector<Icon>& icons, const std::vector<Label>& labels);
// The bright ring laid over the lens the hand glides to (square, the lens filling it).
void DrawHighlight(Canvas& c);
void DrawCursor(Canvas& c);  // The hand's dot.

// --- The tarp cut. The knife's tip in the circle's frame (metres): x right, y up, z out of the tarp towards the player.
enum class CutState { kWaiting, kCutting, kDone };
struct Cut {
  CutState state = CutState::kWaiting;
  double progress = 0;  // 0..1 of the way down the line.
  bool slipped = false; // This step: the knife came off the line (back to waiting).
  bool plunged = false; // This step: the knife went into the circle.
};
// 9c (user: "Make it more reactive to the player"; the log: the knife slipped off twice in three tries): looser.
// 9c (user: "make the slider easier for the player to cut"): looser again, and a shorter stroke.
struct CutRules {
  double length = 0.35;     // Circle to the end of the line (m).
  double plungeR = 0.12;    // How near the circle's centre the tip must go in.
  double plungeDepth = 0.20;  // How far in front of the tarp still counts as in.
  double sideSlip = 0.28;   // Off the line sideways: slipped out.
  double pullOut = 0.40;    // Pulled back towards the player: out.
  double doneAt = 0.85;
};
// One step of the cut: `knife` false (not in hand) never plunges.
void CutStep(Cut& cut, double x, double y, double z, bool knife, const CutRules& rules);

// The guide's picture (a column: the dashed line and the arrow at its foot) and the circle's frames.
constexpr int kGuideW = 128, kGuideH = 640, kGuideTop = 64, kGuideBottom = 600;  // Circle centre / line end (px).
constexpr int kCircleCell = 128, kPulseFrames = 8;  // Atlas: kPulseFrames pulses, then the idle and plunged circle.
void DrawGuide(Canvas& c);
void DrawCircleAtlas(Canvas& c);  // (kPulseFrames + 2) cells of kCircleCell, side by side.

}  // namespace scctvr::wheel
