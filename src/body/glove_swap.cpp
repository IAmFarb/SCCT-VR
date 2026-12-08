#include "body/glove_swap.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "body/hand_palette.h"
#include "core/mod.h"
#include "diagnostics/log.h"
#include "render/managed_pool.h"

namespace scctvr::gloveswap {
namespace {

// --- What's saved: per hand, the triangles of its glove (and the vertices they use, as the game keeps them).
struct SavedTex {
  int stage = 0;
  D3DFORMAT fmt = D3DFMT_UNKNOWN;
  UINT w = 0, h = 0;
  std::vector<UINT> pitch, rows;            // Per level.
  std::vector<std::vector<uint8_t>> level;  // Per level: rows x pitch bytes.
};
struct SavedHand {
  bool have = false;
  uint64_t outfit = 0;  // A fingerprint of the draw it came from (the same outfit draws the same vertices).
  uint32_t stride = 0;
  int idxOffset = -1, idxType = 0;
  bool regIndices = false;  // Its bone numbers are shader registers (3 a slot), not slots.
  std::vector<D3DVERTEXELEMENT9> decl;
  std::vector<uint8_t> verts;
  std::vector<int8_t> roles;  // 4 a vertex: what part of his hand each bone it follows is (handpal::SlotRoles).
  std::vector<uint32_t> tris;
  std::vector<SavedTex> tex;
};
SavedHand g_saved[2];
bool g_loaded = false;
std::mutex g_mutex;  // g_saved (saved on the render thread, forgotten from the menu).
std::atomic<bool> g_saveWanted{false};
DWORD g_saveAskedAt = 0;

// --- On this device: per draw of his looked at, whether it's a different outfit's glove and, if so, the saved glove made
// for its bones.
struct Piece {
  int hand = 0;
  UINT baseVertex = 0, numVerts = 0, startIndex = 0, prims = 0;
};
struct Target {
  bool swap = false;
  IDirect3DVertexBuffer9* vb = nullptr;
  IDirect3DIndexBuffer9* ib = nullptr;
  uint32_t stride = 0;
  std::vector<Piece> pieces;
};
std::map<uint64_t, Target> g_targets;  // (chunk, pass) -> what to do.
IDirect3DDevice9* g_dev = nullptr;
std::vector<IDirect3DTexture9*> g_texOnDev[2];  // The saved textures on the GPU, per hand (as SavedHand::tex).

std::wstring FilePath() { return mod::DataDir() + L"\\hands_reference.bin"; }
uint64_t TargetKey(unsigned chunk, int pass) { return (uint64_t(chunk) << 8) | uint64_t(pass + 1); }
uint64_t Fingerprint(const std::vector<uint8_t>& v) {
  uint64_t h = 1469598103934665603ull;  // FNV-1a
  for (uint8_t b : v) h = (h ^ b) * 1099511628211ull;
  return h ^ v.size();
}

// --- The bone numbers in a vertex: where each of its 4 sits in the vertex's bytes, read and written.
int IdxByte(int type, int k) { return type == D3DDECLTYPE_D3DCOLOR ? (k == 3 ? 3 : 2 - k) : k; }  // D3DCOLOR is stored BGRA.
int ReadSlot(const uint8_t* v, int offset, int type, int k, bool reg) {
  const int id = v[offset + IdxByte(type, k)];
  if (reg) return id % 3 == 0 && id / 3 < 19 ? id / 3 : -1;
  return id < 19 ? id : -1;
}
void WriteSlot(uint8_t* v, int offset, int type, int k, bool reg, int slot) { v[offset + IdxByte(type, k)] = static_cast<uint8_t>(reg ? slot * 3 : slot); }
bool RegisterIndices(const modelcap::RawDraw& d) {  // Any bone number past the slots: they're registers.
  if (d.idxOffset < 0) return false;
  for (size_t i = 0; i + d.stride <= d.verts.size(); i += d.stride)
    for (int k = 0; k < 4; ++k)
      if (d.verts[i + d.idxOffset + k] >= 19) return true;
  return false;
}

// --- The file.
template <typename T>
void Wr(FILE* f, const T& v) { fwrite(&v, sizeof v, 1, f); }
template <typename T>
bool Rd(FILE* f, T& v) { return fread(&v, sizeof v, 1, f) == 1; }
template <typename T>
void WrVec(FILE* f, const std::vector<T>& v) { Wr(f, static_cast<uint32_t>(v.size())); if (!v.empty()) fwrite(v.data(), sizeof(T), v.size(), f); }
template <typename T>
bool RdVec(FILE* f, std::vector<T>& v, uint32_t max) {
  uint32_t n = 0;
  if (!Rd(f, n) || n > max) return false;
  v.resize(n);
  return n == 0 || fread(v.data(), sizeof(T), n, f) == n;
}
constexpr uint32_t kMagic = 0x53564C47, kVersion = 1;  // "GLVS"
void WriteFile() {
  FILE* f = nullptr;
  if (_wfopen_s(&f, FilePath().c_str(), L"wb") || !f) return;
  Wr(f, kMagic), Wr(f, kVersion);
  for (const SavedHand& h : g_saved) {
    Wr(f, static_cast<uint8_t>(h.have));
    if (!h.have) continue;
    Wr(f, h.outfit), Wr(f, h.stride), Wr(f, h.idxOffset), Wr(f, h.idxType), Wr(f, static_cast<uint8_t>(h.regIndices));
    WrVec(f, h.decl), WrVec(f, h.verts), WrVec(f, h.roles), WrVec(f, h.tris);
    Wr(f, static_cast<uint32_t>(h.tex.size()));
    for (const SavedTex& t : h.tex) {
      Wr(f, t.stage), Wr(f, t.fmt), Wr(f, t.w), Wr(f, t.h), WrVec(f, t.pitch), WrVec(f, t.rows);
      for (const auto& l : t.level) WrVec(f, l);
    }
  }
  fclose(f);
}
void LoadFile() {
  if (g_loaded) return;
  g_loaded = true;
  FILE* f = nullptr;
  if (_wfopen_s(&f, FilePath().c_str(), L"rb") || !f) return;
  uint32_t magic = 0, version = 0;
  bool ok = Rd(f, magic) && Rd(f, version) && magic == kMagic && version == kVersion;
  for (SavedHand& h : g_saved) {
    if (!ok) break;
    uint8_t have = 0, reg = 0;
    ok = Rd(f, have);
    h = SavedHand{};
    if (!ok || !have) continue;
    ok = Rd(f, h.outfit) && Rd(f, h.stride) && Rd(f, h.idxOffset) && Rd(f, h.idxType) && Rd(f, reg) && RdVec(f, h.decl, 64) &&
         RdVec(f, h.verts, 64u << 20) && RdVec(f, h.roles, 16u << 20) && RdVec(f, h.tris, 16u << 20);
    h.regIndices = reg != 0;
    uint32_t nt = 0;
    ok = ok && Rd(f, nt) && nt <= 8;
    for (uint32_t i = 0; ok && i < nt; ++i) {
      SavedTex t;
      ok = Rd(f, t.stage) && Rd(f, t.fmt) && Rd(f, t.w) && Rd(f, t.h) && RdVec(f, t.pitch, 16) && RdVec(f, t.rows, 16) && t.pitch.size() == t.rows.size();
      t.level.resize(t.pitch.size());
      for (auto& l : t.level) ok = ok && RdVec(f, l, 64u << 20);
      if (ok) h.tex.push_back(std::move(t));
    }
    h.have = ok && h.stride && !h.tris.empty() && h.roles.size() * h.stride == h.verts.size() * 4;
  }
  fclose(f);
  if (!ok) {
    LOG_W("gloves", "hands_reference.bin couldn't be read: each level's own gloves");
    for (SavedHand& h : g_saved) h = SavedHand{};
    return;
  }
  LOG_I("gloves", "saved gloves read: left %s (%zu triangles), right %s (%zu triangles)", g_saved[0].have ? "yes" : "no",
        g_saved[0].tris.size() / 3, g_saved[1].have ? "yes" : "no", g_saved[1].tris.size() / 3);
}

// --- Saving: the textures bound for this draw (stages 0-3, 2D ones), read from their CPU copies.
std::vector<SavedTex> ReadTextures(IDirect3DDevice9* dev) {
  std::vector<SavedTex> out;
  for (DWORD stage = 0; stage < 4; ++stage) {
    IDirect3DBaseTexture9* base = nullptr;
    if (FAILED(dev->GetTexture(stage, &base)) || !base) continue;
    if (base->GetType() == D3DRTYPE_TEXTURE) {
      auto* tex = static_cast<IDirect3DTexture9*>(base);
      IDirect3DTexture9* src = render::managed::TwinTexture(tex);  // Its SYSTEMMEM copy (9Ex), AddRef'd.
      if (!src) {
        D3DSURFACE_DESC d0{};
        tex->GetLevelDesc(0, &d0);
        if (d0.Pool != D3DPOOL_DEFAULT) src = tex, src->AddRef();  // A MANAGED/SYSTEMMEM one reads itself.
      }
      if (src) {
        SavedTex t;
        t.stage = static_cast<int>(stage);
        D3DSURFACE_DESC d{};
        src->GetLevelDesc(0, &d);
        t.fmt = d.Format, t.w = d.Width, t.h = d.Height;
        const bool block = d.Format == D3DFMT_DXT1 || d.Format == D3DFMT_DXT2 || d.Format == D3DFMT_DXT3 || d.Format == D3DFMT_DXT4 || d.Format == D3DFMT_DXT5;
        bool ok = true;
        for (UINT l = 0; ok && l < src->GetLevelCount(); ++l) {
          D3DSURFACE_DESC ld{};
          src->GetLevelDesc(l, &ld);
          D3DLOCKED_RECT lr{};
          if (FAILED(src->LockRect(l, &lr, nullptr, D3DLOCK_READONLY))) {
            ok = false;
            break;
          }
          const UINT rows = block ? std::max(1u, (ld.Height + 3) / 4) : ld.Height;
          t.pitch.push_back(static_cast<UINT>(lr.Pitch)), t.rows.push_back(rows);
          t.level.emplace_back(static_cast<const uint8_t*>(lr.pBits), static_cast<const uint8_t*>(lr.pBits) + size_t(lr.Pitch) * rows);
          src->UnlockRect(l);
        }
        src->Release();
        if (ok && !t.level.empty()) out.push_back(std::move(t));
      }
    }
    base->Release();
  }
  return out;
}

// A glove (hand k) from one of his draws: the triangles touching that hand's palm or fingers, and the vertices they use.
bool Extract(const modelcap::RawDraw& d, const int8_t roles[19], int k, bool reg, SavedHand& out) {
  if (d.idxOffset < 0 || !d.stride) return false;
  const size_t n = d.verts.size() / d.stride;
  auto isHand = [&](int role) { return role >= k * 16 && role <= k * 16 + 8; };  // Palm or a finger.
  std::vector<int> remap(n, -1);
  out = SavedHand{};
  for (size_t t = 0; t + 2 < d.tris.size(); t += 3) {
    bool mine = false;
    for (int c = 0; c < 3 && !mine; ++c) {
      const uint8_t* v = &d.verts[size_t(d.tris[t + c]) * d.stride];
      for (int b = 0; b < 4 && !mine; ++b) {
        const int s = ReadSlot(v, d.idxOffset, d.idxType, b, reg);
        mine = s >= 0 && isHand(roles[s]);
      }
    }
    if (!mine) continue;
    for (int c = 0; c < 3; ++c) {
      const uint32_t vi = d.tris[t + c];
      if (remap[vi] < 0) {
        remap[vi] = static_cast<int>(out.verts.size() / d.stride);
        const uint8_t* v = &d.verts[size_t(vi) * d.stride];
        out.verts.insert(out.verts.end(), v, v + d.stride);
        for (int b = 0; b < 4; ++b) {
          const int s = ReadSlot(v, d.idxOffset, d.idxType, b, reg);
          out.roles.push_back(s >= 0 ? roles[s] : static_cast<int8_t>(-1));
        }
      }
      out.tris.push_back(static_cast<uint32_t>(remap[vi]));
    }
  }
  if (out.tris.empty()) return false;
  out.have = true, out.stride = d.stride, out.idxOffset = d.idxOffset, out.idxType = d.idxType, out.regIndices = reg;
  out.outfit = Fingerprint(d.verts);
  return true;
}

// The slot of this draw for a saved bone's part of his hand - or the nearest part it has (a tip: its knuckle; then the palm).
int SlotFor(int role, const int8_t roles[19], int hand) {
  auto find = [&](int r) {
    for (int s = 0; s < 19; ++s)
      if (roles[s] == r) return s;
    return -1;
  };
  int s = role >= 0 ? find(role) : -1;
  if (s < 0 && role >= 0 && (role % 16) >= 1 && (role % 16) <= 8 && (role % 16) % 2 == 0) s = find(role - 1);  // Tip -> knuckle.
  if (s < 0 && role >= 0 && (role % 16) >= 9) s = find(hand * 16 + handpal::kRoleForearm);  // Arm -> forearm.
  if (s < 0) s = find(hand * 16 + handpal::kRolePalm);
  return s;
}

void ReleaseTargets() {
  for (auto& [k, t] : g_targets) {
    if (t.vb) t.vb->Release();
    if (t.ib) t.ib->Release();
  }
  g_targets.clear();
  for (auto& v : g_texOnDev) {
    for (IDirect3DTexture9* t : v)
      if (t) t->Release();
    v.clear();
  }
}

// The saved textures on this device (made once): a SYSTEMMEM copy filled, sent to a DEFAULT one.
void MakeTextures(IDirect3DDevice9* dev, int hand) {
  if (!g_texOnDev[hand].empty()) return;
  for (const SavedTex& t : g_saved[hand].tex) {
    IDirect3DTexture9 *sys = nullptr, *gpu = nullptr;
    const UINT levels = static_cast<UINT>(t.level.size());
    bool ok = SUCCEEDED(dev->CreateTexture(t.w, t.h, levels, 0, t.fmt, D3DPOOL_SYSTEMMEM, &sys, nullptr)) && sys &&
              SUCCEEDED(dev->CreateTexture(t.w, t.h, levels, 0, t.fmt, D3DPOOL_DEFAULT, &gpu, nullptr)) && gpu;
    for (UINT l = 0; ok && l < levels; ++l) {
      D3DLOCKED_RECT lr{};
      if (FAILED(sys->LockRect(l, &lr, nullptr, 0))) {
        ok = false;
        break;
      }
      const UINT row = std::min<UINT>(t.pitch[l], static_cast<UINT>(lr.Pitch));
      for (UINT r = 0; r < t.rows[l]; ++r)
        memcpy(static_cast<uint8_t*>(lr.pBits) + size_t(r) * lr.Pitch, t.level[l].data() + size_t(r) * t.pitch[l], row);
      sys->UnlockRect(l);
    }
    ok = ok && SUCCEEDED(dev->UpdateTexture(sys, gpu));
    if (sys) sys->Release();
    if (!ok && gpu) gpu->Release(), gpu = nullptr;
    if (!ok) LOG_W("gloves", "a saved glove texture (%ux%u, format %d) couldn't be made: that stage keeps the level's own", t.w, t.h, t.fmt);
    g_texOnDev[hand].push_back(gpu);
  }
}

// A different outfit's draw of his: the saved gloves for the hands it has, their bones set to its slots.
void Build(IDirect3DDevice9* dev, Target& tg, const modelcap::RawDraw& d, const int8_t roles[19], uint8_t gloves) {
  std::vector<uint8_t> verts;
  std::vector<uint32_t> idx;
  const bool reg = RegisterIndices(d);  // As this draw numbers its bones (the same shader: the same way).
  for (int k = 0; k < 2; ++k) {
    const SavedHand& h = g_saved[k];
    if (!(gloves & (1u << k))) continue;
    if (!h.have) {  // A glove here with none saved for that hand: this draw stays the level's own (else that hand would vanish).
      tg.pieces.clear();
      return;
    }
    if (h.stride != d.stride || h.idxOffset != d.idxOffset || h.idxType != d.idxType) {
      LOG_W("gloves", "the saved %s glove's vertices aren't laid out as this level's (stride %u/%u): its own glove drawn", k ? "right" : "left", h.stride, d.stride);
      tg.pieces.clear();
      return;
    }
    Piece p;
    p.hand = k, p.baseVertex = static_cast<UINT>(verts.size() / h.stride), p.numVerts = static_cast<UINT>(h.verts.size() / h.stride);
    p.startIndex = static_cast<UINT>(idx.size()), p.prims = static_cast<UINT>(h.tris.size() / 3);
    const size_t at = verts.size();
    verts.insert(verts.end(), h.verts.begin(), h.verts.end());
    for (UINT v = 0; v < p.numVerts; ++v)
      for (int b = 0; b < 4; ++b) {
        const int s = SlotFor(h.roles[size_t(v) * 4 + b], roles, k);
        WriteSlot(&verts[at + size_t(v) * h.stride], h.idxOffset, h.idxType, b, reg, s >= 0 ? s : 0);
      }
    for (uint32_t i : h.tris) idx.push_back(i);  // (Each piece is drawn with its own base vertex.)
    tg.pieces.push_back(p);
    MakeTextures(dev, k);
  }
  if (tg.pieces.empty()) return;
  const bool wide = verts.size() / d.stride > 65535;
  if (FAILED(dev->CreateVertexBuffer(static_cast<UINT>(verts.size()), D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &tg.vb, nullptr)) ||
      FAILED(dev->CreateIndexBuffer(static_cast<UINT>(idx.size() * (wide ? 4 : 2)), D3DUSAGE_WRITEONLY, wide ? D3DFMT_INDEX32 : D3DFMT_INDEX16,
                                    D3DPOOL_DEFAULT, &tg.ib, nullptr))) {
    LOG_W("gloves", "couldn't make the saved gloves' buffers: this level's own drawn");
    if (tg.vb) tg.vb->Release(), tg.vb = nullptr;
    if (tg.ib) tg.ib->Release(), tg.ib = nullptr;
    tg.pieces.clear();
    return;
  }
  void* p = nullptr;
  if (SUCCEEDED(tg.vb->Lock(0, 0, &p, 0)) && p) memcpy(p, verts.data(), verts.size()), tg.vb->Unlock();
  p = nullptr;
  if (SUCCEEDED(tg.ib->Lock(0, 0, &p, 0)) && p) {
    if (wide) memcpy(p, idx.data(), idx.size() * 4);
    else
      for (size_t i = 0; i < idx.size(); ++i) static_cast<uint16_t*>(p)[i] = static_cast<uint16_t>(idx[i]);
    tg.ib->Unlock();
  }
  tg.stride = d.stride, tg.swap = true;
}

}  // namespace

void RequestSave() { g_saveAskedAt = GetTickCount(), g_saveWanted = true; LOG_I("gloves", "saving the gloves drawn next as the ones for every level"); }
bool SavePending() { return g_saveWanted; }
bool HaveSaved() {
  std::lock_guard lock(g_mutex);
  LoadFile();
  return g_saved[0].have || g_saved[1].have;
}
void Forget() {
  std::lock_guard lock(g_mutex);
  for (SavedHand& h : g_saved) h = SavedHand{};
  g_loaded = true;
  DeleteFileW(FilePath().c_str());
  for (auto& [k, t] : g_targets) t.swap = false;  // (Their buffers go with the device.)
  LOG_I("gloves", "saved gloves forgotten: each level's own");
}

bool WantsDraw(unsigned chunkKey, int pass) {
  if (pass < 0) return false;
  if (g_saveWanted && pass == 0) return true;
  if (!mod::Cfg()->GetBool("body.glove_swap", false)) return false;
  std::lock_guard lock(g_mutex);
  LoadFile();
  if (!g_saved[0].have && !g_saved[1].have) return false;
  return !g_targets.count(TargetKey(chunkKey, pass));
}

void TakeDraw(IDirect3DDevice9* dev, unsigned chunkKey, int pass, const modelcap::RawDraw& d) {
  int8_t roles[19];
  uint8_t gloves = 0;
  if (!handpal::SlotRoles(chunkKey, pass, roles, gloves)) return;  // Not measured yet: looked at again next time.
  if (dev != g_dev) ReleaseTargets(), g_dev = dev;
  std::lock_guard lock(g_mutex);
  if (g_saveWanted && pass == 0 && gloves) {  // Saving: each glove this draw has.
    const bool reg = RegisterIndices(d);
    std::vector<SavedTex> tex;
    bool any = false;
    for (int k = 0; k < 2; ++k) {
      if (!(gloves & (1u << k))) continue;
      SavedHand h;
      if (!Extract(d, roles, k, reg, h)) continue;
      IDirect3DVertexDeclaration9* vd = nullptr;
      if (SUCCEEDED(dev->GetVertexDeclaration(&vd)) && vd) {
        D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1];
        UINT ne = MAXD3DDECLLENGTH + 1;
        if (SUCCEEDED(vd->GetDeclaration(el, &ne))) h.decl.assign(el, el + ne);
        vd->Release();
      }
      if (tex.empty()) tex = ReadTextures(dev);
      h.tex = tex;
      LOG_I("gloves", "saved the %s glove: %zu triangles, %zu vertices, %zu texture(s)", k ? "right" : "left", h.tris.size() / 3,
            h.verts.size() / h.stride, h.tex.size());
      g_saved[k] = std::move(h);
      any = true;
    }
    g_loaded = true;
    // Both gloves (they may be in two draws of the same frame), or what was found within 3 s.
    if ((g_saved[0].have && g_saved[1].have) || (any && GetTickCount() - g_saveAskedAt > 3000) || GetTickCount() - g_saveAskedAt > 10000) {
      g_saveWanted = false;
      WriteFile();
      ReleaseTargets();  // Looked at again against the new ones.
      LOG_I("gloves", "gloves saved (hands_reference.bin): used on every level whose gloves differ");
    }
    return;
  }
  if (!gloves) {  // Not a glove, or his fingers not measured yet: looked at again for ~600 frames, then left.
    static std::map<uint64_t, int> looks;
    if (++looks[TargetKey(chunkKey, pass)] > 600) g_targets[TargetKey(chunkKey, pass)];
    return;
  }
  Target& tg = g_targets[TargetKey(chunkKey, pass)];
  const uint64_t print = Fingerprint(d.verts);
  bool same = true;
  for (int k = 0; k < 2; ++k)
    if ((gloves & (1u << k)) && g_saved[k].have && g_saved[k].outfit != print) same = false;
  if (same) {
    LOG_I("gloves", "draw %u: these are the saved gloves' outfit - drawn as it is", chunkKey);
    return;
  }
  Build(dev, tg, d, roles, gloves);
  if (tg.swap) LOG_I("gloves", "draw %u (pass %d): another outfit's gloves - the saved ones drawn in their place (%zu piece(s))", chunkKey, pass, tg.pieces.size());
}

