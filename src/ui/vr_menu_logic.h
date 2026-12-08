#pragma once
#include <vector>

// 9a: the VR SETTINGS page's pure helpers (unit-tested): picking among a setting's choices and finding the row under the
// laser. Screen positions are fractions of the game's image (u across, v down, 0..1).
namespace scctvr::vrmenu {

// The index of the choice nearest `value`.
int NearestIndex(const std::vector<double>& choices, double value);
// `index` moved by `dir` (+1 / -1) among `count`, wrapping round or stopping at the ends.
int StepIndex(int index, int count, int dir, bool wrap);
// `value` moved by `dir` steps of `step`, kept on the step grid and within lo..hi.
double StepValue(double value, double step, double lo, double hi, int dir);

// A list of bars, one per row: across x0..x1, the first one's top at `top`, each `pitch` below the last, `height` tall.
struct ListLayout {
  double x0 = 0, x1 = 1, top = 0, pitch = 0.05, height = 0.04;
};
// The row (0..rows-1) whose bar (u, v) is on, or -1.
int RowAt(const ListLayout& l, int rows, double u, double v);

}  // namespace scctvr::vrmenu

namespace scctvr::vrmenu {
// 9b: the game's own menu buttons counted from a small picture of its button column (luminance 0-255, `rows` x `cols`,
// row-major): columns [0, outCols) are just left of the buttons, the rest across them; the rows run from the first
// button's top, `rowsPerPitch` to each button's spacing, `barFrac` of which is the button itself. A button is brighter
// than the gap under it and than the strip left of the column. Returns how many there are, one under another from the
// first (0: no list of the game's buttons there). The one the pointer is on (the game's highlight fills the gap under
// it too) still counts when a button follows it.
int CountMenuButtons(const std::vector<float>& lum, int rows, int cols, int outCols, int rowsPerPitch, double barFrac);

// 9b (user's clip: VR SETTINGS jumping between the game's buttons): which count the entry goes under, from each count
// seen. A list appearing or changing waits for `settle` counts alike (the screen sliding in); the list gone (under 2)
// is taken when seen twice running; one fewer than shown is the pointer on the last button (its highlight), not a new screen - kept.
struct ButtonCountFilter {
  int shown = -1, seen = -1, same = 0, gone = 0;  // gone: counts under 2 running.
};
bool FilterButtonCount(ButtonCountFilter& f, int n, int settle = 3);  // True: `shown` changed.
// 9c (user: "Make set placements for the VR settings menu so they appear here with no jumping around"): the row VR
// SETTINGS sits on, from the game's buttons counted: GAME MODE SELECTION's 5 (under EXIT), the MAIN MENU's 7 (under
// EXTRAS), the pause menu's 6. kHide: no menu of the game's there; kKeep: an odd count (a misread) - stay put.
constexpr int kSlotHide = -1, kSlotKeep = -2;
int MenuSlot(int shownButtons, bool pause);
}  // namespace scctvr::vrmenu
