#pragma once
#include <d3d11.h>

#include <vector>

#include "core/xr_math.h"
#include "render/mesh.h"

// Sam's gloves (user, 2026-11-02: "Let's try mod made gloves ... make it as close to Sam's as possible"): a 3D glove
// model built in code (black tactical glove, dark grey padding on the back of the hand and the knuckles, wrist cuff, a
// bit of the stealth suit's sleeve), drawn with D3D11 straight into each eye's image at the controllers' grip poses.
// Fingers bend joint by joint with the grip (middle, ring, little), the trigger (index) and either (thumb).
namespace scctvr::gloves {

struct Hand {
  bool valid = false;
  xrmath::Quat orientation{0, 0, 0, 1};  // Grip pose, OpenXR LOCAL space.
  xrmath::Vec3 position{0, 0, 0};
  float grip = 0, trigger = 0;
  // Holding a gun (Stage 6): fixed finger poses instead of the controls (-1 = from grip / trigger).
  float curl = -1, index = -1, thumb = -1;
  // 7e: gripping a round handle of this radius (m, -1 = none): the fingers hug it joint by joint, the hand sits with
  // the handle on the grip pose's Z axis, and a depth-only stand-in of the handle hides the fingers behind the gun.
  float wrapRadius = -1;
};

// Draws both gloves into `target` (a swapchain image of `format`, w x h) as seen from `eye` (LOCAL space; looks along
// -Z) with a symmetric field of view of tan(half-angle) tanH x tanV. False if the renderer couldn't start.
bool Draw(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* target, DXGI_FORMAT format, UINT w, UINT h,
          const xrmath::Quat& eyeOrientation, const xrmath::Vec3& eyePosition, double tanH, double tanV, const Hand hands[2],
          const std::vector<mesh::Vertex>* extra = nullptr,  // Other models (his guns), already in LOCAL space.
          bool reuse = false);  // 7h: the same hands and models as the last call (the other eye): not built again.

// Drop D3D11 objects (device loss / shutdown).
void Release();

}  // namespace scctvr::gloves
