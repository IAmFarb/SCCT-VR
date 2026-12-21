#include "body/hand_palette.h"

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <map>
#include <mutex>
#include <vector>

#include "core/mod.h"
#include "diagnostics/log.h"

namespace scctvr::camera {
bool EyeCamera(int pass, double loc[3], int32_t rot[3]);
bool CurrentMapping(double base[3], int32_t& yaw);
}

namespace scctvr::handpal {

using xrmath::Vec3;

Affine Mul(const Affine& a, const Affine& b) {
  Affine r;
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
    r.t[i] = a.m[i][0] * b.t[0] + a.m[i][1] * b.t[1] + a.m[i][2] * b.t[2] + a.t[i];
  }
  return r;
}

Affine Inverse(const Affine& a) {
  const double(&m)[3][3] = a.m;
  const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                     m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
  Affine r;
  if (std::fabs(det) < 1e-12) return r;
  const double id = 1 / det;
  r.m[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) * id;
  r.m[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * id;
  r.m[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * id;
  r.m[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) * id;
  r.m[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * id;
  r.m[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * id;
  r.m[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) * id;
  r.m[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * id;
  r.m[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * id;
  for (int i = 0; i < 3; ++i) r.t[i] = -(r.m[i][0] * a.t[0] + r.m[i][1] * a.t[1] + r.m[i][2] * a.t[2]);
  return r;
}

Vec3 Apply(const Affine& a, const Vec3& v) {
  return {a.m[0][0] * v.x + a.m[0][1] * v.y + a.m[0][2] * v.z + a.t[0], a.m[1][0] * v.x + a.m[1][1] * v.y + a.m[1][2] * v.z + a.t[1],
          a.m[2][0] * v.x + a.m[2][1] * v.y + a.m[2][2] * v.z + a.t[2]};
}

Affine CameraFromWorld(const double loc[3], const int32_t rot[3]) {
  const double p = rot[0] / xrmath::kUnitsPerRadian, y = rot[1] / xrmath::kUnitsPerRadian, l = rot[2] / xrmath::kUnitsPerRadian;
  const double sp = std::sin(p), cp = std::cos(p), sy = std::sin(y), cy = std::cos(y), sr = std::sin(l), cr = std::cos(l);
  const double ax[3][3] = {{cp * cy, cp * sy, sp},                                         // Forward (UE X).
                           {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp},     // Right (Y).
                           {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp}};  // Up (Z).
  Affine a;
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) a.m[i][j] = ax[i][j];
    a.t[i] = -(ax[i][0] * loc[0] + ax[i][1] * loc[1] + ax[i][2] * loc[2]);
  }
  return a;
}

namespace {

constexpr int kSlots = 19;

struct Chunk {
  float prev[57][4] = {};
  bool havePrev = false;
  uint32_t group[kProbeCount] = {};  // Slots that halved with each probe.
  float base[57][4] = {};            // The palette before the current probe.
  int baseProbe = -1;
  unsigned frame = 0, baseFrame = 0;  // Draws of this chunk in this pass; the one the base came from.
  Affine handK[2];                    // 7p: each hand slot's offset from his hand bone (learned, averaged).
  bool haveK[2] = {false, false};
  unsigned kFrame[2] = {0, 0};        // 7q: the frame each K last moved (the same frame's other draws reuse it).
  unsigned kLearned[2] = {0, 0};      // 9b: still frames K has learned from; past body.palm_learn_frames it's kept as it is.
  Affine lastBone[2];                 // 7z: his hand bone at the last frame (K learns only while it holds still).
  bool haveLastBone[2] = {false, false};
  // 7z: each finger slot against his palm, recorded open (curl ~0) and closed (curl ~1) while no gun is out and his
  // hand is still; his fingers are then drawn from these, blended by the curl, not from the game's animation.
  Affine recOpen[kSlots], recClosed[kSlots];
  uint32_t haveOpen = 0, haveClosed = 0;
  // 7z: from the finger probes - each hand's finger slots against its palm just before the first finger turned (one
  // still moment, the same for both eyes), and each finger joint's 45-degree turn in palm space.
  Affine rel0[2][kSlots];
  bool haveRel0[2] = {false, false};
  Affine joint[kProbeCount];
  uint64_t haveJoint = 0;
  int8_t cluster[kProbeCount][kSlots];  // 8f: which of the probe's turn groups each slot turned with (-1: none).
  uint32_t shared[kProbeCount] = {};    // 8j: slots that turned for another finger of the same hand too - no finger's.
  Chunk() { memset(cluster, -1, sizeof cluster); }
};

struct Sample {
  Vec3 pivot, bone, parent;  // Palette space; the bone and its parent in the pass's camera space.
};

std::mutex g_mutex;
std::map<unsigned, Chunk> g_chunks;  // By chunk and pass (the palettes differ per eye).
int g_probe = -1;
Vec3 g_probeBone, g_probeParent;
std::vector<Sample> g_samples[kProbeCount];
int g_turnHits[kProbeCount] = {};  // 7q: slots found by a finger probe's turn.
constexpr int kClusters = 4;  // 8f: a finger probe's turns, grouped (see TurnCluster).
struct Clusters {
  int n = 0;
  Affine turn[kClusters];
  int count[kClusters] = {};
  bool wholeChunk[kClusters] = {};  // 8h: over 6 slots of one chunk turned with it - a body section, never a finger.
} g_clusters[kProbeCount];
bool g_fitted = false;
Affine g_palFromCam;  // Camera space -> palette space.
Targets g_targets;
std::atomic<bool> g_exportWant{false};  // 8h: the hand editor's capture.
std::atomic<bool> g_learned{false};     // 8p: a finger's open pose learned since the last save.
struct KeptK {
  bool have = false;
  Affine k;
};
KeptK g_kKept[2];  // 9b: each hand's palm offset once learnt (a new draw of his starts from it).
HandExport g_lastExport;

Affine FromRegs(const float r[57][4], int slot) {
  Affine a;
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) a.m[i][j] = r[slot * 3 + i][j];
    a.t[i] = r[slot * 3 + i][3];
  }
  return a;
}
void ToRegs(const Affine& a, float r[57][4], int slot) {
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) r[slot * 3 + i][j] = static_cast<float>(a.m[i][j]);
    r[slot * 3 + i][3] = static_cast<float>(a.t[i]);
  }
}
double ColumnScale(const Affine& a) { return std::sqrt(a.m[0][0] * a.m[0][0] + a.m[1][0] * a.m[1][0] + a.m[2][0] * a.m[2][0]); }
Affine Point(const Vec3& p) {
  Affine a;
  for (auto& row : a.m) row[0] = row[1] = row[2] = 0;
  a.t[0] = p.x, a.t[1] = p.y, a.t[2] = p.z;
  return a;
}

// dst = s R src + t (R a rotation, or a rotation with x mirrored if that fits better), by Horn's quaternion method.
double FitSimilarity(const std::vector<Vec3>& src, const std::vector<Vec3>& dst, Affine& out) {
  double best = 1e18;
  const size_t n = src.size();
  if (n < 3) return best;
  for (int mirror = 0; mirror < 2; ++mirror) {
    std::vector<Vec3> l(n);
    Vec3 lc{0, 0, 0}, wc{0, 0, 0};
    for (size_t i = 0; i < n; ++i) {
      l[i] = {mirror ? -src[i].x : src[i].x, src[i].y, src[i].z};
      lc = {lc.x + l[i].x / n, lc.y + l[i].y / n, lc.z + l[i].z / n};
      wc = {wc.x + dst[i].x / n, wc.y + dst[i].y / n, wc.z + dst[i].z / n};
    }
    double S[3][3] = {}, la = 0, wa = 0;
    for (size_t i = 0; i < n; ++i) {
      const double a[3] = {l[i].x - lc.x, l[i].y - lc.y, l[i].z - lc.z}, b[3] = {dst[i].x - wc.x, dst[i].y - wc.y, dst[i].z - wc.z};
      for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) S[r][c] += a[r] * b[c];
      la += a[0] * a[0] + a[1] * a[1] + a[2] * a[2], wa += b[0] * b[0] + b[1] * b[1] + b[2] * b[2];
    }
    if (la < 1e-9) continue;
    const double scale = std::sqrt(wa / la);
    const double N[4][4] = {{S[0][0] + S[1][1] + S[2][2], S[1][2] - S[2][1], S[2][0] - S[0][2], S[0][1] - S[1][0]},
                            {S[1][2] - S[2][1], S[0][0] - S[1][1] - S[2][2], S[0][1] + S[1][0], S[2][0] + S[0][2]},
                            {S[2][0] - S[0][2], S[0][1] + S[1][0], -S[0][0] + S[1][1] - S[2][2], S[1][2] + S[2][1]},
                            {S[0][1] - S[1][0], S[2][0] + S[0][2], S[1][2] + S[2][1], -S[0][0] - S[1][1] + S[2][2]}};
    double shift = 0;
    for (auto& row : N)
      for (double v : row) shift += std::fabs(v);
    double q[4] = {1, 0.1, 0.1, 0.1};
    for (int it = 0; it < 500; ++it) {
      double nq[4];
      for (int r = 0; r < 4; ++r) nq[r] = shift * q[r] + N[r][0] * q[0] + N[r][1] * q[1] + N[r][2] * q[2] + N[r][3] * q[3];
      const double len = std::sqrt(nq[0] * nq[0] + nq[1] * nq[1] + nq[2] * nq[2] + nq[3] * nq[3]);
      for (int r = 0; r < 4; ++r) q[r] = nq[r] / len;
    }
    const double w = q[0], x = q[1], y = q[2], z = q[3];
    const double R[3][3] = {{w * w + x * x - y * y - z * z, 2 * (x * y - w * z), 2 * (x * z + w * y)},
                            {2 * (x * y + w * z), w * w - x * x + y * y - z * z, 2 * (y * z - w * x)},
                            {2 * (x * z - w * y), 2 * (y * z + w * x), w * w - x * x - y * y + z * z}};
    Affine a;
    for (int r = 0; r < 3; ++r)
      for (int c = 0; c < 3; ++c) a.m[r][c] = scale * R[r][c] * (c == 0 && mirror ? -1 : 1);
    const Vec3 rc = Apply(a, {mirror ? -lc.x : lc.x, lc.y, lc.z});
    a.t[0] = wc.x - rc.x, a.t[1] = wc.y - rc.y, a.t[2] = wc.z - rc.z;
    double err = 0;
    for (size_t i = 0; i < n; ++i) {
      const Vec3 p = Apply(a, src[i]);
      err += (p.x - dst[i].x) * (p.x - dst[i].x) + (p.y - dst[i].y) * (p.y - dst[i].y) + (p.z - dst[i].z) * (p.z - dst[i].z);
    }
    err = std::sqrt(err / n);
    LOG_I("hands", "camera -> palette fit%s: scale %.3f, error %.2f", mirror ? " (mirrored)" : "", scale, err);
    if (err < best) best = err, out = a;
  }
  return best;
}