bool Draw(IDirect3DDevice9* dev, unsigned chunkKey, int pass, DIP_t dip) {
  if (pass < 0 || dev != g_dev || g_targets.empty() || !mod::Cfg()->GetBool("body.glove_swap", false)) return false;
  const auto it = g_targets.find(TargetKey(chunkKey, pass));
  if (it == g_targets.end() || !it->second.swap) return false;
  const Target& tg = it->second;
  IDirect3DVertexBuffer9* oVB = nullptr;
  UINT oOff = 0, oStride = 0;
  IDirect3DIndexBuffer9* oIB = nullptr;
  dev->GetStreamSource(0, &oVB, &oOff, &oStride);
  dev->GetIndices(&oIB);
  dev->SetStreamSource(0, tg.vb, 0, tg.stride);
  dev->SetIndices(tg.ib);
  for (const Piece& p : tg.pieces) {
    IDirect3DBaseTexture9* old[4] = {};
    const auto& saved = g_saved[p.hand].tex;
    const auto& onDev = g_texOnDev[p.hand];
    for (size_t i = 0; i < saved.size() && i < onDev.size(); ++i)
      if (onDev[i] && saved[i].stage < 4) dev->GetTexture(saved[i].stage, &old[saved[i].stage]), dev->SetTexture(saved[i].stage, onDev[i]);
    dip(dev, D3DPT_TRIANGLELIST, static_cast<INT>(p.baseVertex), 0, p.numVerts, p.startIndex, p.prims);
    for (size_t i = 0; i < saved.size() && i < onDev.size(); ++i)
      if (onDev[i] && saved[i].stage < 4) {
        dev->SetTexture(saved[i].stage, old[saved[i].stage]);
        if (old[saved[i].stage]) old[saved[i].stage]->Release(), old[saved[i].stage] = nullptr;
      }
  }
  dev->SetStreamSource(0, oVB, oOff, oStride);
  dev->SetIndices(oIB);
  if (oVB) oVB->Release();
  if (oIB) oIB->Release();
  return true;
}

void OnDeviceLost() { ReleaseTargets(), g_dev = nullptr; }

}  // namespace scctvr::gloveswap
