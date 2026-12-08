#pragma once
#include "render/mesh.h"

// Sam's guns as the mod's own 3D models (user, 2026-11-02: "make a model of sams guns that I can grab off my body and
// actually work and are designed with manual reloads in mind"). Gun frame: -Z along the barrel, +Y up, origin in the
// middle of the pistol grip (where the fist closes). The magazines are separate pieces (manual reloads take them out).
namespace scctvr::guns {

// The SC pistol (an FN Five-seveN with its suppressor), without its magazine.
void BuildPistol(mesh::Builder& b);
void BuildPistolMag(mesh::Builder& b);  // The magazine, in the pistol's frame (seated in the grip).
// The SC-20K (an FN F2000 bullpup: magazine behind the grip, scope on top, the front module under the barrel).
void BuildRifle(mesh::Builder& b);
void BuildRifleMag(mesh::Builder& b);  // Seated behind the grip.

// Where the support hand holds the SC-20K (the front module), in its frame.
constexpr double kRifleForegrip[3] = {0.0, 0.0, -0.22};

}  // namespace scctvr::guns
