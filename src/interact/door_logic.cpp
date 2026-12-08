// Pure door logic, shared by the mod and the unit tests.
#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "interact/doors.h"

namespace scctvr::doors {

bool IsOpenYaw(int32_t yaw, int32_t closedYaw) {
  return std::abs(static_cast<int16_t>(static_cast<uint16_t>(yaw - closedYaw))) > 1500;  // ~8 degrees, wrap-safe.
}

int32_t YawTowards(double fromX, double fromY, double toX, double toY) {
  return static_cast<int32_t>(std::lround(std::atan2(toY - fromY, toX - fromX) * 32768.0 / 3.14159265358979));
}

int32_t DragYaw(int32_t startYaw, int32_t handStartYaw, int32_t handYaw, int32_t closedYaw, int32_t openedYaw) {
  const int32_t swing = static_cast<int16_t>(static_cast<uint16_t>(handYaw - handStartYaw));  // Wrapped.
  // Relative to the closed yaw so a range across 0/65536 still clamps correctly.
  const int32_t open = static_cast<int16_t>(static_cast<uint16_t>(openedYaw - closedYaw));
  const int32_t start = static_cast<int16_t>(static_cast<uint16_t>(startYaw - closedYaw));
  return closedYaw + std::clamp(start + swing, std::min(0, open), std::max(0, open));
}

}  // namespace scctvr::doors