// 6n: the body shader (vs_1_1, disassembled) skins with the palette, then oPos = r8 * c8..c11: one matrix from palette
// space to clip space for the eye. With the eye camera known (location, axes: forward, right, up), its rows give the
// palette -> world transform w = s R p + t:  c8 = sx (right . (w - cam)),  c9 = sy (up . (w - cam)),  c11 = forward . (w - cam)
// (c10 ~ c11 for a perspective camera). False for any other kind of pass (a shadow map from a light).
bool WorldFromPalette(const float mvp[4][4], const double loc[3], const int32_t rot[3], Affine& out) {
  const Vec3 rowX{mvp[0][0], mvp[0][1], mvp[0][2]}, rowY{mvp[1][0], mvp[1][1], mvp[1][2]}, rowW{mvp[3][0], mvp[3][1], mvp[3][2]};
  const double s = xrmath::Length(rowW), lx = xrmath::Length(rowX), ly = xrmath::Length(rowY);
  if (s < 1e-6 || lx < 1e-6 || ly < 1e-6) return false;
  const Vec3 zw{mvp[2][0] - mvp[3][0], mvp[2][1] - mvp[3][1], mvp[2][2] - mvp[3][2]};
  if (xrmath::Length(zw) > 0.05 * s) return false;  // Not a camera-like projection.
  const Affine cam = CameraFromWorld(loc, rot);  // Rows: forward, right, up.
  const Vec3 fw{cam.m[0][0], cam.m[0][1], cam.m[0][2]}, rw{cam.m[1][0], cam.m[1][1], cam.m[1][2]}, uw{cam.m[2][0], cam.m[2][1], cam.m[2][2]};
  const Vec3 fp = xrmath::Scale(rowW, 1 / s), rp = xrmath::Scale(rowX, 1 / lx), up = xrmath::Scale(rowY, 1 / ly);
  const double sx = lx / s, sy = ly / s;
  // R = fw fp^T + rw rp^T + uw up^T (palette directions -> world), times s.
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j)
      out.m[i][j] = s * ((&fw.x)[i] * (&fp.x)[j] + (&rw.x)[i] * (&rp.x)[j] + (&uw.x)[i] * (&up.x)[j]);
  const double dr = mvp[0][3] / sx, du = mvp[1][3] / sy, df = mvp[3][3];
  for (int i = 0; i < 3; ++i) out.t[i] = loc[i] + (&rw.x)[i] * dr + (&uw.x)[i] * du + (&fw.x)[i] * df;
  static DWORD lastLog = 0;
  if (GetTickCount() - lastLog > 3000)
    lastLog = GetTickCount(), LOG_I("hands", "palette -> world: scale %.3f, origin (%.1f %.1f %.1f), axes ortho %.3f %.3f %.3f", s, out.t[0], out.t[1],
                                     out.t[2], xrmath::Dot(fp, rp), xrmath::Dot(fp, up), xrmath::Dot(rp, up));
  return true;
}

}  // namespace

void Reset() {
  std::lock_guard lock(g_mutex);
  g_chunks.clear();
  g_probe = -1;
  for (auto& s : g_samples) s.clear();
  for (int& h : g_turnHits) h = 0;
  for (auto& cl : g_clusters) cl = {};
  g_fitted = false;
  g_targets = {};
  g_kKept[0] = g_kKept[1] = KeptK{};  // 9b: learnt afresh for the next level.
}

// 8m (user: "find what keeps causing the models to break when I alt tab ... the sam hands moving when I walk bug"): an
// alt-tab makes the game build its device again, and his hands were probed afresh each time - the log showed a run
// taken while he moved (the right forearm's probe caught finger slots). His skeleton and its palette slots don't change
// with the device, so what the probes learned is kept over it and put back for the same Sam.
namespace {
struct Kept {
  bool have = false;
  std::map<unsigned, Chunk> chunks;
  std::vector<Sample> samples[kProbeCount];
  int turnHits[kProbeCount] = {};
  Clusters clusters[kProbeCount];
  bool fitted = false;
  Affine palFromCam;
} g_kept;
}  // namespace

void Keep() {
  std::lock_guard lock(g_mutex);
  g_kept.have = !g_chunks.empty();
  g_kept.chunks = g_chunks;
  for (auto& c : g_kept.chunks) c.second.havePrev = false, c.second.baseProbe = -1;
  for (int i = 0; i < kProbeCount; ++i) g_kept.samples[i] = g_samples[i], g_kept.turnHits[i] = g_turnHits[i], g_kept.clusters[i] = g_clusters[i];
  g_kept.fitted = g_fitted, g_kept.palFromCam = g_palFromCam;
}
bool Restore() {
  std::lock_guard lock(g_mutex);
  if (!g_kept.have) return false;
  g_chunks = g_kept.chunks;
  for (int i = 0; i < kProbeCount; ++i) g_samples[i] = g_kept.samples[i], g_turnHits[i] = g_kept.turnHits[i], g_clusters[i] = g_kept.clusters[i];
  g_fitted = g_kept.fitted, g_palFromCam = g_kept.palFromCam;
  g_probe = -1;
  return true;
}
void DropKept() {
  std::lock_guard lock(g_mutex);
  g_kept = Kept{};
}

// 8o (user: "the hand model placement is completely different and the fingers are different" - the hand editor against the
// game): his fingers' still pose (rel0) and his palm against his hand bone (K) were measured afresh each session from
// whatever his animation was doing then, so the editor's capture (one session) and the game (another) bent the same joint
// degrees from different starting poses and pinned his palm differently. What the probes learn is now saved per outfit
// (SCCTVR\sam_hands.bin, matched by his draws' chunk keys) and used again in later sessions instead of probing, so one
// reference holds everywhere; a session with no match probes and saves.
namespace {
constexpr uint32_t kSaveMagic = 0x50484353;  // "SCHP"
constexpr uint32_t kSaveVersion = 5;  // 8p: 3 - level 2's were measured with his draws mistaken (and had replaced level 1's).
// 9b: 4 - each set names its outfit (Sam's mesh): 3's were told apart only by where his pieces start in the game's
// buffers, and the bank's took another outfit's set (user: level 3's hands "bent or misplaced") - and could overwrite one.
// 9c: 5 - each set names its outfit AND level ("SamA@01_Lighthouse"): a 4 set could be another level's (Hokkaido's were
// saved as level 1's outfit's after a level change taken for an alt-tab), and the same outfit sits elsewhere in the game's
// buffers on each level anyway. Each level is measured once by itself; the finger and grip settings are the same everywhere.
struct SavedSet {
  std::vector<unsigned> keys;  // Sorted chunk keys (chunk * 4 + pass + 1).
  std::string outfit;          // 9b: Sam's mesh then.
  Kept data;
};
std::vector<SavedSet> g_saved;
bool g_savedLoaded = false;
std::wstring SavePath() { return mod::DataDir() + L"\\sam_hands.bin"; }
template <typename T>
bool Rd(FILE* f, T& v) { return fread(&v, sizeof v, 1, f) == 1; }
template <typename T>
void Wr(FILE* f, const T& v) { fwrite(&v, sizeof v, 1, f); }
// `sets` saved sets read from `f` into `out` (a version 3 file has no outfit names).
void ReadSets(FILE* f, uint32_t sets, bool named, std::vector<SavedSet>& out) {
  for (uint32_t s = 0; s < sets; ++s) {
    SavedSet set;
    uint32_t n = 0;
    if (!Rd(f, n) || n > 4096) break;
    bool ok = true;
    for (uint32_t i = 0; i < n && ok; ++i) {
      unsigned key = 0;
      Chunk c;
      ok = Rd(f, key) && Rd(f, c);
      if (ok) set.keys.push_back(key), set.data.chunks[key] = c;
    }
    for (int p = 0; p < kProbeCount && ok; ++p) {
      uint32_t m = 0;
      ok = Rd(f, m) && m <= 64;
      for (uint32_t i = 0; i < m && ok; ++i) {
        Sample sm;
        ok = Rd(f, sm);
        if (ok) set.data.samples[p].push_back(sm);
      }
      ok = ok && Rd(f, set.data.turnHits[p]) && Rd(f, set.data.clusters[p]);
    }
    ok = ok && Rd(f, set.data.fitted) && Rd(f, set.data.palFromCam);
    if (named) {
      uint32_t len = 0;
      ok = ok && Rd(f, len) && len < 256;
      if (ok) set.outfit.resize(len), ok = len == 0 || fread(set.outfit.data(), 1, len, f) == len;
    }
    if (!ok) break;
    set.data.have = true;
    std::sort(set.keys.begin(), set.keys.end());
    out.push_back(std::move(set));
  }
}
void WriteSaved();
void LoadSaved() {
  if (g_savedLoaded) return;
  g_savedLoaded = true;
  // 8p: the first build wrote it beside the folder (System\SCCTVRsam_hands.bin, a lost backslash): moved in.
  const std::wstring old = mod::DataDir() + L"sam_hands.bin";
  if (GetFileAttributesW(SavePath().c_str()) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES)
    MoveFileW(old.c_str(), SavePath().c_str());
  FILE* f = nullptr;
  if (_wfopen_s(&f, SavePath().c_str(), L"rb") || !f) return;
  uint32_t magic = 0, version = 0, chunkSize = 0, sets = 0;
  const bool read = Rd(f, magic) && Rd(f, version) && Rd(f, chunkSize) && Rd(f, sets);
  if (read && magic == kSaveMagic && version != kSaveVersion) {  // 9b: an older file: kept aside, each outfit measured again once.
    fclose(f);
    const std::wstring aside = SavePath() + L".v" + std::to_wstring(version);
    CopyFileW(SavePath().c_str(), aside.c_str(), FALSE);
    LOG_I("hands", "sam_hands.bin is from an older version (%u): kept as sam_hands.bin.v%u; each outfit's hands are measured again once", version, version);
    return;
  }
  if (read && magic == kSaveMagic && version == kSaveVersion && chunkSize == sizeof(Chunk) && sets < 64) ReadSets(f, sets, true, g_saved);
  fclose(f);
  LOG_I("hands", "saved hand measurements: %zu outfit-and-level set(s) (sam_hands.bin)", g_saved.size());
  {  // 9c (user: level 1's hand "the wrong hand"; the others, measured fresh that session, right): level 1's set - the one
     // saved in the session before - deleted once, so it's measured afresh too. A marker file keeps it to once.
    const std::wstring marker = SavePath() + L".level1-remeasured";
    if (GetFileAttributesW(marker.c_str()) == INVALID_FILE_ATTRIBUTES) {
      const size_t was = g_saved.size();
      g_saved.erase(std::remove_if(g_saved.begin(), g_saved.end(), [](const SavedSet& s) { return s.outfit.find("@01_Lighthouse") != std::string::npos; }), g_saved.end());
      if (g_saved.size() != was) WriteSaved(), LOG_I("hands", "level 1's saved hand measurement deleted once: it's measured afresh");
      if (FILE* m = nullptr; !_wfopen_s(&m, marker.c_str(), L"wb") && m) fclose(m);
    }
  }
  {  // 9c (user: level 1's fresh measurement broke its hands - level 3's right): level 1's set deleted once more, so it
     // takes another level's (RestoreSaved).
    const std::wstring marker = SavePath() + L".level1-from-other-level";
    if (GetFileAttributesW(marker.c_str()) == INVALID_FILE_ATTRIBUTES) {
      const size_t was = g_saved.size();
      g_saved.erase(std::remove_if(g_saved.begin(), g_saved.end(), [](const SavedSet& s) { return s.outfit.find("@01_Lighthouse") != std::string::npos; }), g_saved.end());
      if (g_saved.size() != was) WriteSaved(), LOG_I("hands", "level 1's own hand measurement deleted: it takes another level's of the same outfit");
      if (FILE* m = nullptr; !_wfopen_s(&m, marker.c_str(), L"wb") && m) fclose(m);
    }
  }
  {  // 9c (user's clip: level 2's hands wrong): its own set, measured there afresh, deleted once - it's never to be used.
    const std::wstring marker = SavePath() + L".level2-dropped";
    if (GetFileAttributesW(marker.c_str()) == INVALID_FILE_ATTRIBUTES) {
      const size_t was = g_saved.size();
      g_saved.erase(std::remove_if(g_saved.begin(), g_saved.end(), [](const SavedSet& s) { return s.outfit.find("@02_Cargoship") != std::string::npos; }), g_saved.end());
      if (g_saved.size() != was) WriteSaved(), LOG_I("hands", "level 2's own (wrong) hand measurement deleted");
      if (FILE* m = nullptr; !_wfopen_s(&m, marker.c_str(), L"wb") && m) fclose(m);
    }
  }
}
void WriteSaved() {
  FILE* f = nullptr;
  if (_wfopen_s(&f, SavePath().c_str(), L"wb") || !f) return;
  Wr(f, kSaveMagic), Wr(f, kSaveVersion), Wr(f, static_cast<uint32_t>(sizeof(Chunk))), Wr(f, static_cast<uint32_t>(g_saved.size()));
  for (const SavedSet& set : g_saved) {
    Wr(f, static_cast<uint32_t>(set.keys.size()));
    for (unsigned key : set.keys) Wr(f, key), Wr(f, set.data.chunks.at(key));
    for (int p = 0; p < kProbeCount; ++p) {
      Wr(f, static_cast<uint32_t>(set.data.samples[p].size()));
      for (const Sample& sm : set.data.samples[p]) Wr(f, sm);
      Wr(f, set.data.turnHits[p]), Wr(f, set.data.clusters[p]);
    }
    Wr(f, set.data.fitted), Wr(f, set.data.palFromCam);
    Wr(f, static_cast<uint32_t>(set.outfit.size()));
    if (!set.outfit.empty()) fwrite(set.outfit.data(), 1, set.outfit.size(), f);
  }
  fclose(f);
}
std::vector<unsigned> CurrentKeys() {
  std::vector<unsigned> keys;
  for (const auto& c : g_chunks) keys.push_back(c.first);
  return keys;
}
}  // namespace

