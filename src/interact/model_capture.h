#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "body/hand_palette.h"

// 8h (user: "let me actually see the models and move them freely in the software", the 3D hand editor). The game's
// models live in its own containers, so they're copied as the game draws them: the desktop tool asks (user.json
// diag.capture_models changes), and with an item in hand the mod
//  - records which draws a frame has, then hides each of the item's actors (the gun and each attachment) for one frame
//    in turn: the draws that go missing are that actor's;
//  - copies those draws' vertices (the model's own space) and triangles, and the same frame's draws of Sam's hands
//    with everything EditPalette did to them (handpal::HandExport);
//  - writes SCCTVR\models\<item>.json: the item's triangles and Sam's hands in tracking space (metres), the frame the
//    item's saved placement is relative to, the placement now, and the settings keys it's saved under.
namespace scctvr::modelcap {

// Render thread (device hooks).
struct RawDraw {
  uint64_t key = 0;
  uint32_t stride = 0;
  int posOffset = 0, posType = 2;  // D3DDECLTYPE (2 = FLOAT3).
  int idxOffset = -1, idxType = 0, wOffset = -1, wType = 0;
  std::vector<uint8_t> verts;
  std::vector<uint32_t> tris;  // Triangle list, into verts.
  handpal::HandExport hand;    // Sam's draws only.
  bool skinned = false;        // A GPU-skinned draw (a guard): posed by its palette, placed by paletteToWorld.
  float palette[57][4] = {};
  handpal::Affine worldFromPalette;
};
uint64_t DrawKeyOf(const void* vb, int baseVertex, unsigned startIndex, unsigned primCount);
// Called by the draw hook for every indexed draw of the left eye (not shadow maps): note it / copy it when asked.
bool Recording();
bool Busy();  // 8k: a capture is under way (render keeps copies of what the game writes into buffers meanwhile).
void NoteDraw(uint64_t key);
bool WantsDraw(uint64_t key);
void AddItemDraw(RawDraw&& d);
bool WantsHands();
void AddHandDraw(RawDraw&& d);
void OnPresent();  // A frame ended.

// Game thread, every gameplay tick.
void Tick(uintptr_t controller);

}  // namespace scctvr::modelcap
