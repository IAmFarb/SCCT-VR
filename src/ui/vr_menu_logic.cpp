#include "ui/vr_menu_logic.h"

#include <algorithm>
#include <cmath>

namespace scctvr::vrmenu {

int NearestIndex(const std::vector<double>& choices, double value) {
  int best = 0;
  for (int i = 1; i < static_cast<int>(choices.size()); ++i)
    if (std::fabs(choices[i] - value) < std::fabs(choices[best] - value)) best = i;
  return best;
}

int StepIndex(int index, int count, int dir, bool wrap) {
  if (count <= 0) return 0;
  const int next = index + (dir < 0 ? -1 : 1);
  if (wrap) return (next % count + count) % count;
  return std::clamp(next, 0, count - 1);
}

double StepValue(double value, double step, double lo, double hi, int dir) {
  if (step <= 0) return std::clamp(value, lo, hi);
  const double onGrid = std::round(value / step) * step;  // A value off the grid (moved by hand) snaps to it first.
  double next = onGrid + (dir < 0 ? -step : step);
  if (std::fabs(onGrid - value) > step * 0.01 && ((dir > 0 && onGrid > value) || (dir < 0 && onGrid < value))) next = onGrid;
  next = std::round(next / step) * step;
  return std::clamp(next, lo, hi);
}

int RowAt(const ListLayout& l, int rows, double u, double v) {
  if (u < l.x0 || u > l.x1 || v < l.top || l.pitch <= 0) return -1;
  const int row = static_cast<int>((v - l.top) / l.pitch);
  if (row < 0 || row >= rows) return -1;
  const double inRow = v - l.top - row * l.pitch;
  // The gap below a bar counts as that bar (no dead strips between rows while sweeping the laser).
  return inRow <= std::max(l.height, l.pitch) ? row : -1;
}
}  // namespace scctvr::vrmenu

namespace scctvr::vrmenu {
int CountMenuButtons(const std::vector<float>& lum, int rows, int cols, int outCols, int rowsPerPitch, double barFrac) {
  if (rows <= 0 || cols <= outCols || outCols <= 0 || rowsPerPitch < 6 || lum.size() < static_cast<size_t>(rows) * cols) return 0;
  const int barRows = static_cast<int>(rowsPerPitch * barFrac + 0.5), gapRows = rowsPerPitch - barRows;
  if (barRows < 3 || gapRows < 2) return 0;
  auto mean = [&](int r0, int r1, int c0, int c1) {
    double s = 0;
    int n = 0;
    for (int r = r0; r < r1 && r < rows; ++r)
      for (int c = c0; c < c1; ++c) s += lum[static_cast<size_t>(r) * cols + c], ++n;
    return n ? s / n : 0.0;
  };
  // 0: not a button; 1: a button; 2: bright like one but its gap too (the game's highlight under the pointer).
  auto look = [&](int i) {
    const int top = i * rowsPerPitch;
    const int m0 = top + barRows / 4, m1 = top + barRows - barRows / 4;           // The button's middle.
    const int g0 = top + barRows + (gapRows > 2 ? 1 : 0), g1 = top + rowsPerPitch - (gapRows > 3 ? 1 : 0);  // The gap under it.
    const double in = mean(m0, m1, outCols, cols), gap = mean(g0, g1, outCols, cols), left = mean(m0, m1, 0, outCols);
    if (in - left < 15) return 0;
    return in - gap < 12 ? 2 : 1;
  };
  const int n = rows / rowsPerPitch;
  int count = 0;
  for (int i = 0; i < n; ++i) {
    const int k = look(i);
    if (k == 1 || (k == 2 && i + 1 < n && look(i + 1) == 1)) count = i + 1;
    else break;
  }
  return count;
}

bool FilterButtonCount(ButtonCountFilter& f, int n, int settle) {
  if (n == f.seen) ++f.same;
  else f.seen = n, f.same = 1;
  f.gone = n < 2 ? f.gone + 1 : 0;
  if (n == f.shown) return false;
  if (n < 2) return f.gone >= 2 || f.shown < 2 ? (f.shown = n, true) : false;  // The list gone (another screen): twice running (9b: one odd look no longer blinks it).
  if (f.shown >= 2 && n == f.shown - 1) return false;      // The pointer on the last button.
  if (f.same < settle) return false;                       // Still sliding in.
  return f.shown = n, true;
}
int MenuSlot(int shownButtons, bool pause) {
  if (shownButtons < 2) return kSlotHide;
  if (pause) return shownButtons >= 4 ? 6 : kSlotKeep;
  if (shownButtons == 5 || shownButtons == 7) return shownButtons;
  return kSlotKeep;
}
}  // namespace scctvr::vrmenu