std::atomic<bool> g_measureFresh{false};  // 9c: MEASURE THIS LEVEL'S HANDS AGAIN - no other level's set for it.

bool RestoreSaved(const std::string& outfit) {
  std::lock_guard lock(g_mutex);
  LoadSaved();
  const bool fresh = g_measureFresh.exchange(false);
  const std::vector<unsigned> now = CurrentKeys();
  if (now.empty()) return false;
  // His draws now (in both eyes) must all be ones the saved set measured.
  auto covers = [&](const SavedSet& set) {
    return std::all_of(now.begin(), now.end(), [&](unsigned k) { return std::binary_search(set.keys.begin(), set.keys.end(), k); });
  };
  auto use = [&](const SavedSet& set) {
    g_chunks = set.data.chunks;
    for (int i = 0; i < kProbeCount; ++i) g_samples[i] = set.data.samples[i], g_turnHits[i] = set.data.turnHits[i], g_clusters[i] = set.data.clusters[i];
    g_fitted = set.data.fitted, g_palFromCam = set.data.palFromCam;
    g_probe = -1;
  };
  // 9c (user: level 2's hands wrong, measured there afresh - "Force the level 1 hands in EVERY LEVEL NO EXCEPTIONS"): he
  // wears level 1's outfit everywhere, so level 1's measurements of it are used on every level once level 1 has them.
  // (Level 1's own are measured afresh only by MEASURE THIS LEVEL'S HANDS AGAIN there.)
  const size_t at = outfit.find('@');
  const bool level1 = outfit.find("@01_Lighthouse") != std::string::npos;
  if (at != std::string::npos && !(level1 && fresh)) {
    const std::string l1 = outfit.substr(0, at) + "@01_Lighthouse";
    for (const SavedSet& set : g_saved) {
      if (set.outfit != l1) continue;
      // 9c (user: "Yes level 1 hands for each level"): used even where they don't cover all his draws - a draw it never
      // measured is left as the game draws it (an empty chunk: no hand slots).
      int missing = 0;
      for (unsigned k : now) missing += !std::binary_search(set.keys.begin(), set.keys.end(), k);
      use(set);
      if (missing) LOG_W("hands", "%s: level 1's hand measurements used, %d of Sam's %zu draws here not in them (left as the game draws them)",
                         outfit.c_str(), missing, now.size());
      else if (!level1) LOG_I("hands", "%s: level 1's hand measurements used (as on every level)", outfit.c_str());
      return true;
    }
  }
  for (const SavedSet& set : g_saved)
    if (set.outfit == outfit && covers(set)) return use(set), true;  // 9b: his own outfit's (and level's) measurements.
  // 9c (user: level 1's hands broken - stretched shards - after it was measured afresh; level 3's, the same outfit
  // measured there, right): level 1 without a set of its own takes another level's of the same outfit. Not when its hands
  // are being measured again on purpose.
  if (at == std::string::npos || !level1 || fresh) return false;
  for (auto it = g_saved.rbegin(); it != g_saved.rend(); ++it)  // The newest first.
    if (const SavedSet& set = *it; set.outfit.compare(0, at + 1, outfit, 0, at + 1) == 0 && set.outfit != outfit && covers(set)) {
      use(set);
      LOG_I("hands", "%s: %s's hand measurements used (the same outfit)", outfit.c_str(), set.outfit.c_str());
      return true;
    }
  return false;
}
bool LearnedSinceSave() { return g_learned.load(); }
void ForgetSaved(const std::string& outfit) {
  std::lock_guard lock(g_mutex);
  LoadSaved();
  const size_t was = g_saved.size();
  g_saved.erase(std::remove_if(g_saved.begin(), g_saved.end(), [&](const SavedSet& s) { return s.outfit == outfit; }), g_saved.end());
  if (g_saved.size() != was) WriteSaved();
  g_measureFresh = true;
  LOG_I("hands", "saved hand measurements for %s %s", outfit.c_str(), g_saved.size() != was ? "deleted: measured afresh" : "- none were saved");
}
void SaveCurrent(const std::string& outfit) {
  std::lock_guard lock(g_mutex);
  g_learned = false;
  LoadSaved();
  if (g_chunks.empty()) return;
  SavedSet set;
  set.outfit = outfit;
  set.keys = CurrentKeys();
  set.data.have = true;
  set.data.chunks = g_chunks;
  for (auto& c : set.data.chunks) c.second.havePrev = false, c.second.baseProbe = -1;
  for (int i = 0; i < kProbeCount; ++i) set.data.samples[i] = g_samples[i], set.data.turnHits[i] = g_turnHits[i], set.data.clusters[i] = g_clusters[i];
  set.data.fitted = g_fitted, set.data.palFromCam = g_palFromCam;
  // 9c: one set per outfit and level - the same one measured again replaces it.
  auto same = std::find_if(g_saved.begin(), g_saved.end(), [&](const SavedSet& s) { return s.outfit == set.outfit; });
  if (same != g_saved.end()) *same = std::move(set);
  else g_saved.push_back(std::move(set));
  WriteSaved();
  LOG_I("hands", "hand measurements saved (%zu outfit-and-level set(s) in sam_hands.bin)", g_saved.size());
}

void SetProbe(int probe, const Vec3& bone, const Vec3& parent) {
  std::lock_guard lock(g_mutex);
  g_probe = probe, g_probeBone = bone, g_probeParent = parent;
}

int ProbeSamples(int probe) {
  std::lock_guard lock(g_mutex);
  return probe >= 0 && probe < kProbeCount ? static_cast<int>(g_samples[probe].size()) + g_turnHits[probe] : 0;
}

double Fit() {
  std::lock_guard lock(g_mutex);
  std::vector<Vec3> pivots, bones, parents;
  for (const auto& list : g_samples)
    for (const Sample& s : list) pivots.push_back(s.pivot), bones.push_back(s.bone), parents.push_back(s.parent);
  Affine a, b;
  const double eb = FitSimilarity(bones, pivots, a), ep = FitSimilarity(parents, pivots, b);
  LOG_I("hands", "%zu samples: fit to the probed bones %.2f, to their parent joints %.2f", pivots.size(), eb, ep);
  g_palFromCam = eb <= ep ? a : b;
  const double err = std::min(eb, ep);
  for (size_t i = 0; i < pivots.size() && i < 40; i += 3) {
    const Vec3 q = Apply(g_palFromCam, eb <= ep ? bones[i] : parents[i]);
    LOG_I("hands", "sample %zu: pivot (%.1f %.1f %.1f) predicted (%.1f %.1f %.1f)", i, pivots[i].x, pivots[i].y, pivots[i].z, q.x, q.y, q.z);
  }
  for (const auto& [key, c] : g_chunks)  // 6o: which slots each hand and arm owns, per chunk and pass.
    if (c.group[kLHand] | c.group[kRHand] | c.group[kLForearm] | c.group[kRForearm] | c.group[kLClavicle] | c.group[kRClavicle])
      LOG_I("hands", "chunk %u pass %d: L hand %05X forearm %05X arm %05X | R hand %05X forearm %05X arm %05X", key / 4, int(key % 4) - 1,
            c.group[kLHand], c.group[kLForearm], c.group[kLClavicle], c.group[kRHand], c.group[kRForearm], c.group[kRClavicle]);
  g_fitted = true;
  return err;
}

void Publish(const Targets& t) {
  std::lock_guard lock(g_mutex);
  g_targets = t;
}

