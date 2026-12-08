#include "render/mesh.h"

#include <cmath>
#include <utility>

namespace scctvr::mesh {

using xrmath::Vec3;

void Builder::Tri(const Vec3& a, const Vec3& b, const Vec3& c, const Vec3& na, const Vec3& nb, const Vec3& nc, const Vec3& col) {
  for (auto [p, n] : {std::pair{a, na}, std::pair{b, nb}, std::pair{c, nc}})
    v.push_back({{float(p.x), float(p.y), float(p.z)}, {float(n.x), float(n.y), float(n.z)}, {float(col.x), float(col.y), float(col.z)}});
}

Vec3 Add(const Vec3& a, const Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 Mul(const Vec3& a, double s) { return {a.x * s, a.y * s, a.z * s}; }
Vec3 Lerp(const Vec3& a, const Vec3& b, double t) { return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t}; }

namespace {
double SPow(double x, double e) { return (x < 0 ? -1.0 : 1.0) * std::pow(std::fabs(x), e); }
}  // namespace

void Blob(Builder& b, const Vec3& c, const Vec3& ax, const Vec3& ay, const Vec3& az, double e, const Vec3& col, int lat, int lon) {
  const double lx = xrmath::Length(ax), ly = xrmath::Length(ay), lz = xrmath::Length(az);
  const Vec3 ux = Mul(ax, 1 / lx), uy = Mul(ay, 1 / ly), uz = Mul(az, 1 / lz);
  auto at = [&](int i, int j, Vec3& p, Vec3& n) {
    const double vang = -xrmath::kPi / 2 + xrmath::kPi * i / lat, uang = 2 * xrmath::kPi * j / lon;
    const double cv = std::cos(vang), sv = std::sin(vang), cu = std::cos(uang), su = std::sin(uang);
    const double x = SPow(cv, e) * SPow(cu, e), y = SPow(cv, e) * SPow(su, e), z = SPow(sv, e);
    p = Add(Add(Add(c, Mul(ax, x)), Mul(ay, y)), Mul(az, z));
    const double nx = SPow(cv, 2 - e) * SPow(cu, 2 - e) / lx, ny = SPow(cv, 2 - e) * SPow(su, 2 - e) / ly, nz = SPow(sv, 2 - e) / lz;
    n = xrmath::Normalize(Add(Add(Mul(ux, nx), Mul(uy, ny)), Mul(uz, nz)));
  };
  for (int i = 0; i < lat; ++i)
    for (int j = 0; j < lon; ++j) {
      Vec3 p00, p01, p10, p11, n00, n01, n10, n11;
      at(i, j, p00, n00), at(i, j + 1, p01, n01), at(i + 1, j, p10, n10), at(i + 1, j + 1, p11, n11);
      b.Tri(p00, p10, p11, n00, n10, n11, col);
      b.Tri(p00, p11, p01, n00, n11, n01, col);
    }
}

void Box(Builder& b, const Vec3& c, double hx, double hy, double hz, const Vec3& col, double e) {
  Blob(b, c, {hx, 0, 0}, {0, hy, 0}, {0, 0, hz}, e, col, 8, 12);
}

void Ball(Builder& b, const Vec3& c, double r, const Vec3& col) { Blob(b, c, {r, 0, 0}, {0, r, 0}, {0, 0, r}, 1.0, col, 6, 8); }

void Tube(Builder& b, const Vec3& a, const Vec3& z, double r0, double r1, const Vec3& col, int sides) {
  const Vec3 d = xrmath::Normalize(xrmath::Sub(z, a));
  const Vec3 helper = std::fabs(d.y) < 0.9 ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
  const Vec3 u = xrmath::Normalize(xrmath::Cross(d, helper)), w = xrmath::Cross(d, u);
  for (int s = 0; s < sides; ++s) {
    const double t0 = 2 * xrmath::kPi * s / sides, t1 = 2 * xrmath::kPi * (s + 1) / sides;
    const Vec3 n0 = Add(Mul(u, std::cos(t0)), Mul(w, std::sin(t0))), n1 = Add(Mul(u, std::cos(t1)), Mul(w, std::sin(t1)));
    const Vec3 a0 = Add(a, Mul(n0, r0)), a1 = Add(a, Mul(n1, r0)), b0 = Add(z, Mul(n0, r1)), b1 = Add(z, Mul(n1, r1));
    b.Tri(a0, b0, b1, n0, n0, n1, col);
    b.Tri(a0, b1, a1, n0, n1, n1, col);
  }
  // End caps (flat), so open tubes don't show their insides.
  for (int s = 0; s < sides; ++s) {
    const double t0 = 2 * xrmath::kPi * s / sides, t1 = 2 * xrmath::kPi * (s + 1) / sides;
    const Vec3 n0 = Add(Mul(u, std::cos(t0)), Mul(w, std::sin(t0))), n1 = Add(Mul(u, std::cos(t1)), Mul(w, std::sin(t1)));
    const Vec3 back = Mul(d, -1);
    b.Tri(a, Add(a, Mul(n0, r0)), Add(a, Mul(n1, r0)), back, back, back, col);
    b.Tri(z, Add(z, Mul(n1, r1)), Add(z, Mul(n0, r1)), d, d, d, col);
  }
}

void Place(std::vector<Vertex>& v, size_t from, const xrmath::Quat& q, const Vec3& t, double scale, bool mirror) {
  const double m = mirror ? -1.0 : 1.0;
  for (size_t i = from; i < v.size(); ++i) {
    Vertex& x = v[i];
    Vec3 p{x.p[0] * m * scale, x.p[1] * scale, x.p[2] * scale};
    Vec3 n{x.n[0] * m, x.n[1], x.n[2]};
    p = Add(xrmath::Rotate(q, p), t);
    n = xrmath::Rotate(q, n);
    x.p[0] = float(p.x), x.p[1] = float(p.y), x.p[2] = float(p.z);
    x.n[0] = float(n.x), x.n[1] = float(n.y), x.n[2] = float(n.z);
  }
}

}  // namespace scctvr::mesh
