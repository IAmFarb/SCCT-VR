#include "render/gun_models.h"

#include <cmath>

namespace scctvr::guns {

using mesh::Box;
using mesh::Tube;
using xrmath::Vec3;

namespace {
// Matte black polymer, the slightly lighter slide and metal, the suppressor's can, the magazines.
const Vec3 kPolymer{0.016, 0.016, 0.018}, kSlide{0.028, 0.028, 0.031}, kMetal{0.055, 0.055, 0.06}, kCan{0.021, 0.021, 0.023},
    kMag{0.024, 0.024, 0.026}, kRubber{0.012, 0.012, 0.012}, kGlass{0.02, 0.05, 0.03};

// A pistol grip slanting back: its axis runs up and a little forward from the bottom.
void Grip(mesh::Builder& b, const Vec3& c, double halfLength, double halfDepth, double halfWidth, const Vec3& col) {
  const Vec3 up = xrmath::Normalize({0, 0.95, -0.30}), fwd = xrmath::Normalize({0, 0.30, 0.95});
  mesh::Blob(b, c, {halfWidth, 0, 0}, mesh::Mul(up, halfLength), mesh::Mul(fwd, halfDepth), 0.5, col);
}
}  // namespace

void BuildPistol(mesh::Builder& b) {
  Grip(b, {0, -0.004, 0.008}, 0.056, 0.024, 0.0145, kPolymer);
  Box(b, {0, 0.046, -0.058}, 0.0150, 0.012, 0.086, kPolymer);   // Frame and dust cover.
  Box(b, {0, 0.069, -0.054}, 0.0145, 0.0135, 0.098, kSlide);    // Slide.
  Box(b, {0, 0.084, 0.034}, 0.008, 0.004, 0.004, kMetal);       // Rear sight.
  Box(b, {0, 0.084, -0.142}, 0.003, 0.004, 0.004, kMetal);      // Front sight.
  Tube(b, {0, 0.036, -0.022}, {0, 0.010, -0.034}, 0.0035, 0.0035, kPolymer, 8);  // Trigger guard, back to front.
  Tube(b, {0, 0.010, -0.034}, {0, 0.010, -0.072}, 0.0035, 0.0035, kPolymer, 8);
  Tube(b, {0, 0.010, -0.072}, {0, 0.036, -0.080}, 0.0035, 0.0035, kPolymer, 8);
  Box(b, {0, 0.024, -0.042}, 0.003, 0.011, 0.004, kMetal, 0.6);  // Trigger.
  Tube(b, {0, 0.060, -0.150}, {0, 0.060, -0.312}, 0.0175, 0.0175, kCan, 14);   // Suppressor.
  Tube(b, {0, 0.060, -0.150}, {0, 0.060, -0.162}, 0.0185, 0.0185, kMetal, 14);  // Its collar.
  Box(b, {0, 0.040, -0.120}, 0.012, 0.007, 0.018, kMetal);      // Light / OCP module under the frame.
}

void BuildPistolMag(mesh::Builder& b) {
  Grip(b, {0, -0.012, 0.011}, 0.050, 0.019, 0.0110, kMag);
  Box(b, {0, -0.063, 0.026}, 0.013, 0.005, 0.021, kPolymer);  // Base plate.
}

void BuildRifle(mesh::Builder& b) {
  Grip(b, {0, -0.004, 0.008}, 0.054, 0.024, 0.015, kPolymer);
  mesh::Blob(b, {0, 0.062, 0.02}, {0.033, 0, 0}, {0, 0.050, 0}, {0, 0, 0.300}, 0.45, kPolymer, 10, 16);  // Bullpup body.
  Box(b, {0, 0.012, -0.060}, 0.014, 0.046, 0.011, kPolymer);   // The full-hand trigger guard's front.
  Tube(b, {0, -0.046, -0.064}, {0, -0.058, 0.010}, 0.006, 0.006, kPolymer, 8);  // Its bottom bar.
  Box(b, {0, 0.024, -0.034}, 0.003, 0.012, 0.004, kMetal, 0.6);  // Trigger.
  Box(b, {0, 0.040, 0.322}, 0.034, 0.068, 0.013, kRubber);     // Butt pad.
  Box(b, {0, 0.014, -0.220}, 0.031, 0.030, 0.070, kPolymer);   // Front module (the support hand's grip).
  Box(b, {0, -0.012, -0.300}, 0.020, 0.018, 0.020, kSlide);    // Its launcher muzzle.
  Tube(b, {0, 0.076, -0.270}, {0, 0.076, -0.400}, 0.011, 0.011, kMetal, 12);    // Barrel.
  Tube(b, {0, 0.076, -0.400}, {0, 0.076, -0.478}, 0.0165, 0.0165, kCan, 14);    // Suppressor.
  Box(b, {0, 0.116, -0.020}, 0.010, 0.006, 0.170, kMetal);     // Top rail.
  Tube(b, {0, 0.146, -0.120}, {0, 0.146, 0.090}, 0.017, 0.017, kSlide, 14);     // Scope.
  Tube(b, {0, 0.146, -0.140}, {0, 0.146, -0.120}, 0.022, 0.019, kSlide, 14);    // Objective bell.
  Tube(b, {0, 0.146, -0.141}, {0, 0.146, -0.143}, 0.020, 0.020, kGlass, 14);
  Tube(b, {0, 0.146, 0.090}, {0, 0.146, 0.110}, 0.019, 0.021, kSlide, 14);      // Eyepiece.
  Box(b, {0, 0.128, -0.080}, 0.008, 0.011, 0.008, kMetal);     // Scope mounts.
  Box(b, {0, 0.128, 0.050}, 0.008, 0.011, 0.008, kMetal);
}

void BuildRifleMag(mesh::Builder& b) {
  Box(b, {0, -0.020, 0.122}, 0.012, 0.050, 0.028, kMag);
  Box(b, {0, -0.072, 0.124}, 0.014, 0.004, 0.030, kPolymer);  // Base plate.
}

}  // namespace scctvr::guns