// 7y (user: "my hands aren't moving but if I move too fast sams hands tend to move away from where my hands are"): the
// targets are made in the game tick, before Sam moves that tick, with the last view's tracking -> world mapping; his
// body is drawn after he moved, with a new mapping. Everything published is moved by the change of mapping
// (world = base + yaw turn of the tracking point), so the hands stay on the controllers at any speed.
Targets AtDraw(const Targets& t) {
  double base[3];
  int32_t yaw = 0;
  if (!t.haveMap || !camera::CurrentMapping(base, yaw)) return t;
  const double a = (yaw - t.mapYaw) / xrmath::kUnitsPerRadian, c = std::cos(a), s = std::sin(a);
  Affine d;  // w' = base + R (w - base_then).
  d.m[0][0] = c, d.m[0][1] = -s, d.m[0][2] = 0;
  d.m[1][0] = s, d.m[1][1] = c, d.m[1][2] = 0;
  d.m[2][0] = 0, d.m[2][1] = 0, d.m[2][2] = 1;
  d.t[0] = d.t[1] = d.t[2] = 0;
  const Vec3 r = Apply(d, {t.mapBase[0], t.mapBase[1], t.mapBase[2]});
  d.t[0] = base[0] - r.x, d.t[1] = base[1] - r.y, d.t[2] = base[2] - r.z;
  if (std::fabs(d.t[0]) < 1e-6 && std::fabs(d.t[1]) < 1e-6 && std::fabs(d.t[2]) < 1e-6 && std::fabs(a) < 1e-9) return t;
  Targets o = t;
  const Affine di = Inverse(d);
  for (int k = 0; k < 2; ++k) {
    if (t.worldFixed[k]) continue;  // 8h: held where it took hold in the world - the mapping's change doesn't move it.
    o.hand[k] = Mul(d, Mul(t.hand[k], di));
    o.target[k] = Mul(d, t.target[k]), o.bone[k] = Mul(d, t.bone[k]);
    o.wrist[k] = Apply(d, t.wrist[k]);
  }
  o.rest = Apply(d, t.rest);
  return o;
}

