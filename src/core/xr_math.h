#pragma once
#include <cmath>
#include <cstdint>

// Conversions between OpenXR and Unreal Engine 2 space. Pure math, unit-tested.
//
// OpenXR: right-handed, metres, +X right, +Y up, -Z forward. Orientation as a quaternion.
// UE2:    left-handed, units (SCCT: ~100 per metre), +X forward, +Y right, +Z up.
//         FRotator in 16-bit angle units (65536 = 360 deg); +Pitch looks up, +Yaw turns right,
//         +Roll lowers the right ear (from UE's rotation matrix: right axis Z = -sin(roll)*cos(pitch)).
namespace scctvr::xrmath {

constexpr double kPi = 3.14159265358979323846;
constexpr double kUnitsPerRadian = 65536.0 / (2.0 * kPi);

struct Vec3 { double x, y, z; };
struct Quat { double x, y, z, w; };
struct Rot { int32_t pitch, yaw, roll; };

inline Vec3 Rotate(const Quat& q, const Vec3& v) {
  // v' = q v q*, expanded.
  double tx = 2 * (q.y * v.z - q.z * v.y), ty = 2 * (q.z * v.x - q.x * v.z), tz = 2 * (q.x * v.y - q.y * v.x);
  return {v.x + q.w * tx + (q.y * tz - q.z * ty), v.y + q.w * ty + (q.z * tx - q.x * tz),
          v.z + q.w * tz + (q.x * ty - q.y * tx)};
}

// Hamilton product a*b: apply b first (in a's local frame), then a.
inline Quat Mul(const Quat& a, const Quat& b) {
  return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
          a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

// Rotation about the view's own X axis (OpenXR: +X right), positive = look up.
inline Quat PitchQuat(double radians) { return {std::sin(radians / 2), 0, 0, std::cos(radians / 2)}; }

// Frustum fitting for an engine that only renders symmetric frusta: tilt the render axis to the
// middle of the eye's vertical FOV, then pick the horizontal FOV so that, at this image aspect, the
// symmetric frustum contains the eye's whole FOV. All angles in radians, as OpenXR reports them
// (left/down negative).
struct FrustumFit {
  double tilt;     // Pitch of the render axis relative to the eye (negative = down).
  double halfH;    // Symmetric half-angles of the rendered frustum.
  double halfV;
};
inline FrustumFit FitSymmetric(double left, double right, double up, double down, double aspect, double maxHalfH) {
  FrustumFit f;
  f.tilt = (up + down) / 2;
  const double needV = (up - down) / 2;
  const double needH = std::fmax(-left, right);
  f.halfH = std::fmin(maxHalfH, std::fmax(needH, std::atan(std::tan(needV) * aspect)));
  f.halfV = std::atan(std::tan(f.halfH) / aspect);
  return f;
}

// SCCT's FovAngle is the horizontal FOV of a 4:3 frame; wider images get extra width with the
// height kept ("Hor+"): tan(actualH/2) = tan(FovAngle/2) * aspect / (4/3). Measured in PLAYTEST-2
// run 5: FovAngle 136.7 at 16:9 rendered 146.8 x 124.2. These convert between the two.
inline double GameFovForHorizontal(double horizontalDeg, double aspect) {
  return 2.0 * std::atan(std::tan(horizontalDeg * kPi / 360.0) * (4.0 / 3.0) / aspect) * 180.0 / kPi;
}
inline double HorizontalForGameFov(double fovAngleDeg, double aspect) {
  return 2.0 * std::atan(std::tan(fovAngleDeg * kPi / 360.0) * aspect / (4.0 / 3.0)) * 180.0 / kPi;
}

inline Quat Conjugate(const Quat& q) { return {-q.x, -q.y, -q.z, q.w}; }
inline double Dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

inline Vec3 Sub(const Vec3& a, const Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 Scale(const Vec3& a, double s) { return {a.x * s, a.y * s, a.z * s}; }
inline Vec3 Cross(const Vec3& a, const Vec3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline double Length(const Vec3& a) { return std::sqrt(Dot(a, a)); }
inline Vec3 Normalize(const Vec3& a) {
  const double l = Length(a);
  return l > 1e-12 ? Scale(a, 1.0 / l) : Vec3{0, 0, 0};
}

// Rotation whose local X, Y, Z axes are the given orthonormal (right-handed) vectors.
inline Quat QuatFromBasis(const Vec3& x, const Vec3& y, const Vec3& z) {
  const double m00 = x.x, m11 = y.y, m22 = z.z, tr = m00 + m11 + m22;
  Quat q;
  if (tr > 0) {
    const double s = std::sqrt(tr + 1.0) * 2;
    q = {(y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, 0.25 * s};
  } else if (m00 > m11 && m00 > m22) {
    const double s = std::sqrt(1.0 + m00 - m11 - m22) * 2;
    q = {0.25 * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s};
  } else if (m11 > m22) {
    const double s = std::sqrt(1.0 + m11 - m00 - m22) * 2;
    q = {(y.x + x.y) / s, 0.25 * s, (z.y + y.z) / s, (z.x - x.z) / s};
  } else {
    const double s = std::sqrt(1.0 + m22 - m00 - m11) * 2;
    q = {(z.x + x.z) / s, (z.y + y.z) / s, 0.25 * s, (x.y - y.x) / s};
  }
  return q;
}

// Pose for a thin flat strip (an OpenXR quad layer) drawn as a laser beam from `from` to `to`:
// its local Y runs along the beam, and it's turned about that axis to face `eye` as much as
// possible, so it always reads as a line. Returns the centre and orientation; height = length.
inline void BeamPose(const Vec3& from, const Vec3& to, const Vec3& eye, Vec3& centre, Quat& rot, double& length) {
  const Vec3 along = Sub(to, from);
  length = Length(along);
  centre = Scale(Vec3{from.x + to.x, from.y + to.y, from.z + to.z}, 0.5);
  const Vec3 y = Normalize(along);
  Vec3 toEye = Sub(eye, centre);
  Vec3 z = Normalize(Sub(toEye, Scale(y, Dot(toEye, y))));
  if (Length(z) < 0.5) z = Normalize(Cross(y, std::fabs(y.x) < 0.9 ? Vec3{1, 0, 0} : Vec3{0, 0, 1}));
  const Vec3 x = Cross(y, z);
  rot = QuatFromBasis(x, y, z);
}

// Where a ray hits a rectangle (OpenXR quad layer: centred on `quadPos`, facing its local +Z, size
// w x h metres). u runs 0..1 left to right, v 0..1 top to bottom (image coordinates). Returns false
// if the ray points away or misses the rectangle.
inline bool RayHitsQuad(const Vec3& origin, const Quat& rayRot, const Vec3& quadPos, const Quat& quadRot, double w,
                        double h, double& u, double& v) {
  const Vec3 dir = Rotate(rayRot, {0, 0, -1});  // OpenXR aim pose points down its -Z.
  const Vec3 n = Rotate(quadRot, {0, 0, 1});
  const double denom = Dot(dir, n);
  if (std::fabs(denom) < 1e-6) return false;
  const Vec3 toQuad{quadPos.x - origin.x, quadPos.y - origin.y, quadPos.z - origin.z};
  const double t = Dot(toQuad, n) / denom;
  if (t <= 0) return false;
  const Vec3 hit{origin.x + dir.x * t - quadPos.x, origin.y + dir.y * t - quadPos.y, origin.z + dir.z * t - quadPos.z};
  const Vec3 local = Rotate(Conjugate(quadRot), hit);
  u = local.x / w + 0.5;
  v = 0.5 - local.y / h;
  return u >= 0 && u <= 1 && v >= 0 && v <= 1;
}

// Change of basis XR -> UE (vectors and positions; positions still in metres).
inline Vec3 XrToUe(const Vec3& v) { return {-v.z, v.x, v.y}; }

inline int32_t ToUnits(double radians) { return static_cast<int32_t>(std::lround(radians * kUnitsPerRadian)); }
inline double ToRadians(int32_t units) { return units / kUnitsPerRadian; }

// Orientation -> UE rotator, via the forward/right/up axes so no Euler-order guessing is involved.
inline Rot QuatToRot(const Quat& q) {
  Vec3 f = XrToUe(Rotate(q, {0, 0, -1}));
  Vec3 r = XrToUe(Rotate(q, {1, 0, 0}));
  Vec3 u = XrToUe(Rotate(q, {0, 1, 0}));
  double yaw = std::atan2(f.y, f.x);
  double pitch = std::atan2(f.z, std::sqrt(f.x * f.x + f.y * f.y));
  double roll = std::atan2(-r.z, u.z);
  return {ToUnits(pitch), ToUnits(yaw), ToUnits(roll)};
}

// Rotate a UE vector about +Z (world up) by a UE yaw.
inline Vec3 YawRotate(const Vec3& v, int32_t yaw) {
  double a = ToRadians(yaw), c = std::cos(a), s = std::sin(a);
  return {v.x * c - v.y * s, v.x * s + v.y * c, v.z};
}

// Vertical FOV for a symmetric frustum with horizontal FOV `hfovDeg` on an image of aspect w/h.
inline double VerticalFovDeg(double hfovDeg, double aspect) {
  return 2.0 * std::atan(std::tan(hfovDeg * kPi / 360.0) / aspect) * 180.0 / kPi;
}

}  // namespace scctvr::xrmath
