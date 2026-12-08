// Pure traversal logic, shared by the mod and the unit tests.
#include <algorithm>
#include <cmath>

#include "traversal/traversal.h"

namespace scctvr::traversal {

float ClimbInput(double pendingUnits) {
  if (std::fabs(pendingUnits) < 2.0) return 0.f;
  return static_cast<float>(std::clamp(pendingUnits / 12.0, -1.0, 1.0));
}

}  // namespace scctvr::traversal