namespace {

// The rotation part made orthonormal again (columns), after averaging.
void Orthonormalize(Affine& a) {
  Vec3 x{a.m[0][0], a.m[1][0], a.m[2][0]}, y{a.m[0][1], a.m[1][1], a.m[2][1]};
  x = xrmath::Normalize(x);
  y = xrmath::Normalize(xrmath::Sub(y, xrmath::Scale(x, xrmath::Dot(y, x))));
  const Vec3 z = xrmath::Cross(x, y);
  const Vec3 cols[3] = {x, y, z};
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) a.m[i][j] = (&cols[j].x)[i];
}
xrmath::Quat ToQuat(const Affine& a) {
  return xrmath::QuatFromBasis({a.m[0][0], a.m[1][0], a.m[2][0]}, {a.m[0][1], a.m[1][1], a.m[2][1]}, {a.m[0][2], a.m[1][2], a.m[2][2]});
}
void FromQuat(const xrmath::Quat& q, Affine& a) {
  const Vec3 cols[3] = {xrmath::Rotate(q, {1, 0, 0}), xrmath::Rotate(q, {0, 1, 0}), xrmath::Rotate(q, {0, 0, 1})};
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) a.m[i][j] = (&cols[j].x)[i];
}
// Between two poses of a finger slot: the turn eased, and the point that moves least between them (its joint) moved
// in a straight line, so the finger stays on its knuckle as it closes.
Affine Between(const Affine& o, const Affine& c, double u) {
  double A[3][3], b[3];
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) A[i][j] = o.m[i][j] - c.m[i][j];
    b[i] = c.t[i] - o.t[i];
  }
  Affine n;  // A^T A + e I
  double tr = 0;
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) {
      double s = 0;
      for (int r = 0; r < 3; ++r) s += A[r][i] * A[r][j];
      n.m[i][j] = s;
      if (i == j) tr += s;
    }
  const double e = 1e-3 * tr / 3 + 1e-9;
  for (int i = 0; i < 3; ++i) n.m[i][i] += e;
  n.t[0] = n.t[1] = n.t[2] = 0;
  Vec3 atb{0, 0, 0};
  for (int r = 0; r < 3; ++r) atb.x += A[r][0] * b[r], atb.y += A[r][1] * b[r], atb.z += A[r][2] * b[r];
  const Vec3 p = Apply(Inverse(n), atb);
  const Vec3 x0 = Apply(o, p), x1 = Apply(c, p);
  xrmath::Quat qo = ToQuat(o), qc = ToQuat(c);
  if (qo.x * qc.x + qo.y * qc.y + qo.z * qc.z + qo.w * qc.w < 0) qc = {-qc.x, -qc.y, -qc.z, -qc.w};
  xrmath::Quat q{qo.x + (qc.x - qo.x) * u, qo.y + (qc.y - qo.y) * u, qo.z + (qc.z - qo.z) * u, qo.w + (qc.w - qo.w) * u};
  const double len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
  q = {q.x / len, q.y / len, q.z / len, q.w / len};
  Affine r;
  FromQuat(q, r);
  const Vec3 x{x0.x + (x1.x - x0.x) * u, x0.y + (x1.y - x0.y) * u, x0.z + (x1.z - x0.z) * u};
  r.t[0] = r.t[1] = r.t[2] = 0;
  const Vec3 rp = Apply(r, p);
  r.t[0] = x.x - rp.x, r.t[1] = x.y - rp.y, r.t[2] = x.z - rp.z;
  return r;
}
void Average(Affine& avg, const Affine& now, double rate) {
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) avg.m[i][j] += rate * (now.m[i][j] - avg.m[i][j]);
    avg.t[i] += rate * (now.t[i] - avg.t[i]);
  }
  Orthonormalize(avg);
}
// 7z (user: "stop the hand animations from playing when moving around"; "Off hand needs to stay default when dominate
// hand grabs a weapon, only allow the hand to go into that position when grabbing ammo"; the recorded-pose try showed
// fingers in pieces): his fingers built by the mod, not the game's animation. The finger probes (sam_hands turns each
// finger joint 45 degrees) give each hand's fingers against its palm at one still moment (rel0) and each joint's turn
// in palm space; a finger is that still pose turned at its knuckle and second joint by the curl (degrees as
// body.finger_curl_deg / finger_tip_deg / finger_thumb_deg), about the joint's own pivot and axis. Deterministic and
// the same for both eyes. A hand holding a magazine or the rifle's front keeps the game's pose (its cup).
// A turn's angle, axis and pivot ((I - R) p = t, least squares: singular along the axis). False when it barely turns.
bool AxisPivot(const Affine& d, double& alpha, Vec3& ax, Vec3& p);
bool AxisPivot(const Affine& d, double& alpha, Vec3& ax, Vec3& p) {
  const double tr = d.m[0][0] + d.m[1][1] + d.m[2][2];
  alpha = std::acos(std::clamp((tr - 1) / 2, -1.0, 1.0));
  if (alpha < 1e-4) return false;
  ax = {d.m[2][1] - d.m[1][2], d.m[0][2] - d.m[2][0], d.m[1][0] - d.m[0][1]};
  ax = xrmath::Normalize(ax);
  // The pivot: (I - R) p = t, least squares (singular along the axis).
  double A[3][3];
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) A[i][j] = (i == j ? 1.0 : 0.0) - d.m[i][j];
  Affine n;
  double trn = 0;
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) {
      double s = 0;
      for (int k = 0; k < 3; ++k) s += A[k][i] * A[k][j];
      n.m[i][j] = s;
      if (i == j) trn += s;
    }
  for (int i = 0; i < 3; ++i) n.m[i][i] += 1e-3 * trn / 3 + 1e-12;
  n.t[0] = n.t[1] = n.t[2] = 0;
  Vec3 atb{0, 0, 0};
  for (int k = 0; k < 3; ++k) atb.x += A[k][0] * d.t[k], atb.y += A[k][1] * d.t[k], atb.z += A[k][2] * d.t[k];
  p = Apply(Inverse(n), atb);
  return true;
}
// 8f (user: "Level 3 had problems with the hands" - fingers stretched into long spikes): there (Sam's mesh laid out
// differently) body slots that happened to turn ~45 degrees against the palm in a probe's frame were taken as finger
// slots, so whole-body vertices were pinned to the hand and turned with the finger. A finger probe's slots are grouped by
// how they turned (in any chunk or eye the turn is palm-relative, so one joint's slots match: axis within ~15 degrees,
// pivot within 3 units); only the group with the most slots counts as the finger (FingerSlots, FingerTurn).
bool SameTurn(const Affine& a, const Affine& b) {
  double a0, a1;
  Vec3 x0, x1, p0, p1;
  if (!AxisPivot(a, a0, x0, p0) || !AxisPivot(b, a1, x1, p1)) return false;
  // The pivot is a line along the axis: compare the distance between the lines' closest points across the axis.
  const Vec3 dp = xrmath::Sub(p1, p0);
  const double along = dp.x * x0.x + dp.y * x0.y + dp.z * x0.z;
  const Vec3 off{dp.x - x0.x * along, dp.y - x0.y * along, dp.z - x0.z * along};
  return x0.x * x1.x + x0.y * x1.y + x0.z * x1.z > 0.966 && xrmath::Length(off) < 3.0;
}
int TurnCluster(int probe, const Affine& d) {  // The group this turn belongs to (a new one if none), -1 when full.
  for (int i = 0; i < g_clusters[probe].n; ++i)
    if (SameTurn(g_clusters[probe].turn[i], d)) return ++g_clusters[probe].count[i], i;
  if (g_clusters[probe].n >= kClusters) return -1;
  const int i = g_clusters[probe].n++;
  g_clusters[probe].turn[i] = d, g_clusters[probe].count[i] = 1;
  return i;
}
// 8h (user: "the fingers on the left hand are broken"; the log: the left middle finger's probe saw its own 2 slots turn, and
// then 17 slots of another chunk at once - the most slots, so that group won and a body section was posed as the finger).
// A group that turned most of a chunk is never the finger.
// 8i (user: "left hand model is broken now, fingers gone entirely"; the log: every left finger probe first saw one slot
// of chunk 2086 - slot 10, the same one for each finger - turn on its own, then the finger's own two slots in chunk
// 607): "the first group found" made that lone slot every left finger, so the real finger slots were folded away. Of the
// groups that aren't a body section, the one with the most slots is the finger again.
int BestCluster(int probe) {
  int best = -1;
  for (int i = 0; i < g_clusters[probe].n; ++i)
    if (!g_clusters[probe].wholeChunk[i] && (best < 0 || g_clusters[probe].count[i] > g_clusters[probe].count[best])) best = i;
  return best;
}
uint32_t FingerSlots(const Chunk& c, int probe) {
  const int best = BestCluster(probe);
  uint32_t bits = 0;
  if (best >= 0)
    for (int s = 0; s < kSlots; ++s)
      if ((c.group[probe] & (1u << s)) && !(c.shared[probe] & (1u << s)) && c.cluster[probe][s] == best) bits |= 1u << s;
  return bits;
}
bool FingerTurn(int probe, Affine& d) {
  const int best = BestCluster(probe);
  if (best < 0) return false;
  d = g_clusters[probe].turn[best];
  return true;
}
// 8p (optimisation): a finger joint's axis, pivot and probe angle - a small least-squares solve (AxisPivot) that was done
// for every finger slot of every draw of his, both eyes; the turns only change while he's probed, so it's worked out once
// a frame (g_frameNow, set by EditPalette under g_mutex).
unsigned g_frameNow = 0;
struct JointAxis {
  unsigned frame = ~0u;
  bool ok = false;
  double alpha = 0;
  Vec3 ax{}, p{};
} g_jointAxis[kProbeCount];
const JointAxis* ProbeAxis(int probe) {
  JointAxis& j = g_jointAxis[probe];
  if (j.frame != g_frameNow) {
    Affine d;
    j.frame = g_frameNow;
    j.ok = FingerTurn(probe, d) && AxisPivot(d, j.alpha, j.ax, j.p);
  }
  return j.ok ? &j : nullptr;
}
// A turn of phi (radians) about unit axis ax through p.
Affine TurnAbout(const Vec3& ax, const Vec3& p, double phi) {
  Affine r;
  const double c = std::cos(phi), s = std::sin(phi), t = 1 - c;
  const double x = ax.x, y = ax.y, z = ax.z;
  const double R[3][3] = {{t * x * x + c, t * x * y - s * z, t * x * z + s * y},
                          {t * x * y + s * z, t * y * y + c, t * y * z - s * x},
                          {t * x * z - s * y, t * y * z + s * x, t * z * z + c}};
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) r.m[i][j] = R[i][j];
  const Vec3 rp = Apply(r, p);
  r.t[0] = p.x - rp.x, r.t[1] = p.y - rp.y, r.t[2] = p.z - rp.z;
  return r;
}
// 8p (optimisation): each finger's knuckle and tip slots in one chunk, worked out once a draw (they were looked up again for
// every slot, up to 8 times each).
struct FingerMasks {
  uint32_t kn[2][4] = {}, tip[2][4] = {};
};
FingerMasks MasksOf(const Chunk& c) {
  FingerMasks m;
  for (int k = 0; k < 2; ++k)
    for (int f = 0; f < 4; ++f)
      m.kn[k][f] = FingerSlots(c, (k == 0 ? kLFinger0 : kRFinger0) + f), m.tip[k][f] = FingerSlots(c, (k == 0 ? kLFinger01 : kRFinger01) + f);
  // 9b (user: "there's this weird thing that isn't the hand that is visible in game that needs to be gone"; the capture:
  // two slots of the right glove's draw counted as the thumb's tip, 10 triangles drawn ~35 cm off the hand): a fingertip
  // turns with its knuckle, so a slot that turned with the tip's probe but not the knuckle's isn't that finger's - it's
  // left out of the hand (and shrinks onto the wrist with the rest of the arm).
  for (int k = 0; k < 2; ++k)
    for (int f = 0; f < 4; ++f)
      if (m.kn[k][f]) m.tip[k][f] &= m.kn[k][f];
  return m;
}
// 8p (user: "the pinky on the right hand on each level ... way too close to the ring finger to where it's clipping in"; the
// capture: his glove's "middle" bone carries the middle and ring fingers (twice the index's width) and "Finger3" only the
// little finger, ~0.5 units from the ring at rest, curled about a slightly different axis): the little finger turned
// outward at its knuckle by `deg` - about the axis across its length and its knuckle line, away from the middle knuckle.
Affine PinkySpread(int k, double deg) {
  const int base = k == 0 ? kLFinger0 : kRFinger0, tipBase = k == 0 ? kLFinger01 : kRFinger01;
  const JointAxis *j3 = ProbeAxis(base + 3), *j3t = ProbeAxis(tipBase + 3), *j2 = ProbeAxis(base + 2);
  if (!j3 || !j3t || !j2) return Affine{};
  const Vec3 axis = xrmath::Cross(xrmath::Sub(j3t->p, j3->p), xrmath::Sub(j3->p, j2->p));
  if (xrmath::Length(axis) < 1e-6) return Affine{};
  return TurnAbout(xrmath::Normalize(axis), j3->p, deg * xrmath::kPi / 180);
}
// 9b (user: "Look how the fingers are scrunched up? I wanna be able to spread them apart wider when the fist is made"):
// any finger turned sideways at its knuckle by `deg` - about the axis across its length and the knuckle line (index to
// little) - away from the middle: the thumb and index toward the thumb's side, the middle and little toward the little's.
// 9b: where hand k's knuckles are in its still-pose space (the space finger slots are turned in): his knuckle joints
// against his hand bone (T.knuckleLocal, from his skeleton) taken through K (his palm against that bone): a point q in the
// bone's frame is inverse(K) q there. The probed joint pivots can't be used for this: a turn's pivot is only known as a
// line (its axis), and the point taken on it could sit centimetres along it - the little finger's spread swung it ~12 cm.
struct Knuckles {
  bool ok = false;
  Vec3 p[4], normal;  // Each knuckle; the palm's normal (across from the index's knuckle to the little's x forward).
};
Knuckles KnucklesOf(const Chunk& c, const Targets& T, int k) {
  Knuckles kn;
  if (!T.haveKnuckles[k] || !c.haveK[k]) return kn;
  const Affine ki = Inverse(c.handK[k]);
  for (int f = 0; f < 4; ++f) kn.p[f] = Apply(ki, T.knuckleLocal[k][f]);
  const Vec3 wrist = Apply(ki, {0, 0, 0}), across = xrmath::Sub(kn.p[3], kn.p[1]), forward = xrmath::Sub(kn.p[2], wrist);
  const Vec3 n = xrmath::Cross(forward, across);
  if (xrmath::Length(n) < 1e-6) return kn;
  kn.normal = xrmath::Normalize(n), kn.ok = true;
  return kn;
}
// 9b (user: "Look how the fingers are scrunched up? I wanna be able to spread them apart wider when the fist is made"):
// a finger turned sideways at its knuckle by `deg` - about the palm's normal through its knuckle - away from the middle:
// the thumb and index toward the thumb's side, the middle and little toward the little's. Without his knuckles (not
// looked up yet) the little finger as before (8p) and the others not at all.
Affine FingerSpread(const Knuckles& kn, int k, int f, double deg) {
  if (!kn.ok) return f == 3 ? PinkySpread(k, deg) : Affine{};
  return TurnAbout(kn.normal, kn.p[f], (f <= 1 ? -deg : deg) * xrmath::kPi / 180);
}
// 9b (user: "The pinky on level 1 is too long now, could you let me adjust the length of the model and force it as the
// default hand for each level?"): finger f made body.finger_length_* times as long from its knuckle - one setting for every
// level. The stretch runs along the finger (its knuckle pivot to its tip joint's) in his mesh's own space - the palette's
// input, the same for every slot - so it holds however the finger is then posed, by the mod or by his animation. Worked
// out once a draw, only for a finger whose length isn't 1.
struct FingerLengths {
  bool any = false;
  bool on[2][4] = {};
  Affine bind[2][4];  // The stretch in mesh space (applied first: rel x bind).
  Vec3 tipPivot[2][4];  // The tip joint's pivot moved with it (still-pose space), for bending the shortened tip.
  // 9b: each finger turned sideways at its knuckle (still-pose space, applied last): the little finger's spread and the
  // editor's per finger (an empty hand's blended open to fist by the grip). Worked out once a draw.
  bool spreadOn[2][4] = {};
  Affine spread[2][4];
};
FingerLengths LengthsOf(const Chunk& c, const Targets& T, const FingerMasks& m) {
  FingerLengths L;
  for (int f = 0; f < 4; ++f) {
    const double len = std::clamp(T.fingerLen[f], 0.5, 1.5);
    if (std::fabs(len - 1) < 0.005) continue;
    for (int k = 0; k < 2; ++k) {
      const uint32_t knS = m.kn[k][f], tipS = m.tip[k][f];
      if (!c.haveRel0[k] || !knS) continue;
      const JointAxis* jk = ProbeAxis((k == 0 ? kLFinger0 : kRFinger0) + f);
      const JointAxis* jt = jk ? ProbeAxis((k == 0 ? kLFinger01 : kRFinger01) + f) : nullptr;
      if (!jt) continue;
      const uint32_t base = (knS & ~tipS) ? (knS & ~tipS) : knS;  // The finger's own first section.
      int s = 0;
      while (!(base & (1u << s))) ++s;
      // 9b: knuckle to tip joint across the bend axis only - each pivot is only known somewhere along its axis, so the part
      // of the line between them that runs along that axis is dropped (it isn't the finger's length).
      const Vec3 kt = xrmath::Sub(jt->p, jk->p), perp = xrmath::Sub(kt, xrmath::Scale(jk->ax, xrmath::Dot(kt, jk->ax)));
      const Affine B = Inverse(c.rel0[k][s]);
      const Vec3 pb = Apply(B, jk->p), along = xrmath::Sub(Apply(B, Vec3{jk->p.x + perp.x, jk->p.y + perp.y, jk->p.z + perp.z}), pb);
      if (xrmath::Length(along) < 1e-4) continue;
      const Vec3 d = xrmath::Normalize(along);
      Affine S;
      const double dv[3] = {d.x, d.y, d.z};
      for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) S.m[i][j] = (i == j ? 1.0 : 0.0) + (len - 1) * dv[i] * dv[j];
      const Vec3 sp = Apply(S, pb);
      S.t[0] = pb.x - sp.x, S.t[1] = pb.y - sp.y, S.t[2] = pb.z - sp.z;
      L.bind[k][f] = S, L.on[k][f] = true, L.any = true;
      const Vec3 tl = xrmath::Scale(perp, len - 1);  // The tip joint moved in along the finger with it.
      L.tipPivot[k][f] = {jt->p.x + tl.x, jt->p.y + tl.y, jt->p.z + tl.z};
    }
  }
  Knuckles kn[2];
  bool knReady[2] = {false, false};
  for (int k = 0; k < 2; ++k)
    for (int f = 0; f < 4; ++f) {
      const double cu = T.jointBlend[k] ? std::clamp(static_cast<double>(T.curl[k][f]), 0.0, 1.0) : 0.0;
      const double deg = (f == 3 ? T.pinkySpreadDeg : 0.0) + T.spreadOpen[k][f] + cu * (T.spreadFist[k][f] - T.spreadOpen[k][f]);
      // 9b (user: "I want to be able to move the finger models freely so I can stop them from being so bunched up" - in a
      // fist the fingers curl into the palm, where turning them at the knuckle hardly moves them): the whole finger moved
      // too, as the hand editor drags it (still-pose space, after its bends and spread; an empty hand's open to fist).
      double mv[3];
      for (int i = 0; i < 3; ++i) mv[i] = T.moveOpen[k][f][i] + cu * (T.moveFist[k][f][i] - T.moveOpen[k][f][i]);
      const bool moved = std::fabs(mv[0]) + std::fabs(mv[1]) + std::fabs(mv[2]) > 1e-3;
      if (std::fabs(deg) < 0.01 && !moved) continue;
      Affine a;
      if (std::fabs(deg) >= 0.01) {
        if (!knReady[k]) kn[k] = KnucklesOf(c, T, k), knReady[k] = true;  // (Once a draw, only if a finger spreads.)
        a = FingerSpread(kn[k], k, f, deg);
      }
      for (int i = 0; i < 3; ++i) a.t[i] += mv[i];
      L.spread[k][f] = a, L.spreadOn[k][f] = true;
    }
  return L;
}
Affine OwnFinger(Chunk& c, const Targets& T, const FingerMasks& m, const FingerLengths& L, int k, int s, const Affine& relNow) {
  if (!c.haveRel0[k]) return relNow;
  const uint32_t bit = 1u << s;
  if (!T.ownFingers[k]) {  // His animation's fingers - only made their length, and spread (9b).
    for (int f = 0; f < 4; ++f)
      if ((m.kn[k][f] | m.tip[k][f]) & bit) {
        const Affine r = L.on[k][f] ? Mul(relNow, L.bind[k][f]) : relNow;
        return L.spreadOn[k][f] ? Mul(L.spread[k][f], r) : r;
      }
    return relNow;
  }
  for (int f = 0; f < 4; ++f) {
    const int kn = (k == 0 ? kLFinger0 : kRFinger0) + f, tip = (k == 0 ? kLFinger01 : kRFinger01) + f;
    const bool inKn = m.kn[k][f] & bit, inTip = m.tip[k][f] & bit;
    if (!inKn && !inTip) continue;
    const bool haveKn = c.haveJoint & (1ull << kn), haveTip = c.haveJoint & (1ull << tip);
    const double u = std::clamp(static_cast<double>(T.curl[k][f]), 0.0, 1.0) * (k == 0 ? T.leftSign : 1.0);
    const double kDeg = f == 0 ? T.thumbDeg : T.knuckleDeg, tDeg = f == 0 ? T.thumbDeg : T.tipDeg;
    const bool len = L.on[k][f];
    Affine rel = len ? Mul(c.rel0[k][s], L.bind[k][f]) : c.rel0[k][s];
    // 8k: a joint set in the hand editor bends to its degrees (the probe turned it 45, so degrees / 45 of that turn).
    const double side = k == 0 ? T.leftSign : 1.0;
    double kAt = std::isnan(T.jointDeg[k][f][0]) ? u * kDeg : T.jointDeg[k][f][0] * side;
    double tAt = std::isnan(T.jointDeg[k][f][1]) ? u * tDeg : T.jointDeg[k][f][1] * side;
    if (T.jointBlend[k]) {  // 9b: an empty hand - from its open shape (unset: straight) to its fist (unset: the full curl) by the grip.
      const double cu = std::clamp(static_cast<double>(T.curl[k][f]), 0.0, 1.0);
      const double ko = std::isnan(T.jointDeg[k][f][0]) ? 0.0 : T.jointDeg[k][f][0] * side, to = std::isnan(T.jointDeg[k][f][1]) ? 0.0 : T.jointDeg[k][f][1] * side;
      const double kc = std::isnan(T.fistDeg[k][f][0]) ? kDeg * side : T.fistDeg[k][f][0] * side, tc = std::isnan(T.fistDeg[k][f][1]) ? tDeg * side : T.fistDeg[k][f][1] * side;
      kAt = ko + cu * (kc - ko), tAt = to + cu * (tc - to);
    }
    // 8f: each joint's turn from its largest group (not the first slot seen).
    if (inTip && haveTip)
      if (const JointAxis* j = ProbeAxis(tip)) rel = Mul(TurnAbout(j->ax, len ? L.tipPivot[k][f] : j->p, j->alpha * tAt / 45.0), rel);
    if (inKn && haveKn)
      if (const JointAxis* j = ProbeAxis(kn)) rel = Mul(TurnAbout(j->ax, j->p, j->alpha * kAt / 45.0), rel);
    // 8p/9b: turned sideways at the knuckle (worked out once a draw: LengthsOf).
    if (L.spreadOn[k][f]) rel = Mul(L.spread[k][f], rel);
    return rel;
  }
  return relNow;  // The palm.
}

