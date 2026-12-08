#pragma once
#include <vector>

#include "core/xr_math.h"

// Small mesh kit for the mod's own 3D models (Sam's gloves, his guns): triangles with a normal and a colour each,
// built in code from rounded boxes, balls and tubes.
namespace scctvr::mesh {

struct Vertex {
  float p[3], n[3], c[3];
};

struct Builder {
  std::vector<Vertex> v;
  void Tri(const xrmath::Vec3& a, const xrmath::Vec3& b, const xrmath::Vec3& c, const xrmath::Vec3& na, const xrmath::Vec3& nb,
           const xrmath::Vec3& nc, const xrmath::Vec3& col);
};

xrmath::Vec3 Add(const xrmath::Vec3& a, const xrmath::Vec3& b);
xrmath::Vec3 Mul(const xrmath::Vec3& a, double s);
xrmath::Vec3 Lerp(const xrmath::Vec3& a, const xrmath::Vec3& b, double t);

// A superellipsoid: centre, three half-axes (vectors), squareness e (1 = ellipsoid, smaller = boxier).
void Blob(Builder& b, const xrmath::Vec3& c, const xrmath::Vec3& ax, const xrmath::Vec3& ay, const xrmath::Vec3& az, double e,
          const xrmath::Vec3& col, int lat = 8, int lon = 12);
// A box-like blob aligned with the model's axes (half sizes hx, hy, hz).
void Box(Builder& b, const xrmath::Vec3& c, double hx, double hy, double hz, const xrmath::Vec3& col, double e = 0.3);
void Ball(Builder& b, const xrmath::Vec3& c, double r, const xrmath::Vec3& col);
// A tapered tube from a (radius r0) to z (radius r1).
void Tube(Builder& b, const xrmath::Vec3& a, const xrmath::Vec3& z, double r0, double r1, const xrmath::Vec3& col, int sides = 10);

// Moves vertices [from, end) by a pose: p -> q * (p * scale, x mirrored if mirror) + t (normals turned alike).
void Place(std::vector<Vertex>& v, size_t from, const xrmath::Quat& q, const xrmath::Vec3& t, double scale = 1.0, bool mirror = false);

}  // namespace scctvr::mesh