// 8p: hand k's finger slots in this chunk - only if at least two of its fingers have slots here (a glove; a body piece
// that turned with one finger isn't).
uint32_t FingersIn(const FingerMasks& m, int k) {
  uint32_t all = 0;
  int n = 0;
  for (int f = 0; f < 4; ++f)
    if (const uint32_t s = m.kn[k][f] | m.tip[k][f]) all |= s, ++n;
  return n >= 2 ? all : 0;
}
// 8p: some chunk of his is hand k's glove (worked out once a frame; g_mutex held).
bool AnyGlove(int k, unsigned frame) {
  static unsigned at[2] = {~0u, ~0u};
  static bool any[2] = {false, false};
  if (at[k] != frame) {
    at[k] = frame, any[k] = false;
    for (const auto& kv : g_chunks)
      if (FingersIn(MasksOf(kv.second), k)) {
        any[k] = true;
        break;
      }
  }
  return any[k];
}

}  // namespace

bool EditPalette(unsigned chunkKey, int pass, float regs[57][4], const float mvp[4][4], unsigned frame) {
  if (pass == 0) g_lastExport.valid = false;  // 8h: filled again below if this draw poses his hands.
  double loc[3];
  int32_t rot[3];
  if (!camera::EyeCamera(pass, loc, rot)) return false;
  const Affine camFromWorld = CameraFromWorld(loc, rot);
  Affine worldFromPal;
  const bool haveWorld = WorldFromPalette(mvp, loc, rot, worldFromPal);
  std::lock_guard lock(g_mutex);
  g_frameNow = frame;  // 8p: the joint axes are worked out once a frame (ProbeAxis).
  Chunk& c = g_chunks[chunkKey * 4 + static_cast<unsigned>(pass + 1)];
  // A probe: the slots whose scale halved against the palette from before it, and the fixed point of that change,
  // paired with the probed joint as this pass's camera sees it.
  // 6k: against the previous frame of the same pass: the scale lands a few frames after it's asked for, and catching
  // the frame it lands keeps the camera (the palette is camera-relative) the same to within milliseconds.
  // 7q (user: "the fingers only worked on one hand"; the log: every right finger probe "no palette slot changed"):
  // scaling a finger bone showed in no slot, so his right fingers were folded away. A finger probe now TURNS its bone
  // (sam_hands) and takes every slot that turned against that hand's palm since the last frame (its children too).
  const bool fingerProbe = g_probe >= kLFinger0;
  if (fingerProbe && c.havePrev) {
    const bool left = (g_probe >= kLFinger0 && g_probe <= kLFinger3) || (g_probe >= kLFinger01 && g_probe <= kLFinger31);
    const uint32_t palm = c.group[left ? kLHand : kRHand];
    if (palm) {
      int a = 0;
      while (!(palm & (1u << a))) ++a;
      const Affine palmNow = Inverse(FromRegs(regs, a)), palmBefore = Inverse(FromRegs(c.prev, a));
      const int hk = left ? 0 : 1;
      for (int s = 0; s < kSlots; ++s) {
        if (palm & (1u << s)) continue;
        const Affine d = Mul(Mul(palmNow, FromRegs(regs, s)), Inverse(Mul(palmBefore, FromRegs(c.prev, s))));
        const double cosA = std::clamp((d.m[0][0] + d.m[1][1] + d.m[2][2] - 1) / 2, -1.0, 1.0);
        const double turn = std::acos(cosA);
        if (turn < 0.52 || turn > 1.05) continue;  // Not the probe's 45 degrees (30-60 accepted).
        if (c.cluster[g_probe][s] < 0) {  // 8f: grouped by how it turned (the largest group is the finger).
          const int cl = TurnCluster(g_probe, d);
          if (cl < 0) continue;
          c.cluster[g_probe][s] = static_cast<int8_t>(cl);
          int inChunk = 0;
          for (int r = 0; r < kSlots; ++r) inChunk += c.cluster[g_probe][r] == cl;
          if (inChunk > 6 && !g_clusters[g_probe].wholeChunk[cl]) {
            g_clusters[g_probe].wholeChunk[cl] = true;
            LOG_I("hands", "finger probe %d: group %d turned %d slots of chunk %u - a body section, not the finger", g_probe, cl, inChunk, chunkKey);
          }
          if (cl > 0) LOG_I("hands", "finger probe %d: chunk %u pass %d slot %d turned %.0f deg about another joint (group %d)", g_probe, chunkKey, pass, s, turn * 57.3, cl);
          // 8i: a slot that also turned for a different finger of this hand (the left hand's chunk 2086 slot 10 turned for
          // all of them) is no finger's - its group is set aside in both probes. A knuckle and its own tip share slots
          // (the tip turns with the knuckle), so only other fingers count.
          for (int q = kLFinger0; q < kProbeCount; ++q) {
            if (q == g_probe || !(c.group[q] & (1u << s))) continue;
            const bool qLeft = (q >= kLFinger0 && q <= kLFinger3) || (q >= kLFinger01 && q <= kLFinger31);
            const int fq = (q >= kLFinger01 ? q - kLFinger01 : q - kLFinger0) % 4, fp = (g_probe >= kLFinger01 ? g_probe - kLFinger01 : g_probe - kLFinger0) % 4;
            if (qLeft != left || fq == fp) continue;
            // 8j (user: the left index finger missing): only the shared slot is set aside, in both probes - setting aside
            // its whole turn group took the index finger's own slots (they turned with it, in the same group) as well.
            if (!g_clusters[g_probe].wholeChunk[cl]) LOG_I("hands", "finger probe %d: chunk %u slot %d also turned for probe %d - shared, not this finger", g_probe, chunkKey, s, q);
            // 8p (user: the left hand's joint adjusters "I didn't have the same level of control as the right hand"; the
            // capture: no left slot was a fingertip): each left tip probe saw that shared slot turn and its own one slot - a
            // tie, which the shared slot's group won, and then it was set aside: the tip had no slots. A shared slot no
            // longer counts for its group.
            const uint32_t bit = 1u << s;
            if (!(c.shared[g_probe] & bit)) --g_clusters[g_probe].count[cl];
            if (!(c.shared[q] & bit) && c.cluster[q][s] >= 0) --g_clusters[q].count[c.cluster[q][s]];
            c.shared[g_probe] |= bit, c.shared[q] |= bit;
          }
        }
        if (!c.haveRel0[hk]) {  // 7z: the still pose, just before this hand's first finger turned.
          for (int r = 0; r < kSlots; ++r) c.rel0[hk][r] = Mul(palmBefore, FromRegs(c.prev, r));
          c.haveRel0[hk] = true;
        }
        // 7z: the joint's 45-degree turn (the same for every slot it carries).
        if (!(c.haveJoint & (1ull << g_probe))) c.joint[g_probe] = d, c.haveJoint |= 1ull << g_probe;
        if (!(c.group[g_probe] & (1u << s))) LOG_D("hands", "finger probe %d: chunk %u pass %d slot %d", g_probe, chunkKey, pass, s);
        c.group[g_probe] |= 1u << s;
        ++g_turnHits[g_probe];
      }
    }
  }
  if (g_probe >= 0 && !fingerProbe && c.havePrev) {
    for (int s = 0; s < kSlots; ++s) {
      const Affine now = FromRegs(regs, s), before = FromRegs(c.prev, s);
      const double sn = ColumnScale(now), sb = ColumnScale(before);
      if (sb < 0.2 || std::fabs(sn / sb - 0.5) > 0.12) continue;
      if (!(c.group[g_probe] & (1u << s))) LOG_D("hands", "probe %d: chunk %u pass %d slot %d", g_probe, chunkKey, pass, s);
      c.group[g_probe] |= 1u << s;
      if (g_samples[g_probe].size() < 16) {
        // M = now * before^-1 scales about the pivot p: p = M p  ->  (I - M3) p = t.
        const Affine m = Mul(now, Inverse(before));
        Affine k;
        for (int i = 0; i < 3; ++i)
          for (int j = 0; j < 3; ++j) k.m[i][j] = (i == j ? 1.0 : 0.0) - m.m[i][j];
        k.t[0] = k.t[1] = k.t[2] = 0;
        const Vec3 p = Apply(Inverse(k), {m.t[0], m.t[1], m.t[2]});
        g_samples[g_probe].push_back({p, Apply(camFromWorld, g_probeBone), Apply(camFromWorld, g_probeParent)});
      }
    }
  }
  memcpy(c.prev, regs, sizeof c.prev);
  c.havePrev = true;
  const Targets T = AtDraw(g_targets);  // 7y: moved onto this draw's tracking -> world mapping.
  if (!T.on) return false;
  if (T.debug == 2) return false;  // 6q: his body as the game draws it.
  if (T.hidden || !haveWorld) {  // Probing, or not the eye camera's pass (a shadow): all of him onto one point.
    for (int s = 0; s < kSlots; ++s) ToRegs(Point({0, 0, 0}), regs, s);
    return true;
  }
  // World -> palette for this draw (6n: from its own camera transform), then: hands moved, each arm onto its wrist,
  // the rest onto one point.
  const Affine palFromWorld = Inverse(worldFromPal);
  const Affine hand[2] = {Mul(palFromWorld, Mul(T.hand[0], worldFromPal)), Mul(palFromWorld, Mul(T.hand[1], worldFromPal))};
  const Vec3 wrist[2] = {Apply(palFromWorld, T.wrist[0]), Apply(palFromWorld, T.wrist[1])}, rest = Apply(palFromWorld, T.rest);
  // 6o: each forearm moves with its hand (fingers included, whichever slots they are in); the upper arm and shoulder
  // shrink onto the moved elbow, so blended vertices at the wrist and elbow don't stretch.
  // 6s: only the hands move; each whole arm (forearm, upper arm, collarbone) shrinks onto its moved wrist and the rest
  // of him onto one point. Every triangle not on a hand then lies between at most two points (zero area), and the
  // wrist edge only spans the hand to its own wrist. (6o-6r moved the forearms too: the upper arm's long triangles were
  // then stretched between the moved elbow, the shoulder's point and the head - the beams. The palette -> world fit
  // itself checked out: the left hand lands within a unit of its probe.)
  // 6t: no reliance on knowing his other bones: in a chunk holding a hand, EVERY other slot shrinks onto that hand's
  // moved wrist (a twist or helper bone the probes missed can then only reach its own wrist, never across the scene);
  // other chunks shrink onto one point.
  // 6u: the fingers have bones of their own (probing the hand moved only the palm: "blocks"), probed one by one.
  // 8f: a finger probe's slots only from its largest turn group (FingerSlots), not every slot that turned.
  // 8p (user: "weird black line coming from the hands", level 3 "messed up hands"; the log: level 2's right glove chunk also
  // held a slot of the left hand bone, so the whole right glove's cuff shrank onto the LEFT wrist - a strip across - and on
  // level 3 the right hand bone had a slot in 8 body chunks, each put on the controller): a chunk is a hand's glove only
  // if fingers of at least two of its fingers were measured in it (FingersIn); only there is that hand moved, and what's
  // left of the chunk shrinks onto its own wrist. A hand with no glove chunk measured anywhere is moved as before.
  const FingerMasks masks = MasksOf(c);  // 8p: once a draw.
  const FingerLengths lengths = LengthsOf(c, T, masks);  // 9b: once a draw (nothing to do at the modelled lengths).
  uint32_t fingers[2] = {FingersIn(masks, 0), FingersIn(masks, 1)};
  uint32_t lHand = 0, rHand = 0;
  for (int k = 0; k < 2; ++k) {
    uint32_t& h = k == 0 ? lHand : rHand;
    const uint32_t bone = c.group[k == 0 ? kLHand : kRHand];
    if (fingers[k]) h = bone | fingers[k];
    else if (!AnyGlove(k, frame)) {
      h = bone;
      for (int f = 0; f < 4; ++f) h |= FingerSlots(c, (k == 0 ? kLFinger0 : kRFinger0) + f) | FingerSlots(c, (k == 0 ? kLFinger01 : kRFinger01) + f);
    }
  }
  const Vec3 sink = lHand ? wrist[0] : rHand ? wrist[1] : rest;
  // Both gloves in one chunk: each arm's slots shrink onto their own wrist.
  const uint32_t armOf[2] = {c.group[kLForearm] | c.group[kLUpperArm] | c.group[kLClavicle], c.group[kRForearm] | c.group[kRUpperArm] | c.group[kRClavicle]};
  // 7p (user: "The hands have a weird jiggle when you're running, I think it's still playing sams walking animation ... I
  // want the hands to follow the hands of the player at all times"): the change above is worked out on the game thread
  // from where his hand bone was then; the palette drawn here comes from his animation as it is now, so walking leaked
  // in. Now his palm (the hand probe's first slot) is pinned straight to the controller: its matrix = the controller's
  // frame x K, where K (the palm relative to his hand bone, a constant of his skeleton) is learned as a running
  // average, so the timing differences average out instead of shaking the hand. The fingers keep their place on the
  // palm as the game poses them (curled by the grip, 7m).
  Affine pinned[2], palmNow[2];
  bool pin[2] = {false, false};
  for (int k = 0; k < 2; ++k) {
    const uint32_t palm = c.group[k == 0 ? kLHand : kRHand];
    if (!T.frames[k] || !palm) continue;
    int a = 0;
    while (!(palm & (1u << a))) ++a;
    palmNow[k] = FromRegs(regs, a);
    const Affine kNow = Mul(Inverse(T.bone[k]), Mul(worldFromPal, palmNow[k]));
    Affine& kAvg = c.handK[k];
    // 7q ("Hands have a weird flashy texture"): every pass drawing the hand moved K, so the passes disagreed by a hair
    // and flickered against each other; now it moves on a frame's first draw only.
    // 7z (user: "fix what is causing sams hands to move like this when walking"): K is a constant of his skeleton, but
    // learned from his hand bone at the tick against the palette at the draw, so while his walk animation swings the
    // hand between the two, K swung with it (and the hand with K). It's only learned while his hand bone holds still
    // between ticks (not walking / animating); otherwise the last K stays.
    bool still = true;
    if (c.haveLastBone[k]) {
      const Affine& b0 = c.lastBone[k];
      const Affine& b1 = T.bone[k];
      const double dt = std::sqrt((b1.t[0] - b0.t[0]) * (b1.t[0] - b0.t[0]) + (b1.t[1] - b0.t[1]) * (b1.t[1] - b0.t[1]) +
                                  (b1.t[2] - b0.t[2]) * (b1.t[2] - b0.t[2]));
      double tr = 0;  // trace(R0^T R1) = 1 + 2 cos(angle)
      for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) tr += b0.m[j][i] * b1.m[j][i];
      still = dt < 0.25 && tr > 1 + 2 * std::cos(1.0 * xrmath::kPi / 180);
    }
    if (!T.learnK) still = false;  // 8p: not learned (nor finger poses recorded) in the EEV.
    // 9b (user's clip: "after using the EEV the hands drift back to you" - they rose into place over a second as K learnt
    // its way back from the EEV's raise and lower): K is a constant of his skeleton, so once learnt from enough still
    // frames (T.palmLearnFrames) it stays for the level.
    if (c.kLearned[k] >= T.palmLearnFrames) still = false;
    if (c.kFrame[k] != frame) c.lastBone[k] = T.bone[k], c.haveLastBone[k] = true;
    if (!c.haveK[k]) {
      kAvg = g_kKept[k].have ? g_kKept[k].k : kNow, c.haveK[k] = true, c.kFrame[k] = frame;
      if (g_kKept[k].have) c.kLearned[k] = T.palmLearnFrames;  // 9b: a new draw of his starts from the one kept, and keeps it
    } else if (c.kFrame[k] != frame && !still) {
      c.kFrame[k] = frame;
    } else if (c.kFrame[k] != frame) {
      c.kFrame[k] = frame;
      for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) kAvg.m[i][j] += 0.03 * (kNow.m[i][j] - kAvg.m[i][j]);
        kAvg.t[i] += 0.03 * (kNow.t[i] - kAvg.t[i]);
      }
      // Back to a rotation (columns orthonormal), so the average never shears the hand.
      Vec3 x{kAvg.m[0][0], kAvg.m[1][0], kAvg.m[2][0]}, y{kAvg.m[0][1], kAvg.m[1][1], kAvg.m[2][1]};
      x = xrmath::Normalize(x);
      y = xrmath::Normalize(xrmath::Sub(y, xrmath::Scale(x, xrmath::Dot(y, x))));
      const Vec3 z = xrmath::Cross(x, y);
      const Vec3 cols[3] = {x, y, z};
      for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) kAvg.m[i][j] = (&cols[j].x)[i];
      if (++c.kLearned[k] == T.palmLearnFrames) {  // 9b: settled - kept from now on (and for his other draws).
        g_kKept[k] = {true, kAvg};
        LOG_I("hands", "%s hand: palm offset learnt (%u still frames) - kept for this level", k ? "right" : "left", c.kLearned[k]);
      }
    }
    pinned[k] = Mul(palFromWorld, Mul(T.target[k], kAvg));
    pin[k] = true;
  }
  // 8p (user, level 3: "the left hand model is different ... his hand is kinda closed a bit more than normal"): each
  // finger's still pose (rel0, what an open hand is drawn as) was taken in the one moment before its first probe, as his
  // animation had it then - on that outfit with the left fingers half closed. Now, with that hand empty and him standing
  // or walking, a finger his animation shows more open than its still pose (3-25 degrees about its knuckle, the way its
  // probe curled it) becomes the still pose; it's saved with his hand measurements.
  for (int k = 0; k < 2; ++k) {
    if (!pin[k] || !T.learnOpen[k] || !c.haveRel0[k] || !fingers[k]) continue;
    const Affine palmInv = Inverse(palmNow[k]);
    for (int f = 0; f < 4; ++f) {
      const int kn = (k == 0 ? kLFinger0 : kRFinger0) + f;
      const uint32_t knSlots = masks.kn[k][f], tipSlots = masks.tip[k][f], all = knSlots | tipSlots;
      const JointAxis* jk = knSlots ? ProbeAxis(kn) : nullptr;
      if (!jk) continue;
      const Vec3& axis = jk->ax;
      const uint32_t base = (knSlots & ~tipSlots) ? (knSlots & ~tipSlots) : knSlots;
      int s = 0;
      while (!(base & (1u << s))) ++s;
      const Affine d = Mul(Mul(palmInv, FromRegs(regs, s)), Inverse(c.rel0[k][s]));  // Still pose -> now.
      const Vec3 v{(d.m[2][1] - d.m[1][2]) / 2, (d.m[0][2] - d.m[2][0]) / 2, (d.m[1][0] - d.m[0][1]) / 2};
      const double theta = std::atan2(xrmath::Dot(v, axis), (d.m[0][0] + d.m[1][1] + d.m[2][2] - 1) / 2);  // + curls
      const double deg = theta * 180 / xrmath::kPi * (k == 0 ? T.leftSign : 1.0);
      if (deg > -3 || deg < -25) continue;
      for (int r = 0; r < kSlots; ++r)
        if (all & (1u << r)) c.rel0[k][r] = Mul(palmInv, FromRegs(regs, r));
      g_learned = true;
      static unsigned logs = 0;
      if (logs++ < 40) LOG_I("hands", "%s hand, finger %d: his animation had it %.0f degrees more open - that's its still pose now", k ? "right" : "left", f, -deg);
    }
  }
  // 9h (user: "Hands are still displaying wrong on continue game"; the clips: a flat, stretched glove only while Sam was
  // crouched - a Continue starts him so - and right again once he stood): how far each hand's pieces sit from its palm as
  // the game poses them, and the palm's offset (K), crouched and standing, logged every 3 s and when he crouches or stands.
  double farRel[2] = {0, 0};
  int farSlot[2] = {-1, -1};
  for (int s = 0; s < kSlots; ++s) {
    const uint32_t bit = 1u << s;
    const bool moved = (lHand | rHand) & bit;
    if (T.debug == 1 && moved) continue;           // 6q: hands left where he has them.
    if (T.debug == 3 && !moved) continue;          // 6q: nothing hidden.
    const int k = (lHand & bit) ? 0 : (rHand & bit) ? 1 : -1;
    if (k >= 0 && pin[k]) {  // On the pinned palm: the finger as the game poses it, or (7z) as recorded.
      const Affine relNow = Mul(Inverse(palmNow[k]), FromRegs(regs, s));
      if (const double d = std::sqrt(relNow.t[0] * relNow.t[0] + relNow.t[1] * relNow.t[1] + relNow.t[2] * relNow.t[2]); d > farRel[k])
        farRel[k] = d, farSlot[k] = s;
      ToRegs(Mul(pinned[k], OwnFinger(c, T, masks, lengths, k, s, relNow)), regs, s);
    }
    else if (k >= 0) ToRegs(Mul(hand[k], FromRegs(regs, s)), regs, s);
    else if (lHand && rHand && (armOf[0] & bit) && !(armOf[1] & bit)) ToRegs(Point(wrist[0]), regs, s);
    else if (lHand && rHand && (armOf[1] & bit) && !(armOf[0] & bit)) ToRegs(Point(wrist[1]), regs, s);
    else ToRegs(Point(sink), regs, s);
  }
  if (pass == 0 && (lHand | rHand)) {  // 9h: see farRel above.
    static std::map<unsigned, std::pair<DWORD, bool>> lastLog;  // By chunk: when, and crouched then.
    auto& [at, wasCrouched] = lastLog[chunkKey];
    if (!at || GetTickCount() - at > 3000 || wasCrouched != T.crouched) {
      at = GetTickCount(), wasCrouched = T.crouched;
      auto len = [](const double t[3]) { return std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]); };
      char side[2][160];
      for (int k = 0; k < 2; ++k) {
        if (!pin[k]) {
          snprintf(side[k], sizeof side[k], "%s not pinned", k ? "R" : "L");
          continue;
        }
        const Affine kNow = Mul(Inverse(T.bone[k]), Mul(worldFromPal, palmNow[k]));
        snprintf(side[k], sizeof side[k], "%s %u slots, farthest piece %.1f from the palm (slot %d), K %.1f (now %.1f, learnt %u)", k ? "R" : "L",
                 __popcnt(k ? rHand : lHand), farRel[k], farSlot[k], len(c.handK[k].t), len(kNow.t), c.kLearned[k]);
      }
      LOG_I("hands", "chunk %u %s: %s | %s", chunkKey, T.crouched ? "CROUCHED" : "standing", side[0], side[1]);
    }
  }
  if (g_exportWant && pass == 0) {  // 8h: what this draw did, for the hand editor.
    HandExport& e = g_lastExport;
    e = HandExport{};
    e.valid = true;
    memcpy(e.edited, regs, sizeof e.edited);
    e.worldFromPal = worldFromPal;
    for (int s = 0; s < kSlots; ++s) {
      const uint32_t bit = 1u << s;
      e.slotHand[s] = (lHand & bit) ? 0 : (rHand & bit) ? 1 : -1;
      e.slotFinger[s] = -1;
      if (e.slotHand[s] < 0) continue;
      const int k = e.slotHand[s];
      for (int f = 0; f < 4; ++f) {
        const int kn = (k == 0 ? kLFinger0 : kRFinger0) + f, tip = (k == 0 ? kLFinger01 : kRFinger01) + f;
        const uint32_t knM = FingerSlots(c, kn);  // 9b: a tip slot only if it turned with the knuckle too (MasksOf).
        const bool inKn = knM & bit, inTip = (FingerSlots(c, tip) & (knM ? knM : ~0u)) & bit;
        if (!inKn && !inTip) continue;
        e.slotFinger[s] = f, e.slotKnuckle[s] = inKn, e.slotTip[s] = inTip;
        if (c.haveRel0[k]) e.rel0[s] = c.rel0[k][s];
        break;
      }
    }
    for (int k = 0; k < 2; ++k) {
      e.pinned[k] = pin[k] && c.haveRel0[k];
      if (const Knuckles kn = KnucklesOf(c, T, k); kn.ok) {  // 9b
        e.haveKnuckles[k] = true, e.palmNormal[k] = kn.normal;
        for (int f = 0; f < 4; ++f) e.knuckle[k][f] = kn.p[f];
      }
      e.ownFingers[k] = T.ownFingers[k];
      if (pin[k]) e.palm[k] = pinned[k];
      for (int f = 0; f < 4; ++f) {
        e.curl[k][f] = T.curl[k][f];
        const int probes[2] = {(k == 0 ? kLFinger0 : kRFinger0) + f, (k == 0 ? kLFinger01 : kRFinger01) + f};
        for (int j = 0; j < 2; ++j) {
          Affine d;
          if (!(c.haveJoint & (1ull << probes[j])) || !FingerTurn(probes[j], d)) continue;
          e.haveJoint[k][f][j] = AxisPivot(d, e.jointAngle[k][f][j], e.jointAxis[k][f][j], e.jointPivot[k][f][j]);
        }
      }
    }
    e.knuckleDeg = T.knuckleDeg, e.tipDeg = T.tipDeg, e.thumbDeg = T.thumbDeg, e.leftSign = T.leftSign, e.pinkySpreadDeg = T.pinkySpreadDeg;
    for (int f = 0; f < 4; ++f) e.fingerLen[f] = T.fingerLen[f];
  } else if (pass == 0) {
    g_lastExport.valid = false;
  }
  return true;
}

}  // namespace scctvr::handpal

namespace scctvr::handpal {
void SetExportWanted(bool on) { g_exportWant = on; }
bool LastExport(HandExport& out) {
  if (!g_lastExport.valid) return false;
  out = g_lastExport;
  return true;
}
}  // namespace scctvr::handpal

namespace scctvr::handpal {
bool PaletteToWorld(const float mvp[4][4], int pass, Affine& out) {
  double loc[3];
  int32_t rot[3];
  return camera::EyeCamera(pass, loc, rot) && WorldFromPalette(mvp, loc, rot, out);
}
}  // namespace scctvr::handpal

namespace scctvr::handpal {
// 9b (glove swap): what each palette slot of one of his draws is - for drawing another outfit's glove with this one's
// bones. A finger's tip slot only counts if it also turned with the knuckle (MasksOf).
bool SlotRoles(unsigned chunkKey, int pass, int8_t roles[19], uint8_t& gloves) {
  std::lock_guard lock(g_mutex);
  gloves = 0;
  for (int s = 0; s < kSlots; ++s) roles[s] = -1;
  const auto it = g_chunks.find(chunkKey * 4 + static_cast<unsigned>(pass + 1));
  if (it == g_chunks.end()) return false;
  const Chunk& c = it->second;
  const FingerMasks m = MasksOf(c);
  for (int k = 0; k < 2; ++k) {
    if (FingersIn(m, k)) gloves |= 1u << k;
    auto mark = [&](uint32_t mask, int role) {
      for (int s = 0; s < kSlots; ++s)
        if ((mask & (1u << s)) && roles[s] < 0) roles[s] = static_cast<int8_t>(k * 16 + role);
    };
    for (int f = 0; f < 4; ++f) mark(m.tip[k][f], 2 + f * 2), mark(m.kn[k][f] & ~m.tip[k][f], 1 + f * 2);
    mark(c.group[k == 0 ? kLHand : kRHand], kRolePalm);
    mark(c.group[k == 0 ? kLForearm : kRForearm], kRoleForearm);
    mark(c.group[k == 0 ? kLUpperArm : kRUpperArm], kRoleUpperArm);
    mark(c.group[k == 0 ? kLClavicle : kRClavicle], kRoleClavicle);
  }
  return true;
}
}  // namespace scctvr::handpal
