// Offline reader for SCCTVR\sam_capture.bin (7f/7k: one frame of Sam's GPU-skinned draws). Prints each draw (vertex
// layout, which bone-palette slots its vertices use, size), skins every vertex with the captured palette (c36.., 3
// registers a slot) and writes an OBJ of the posed body plus a PNG preview per draw, front view, so his hands can be
// looked at: are the fingers separate geometry, and which slots move them.
// Usage: samcap.exe <sam_capture.bin> <output folder>
#define NOMINMAX
#include <windows.h>
#include <d3d9.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace {

struct Draw {
  int32_t base = 0;
  uint32_t minIndex = 0, numVertices = 0, startIndex = 0, primCount = 0, type = 0;
  int32_t pass = 0;
  uint32_t tex = 0;
  std::vector<D3DVERTEXELEMENT9> decl;
  float c8[16] = {};
  float pal[57][4] = {};
  std::vector<uint8_t> verts;
  uint32_t isz = 0;
  std::vector<uint32_t> idx;
};

struct Reader {
  const std::vector<uint8_t>& b;
  size_t p = 0;
  bool ok = true;
  template <typename T>
  T Get() {
    T v{};
    if (p + sizeof(T) > b.size()) return ok = false, v;
    memcpy(&v, &b[p], sizeof(T));
    p += sizeof(T);
    return v;
  }
  void Bytes(void* out, size_t n) {
    if (p + n > b.size()) return void(ok = false);
    memcpy(out, &b[p], n);
    p += n;
  }
};

struct V3 {
  double x, y, z;
};

// The element at `usage`, or nullptr.
const D3DVERTEXELEMENT9* Elem(const Draw& d, BYTE usage) {
  for (const auto& e : d.decl)
    if (e.Usage == usage && e.Stream == 0) return &e;
  return nullptr;
}

// Blend indices and weights of a vertex (UBYTE4 / D3DCOLOR indices, UBYTE4N / FLOAT weights - whatever the decl says).
void Blend(const Draw& d, const uint8_t* v, int ids[4], double w[4]) {
  for (int i = 0; i < 4; ++i) ids[i] = 0, w[i] = 0;
  if (const auto* e = Elem(d, D3DDECLUSAGE_BLENDINDICES)) {
    const uint8_t* p = v + e->Offset;
    const int color[4] = {p[2], p[1], p[0], p[3]};  // D3DCOLOR reaches the shader as (r, g, b, a).
    for (int i = 0; i < 4; ++i) ids[i] = e->Type == D3DDECLTYPE_D3DCOLOR ? color[i] : p[i];
  }
  if (const auto* e = Elem(d, D3DDECLUSAGE_BLENDWEIGHT)) {
    const uint8_t* p = v + e->Offset;
    if (e->Type == D3DDECLTYPE_FLOAT1 || e->Type == D3DDECLTYPE_FLOAT2 || e->Type == D3DDECLTYPE_FLOAT3 || e->Type == D3DDECLTYPE_FLOAT4) {
      const int n = e->Type - D3DDECLTYPE_FLOAT1 + 1;
      double s = 0;
      for (int i = 0; i < n; ++i) w[i] = reinterpret_cast<const float*>(p)[i], s += w[i];
      if (n < 4) w[n] = std::max(0.0, 1.0 - s);
    } else {
      const int color[4] = {p[2], p[1], p[0], p[3]};  // D3DCOLOR order, as for the indices.
      for (int i = 0; i < 4; ++i) w[i] = (e->Type == D3DDECLTYPE_D3DCOLOR ? color[i] : p[i]) / 255.0;
    }
  } else {
    w[0] = 1;
  }
}

V3 Pos(const Draw& d, const uint8_t* v) {
  const auto* e = Elem(d, D3DDECLUSAGE_POSITION);
  const float* f = reinterpret_cast<const float*>(v + (e ? e->Offset : 0));
  return {f[0], f[1], f[2]};
}

// Palette slot s: 3 registers, rows of a 3x4 matrix (vs_1_1 m4x3 style: out.x = dot(pos, r0) ...).
V3 Skin(const Draw& d, const V3& p, const int ids[4], const double w[4]) {
  V3 o{0, 0, 0};
  for (int i = 0; i < 4; ++i) {
    if (w[i] <= 0) continue;
    const int s = ids[i] < 19 ? ids[i] : ids[i] % 3 == 0 ? ids[i] / 3 : -1;  // A slot (or a register number, 3 a slot).
    if (s < 0 || s * 3 + 2 >= 57) continue;
    const float* r0 = d.pal[s * 3], *r1 = d.pal[s * 3 + 1], *r2 = d.pal[s * 3 + 2];
    o.x += w[i] * (p.x * r0[0] + p.y * r0[1] + p.z * r0[2] + r0[3]);
    o.y += w[i] * (p.x * r1[0] + p.y * r1[1] + p.z * r1[2] + r1[3]);
    o.z += w[i] * (p.x * r2[0] + p.y * r2[1] + p.z * r2[2] + r2[3]);
  }
  return o;
}

bool SavePng(const std::wstring& path, int w, int h, const std::vector<uint8_t>& bgra) {
  IWICImagingFactory* f = nullptr;
  IWICBitmapEncoder* enc = nullptr;
  IWICBitmapFrameEncode* frame = nullptr;
  IWICStream* s = nullptr;
  bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
            SUCCEEDED(f->CreateStream(&s)) && SUCCEEDED(s->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
            SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && SUCCEEDED(enc->Initialize(s, WICBitmapEncoderNoCache)) &&
            SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) && SUCCEEDED(frame->SetSize(w, h));
  WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
  ok = ok && SUCCEEDED(frame->SetPixelFormat(&fmt)) &&
       SUCCEEDED(frame->WritePixels(h, w * 4, static_cast<UINT>(bgra.size()), const_cast<BYTE*>(bgra.data()))) && SUCCEEDED(frame->Commit()) &&
       SUCCEEDED(enc->Commit());
  if (frame) frame->Release();
  if (enc) enc->Release();
  if (s) s->Release();
  if (f) f->Release();
  return ok;
}

// Triangles of a draw (list or strip), as vertex numbers into its captured vertices.
std::vector<uint32_t> Triangles(const Draw& d) {
  std::vector<uint32_t> t;
  if (d.type == D3DPT_TRIANGLELIST) {
    t = d.idx;
  } else if (d.type == D3DPT_TRIANGLESTRIP) {
    for (size_t i = 2; i < d.idx.size(); ++i) {
      uint32_t a = d.idx[i - 2], b = d.idx[i - 1], c = d.idx[i];
      if (a == b || b == c || a == c) continue;
      if (i % 2) std::swap(a, b);
      t.insert(t.end(), {a, b, c});
    }
  }
  return t;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc < 3) return printf("usage: samcap <sam_capture.bin> <out dir>\n"), 1;
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  FILE* f = nullptr;
  if (_wfopen_s(&f, argv[1], L"rb") || !f) return printf("can't open the capture\n"), 1;
  std::vector<uint8_t> b;
  uint8_t buf[65536];
  for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) b.insert(b.end(), buf, buf + n);
  fclose(f);
  if (b.size() < 8 || memcmp(b.data(), "SAMCAP1", 8)) return printf("not a capture\n"), 1;
  Reader r{b, 8};
  std::vector<Draw> draws;
  while (r.ok && r.p + 4 <= b.size()) {
    char tag[4];
    r.Bytes(tag, 4);
    if (memcmp(tag, "DRAW", 4)) break;
    Draw d;
    d.base = r.Get<int32_t>(), d.minIndex = r.Get<uint32_t>(), d.numVertices = r.Get<uint32_t>(), d.startIndex = r.Get<uint32_t>();
    d.primCount = r.Get<uint32_t>(), d.type = r.Get<uint32_t>(), d.pass = r.Get<int32_t>(), d.tex = r.Get<uint32_t>();
    const uint32_t nDecl = r.Get<uint32_t>();
    d.decl.resize(nDecl);
    r.Bytes(d.decl.data(), nDecl * sizeof(D3DVERTEXELEMENT9));
    r.Bytes(d.c8, sizeof d.c8);
    r.Bytes(d.pal, sizeof d.pal);
    d.verts.resize(r.Get<uint32_t>());
    r.Bytes(d.verts.data(), d.verts.size());
    d.isz = r.Get<uint32_t>();
    d.idx.resize(r.Get<uint32_t>());
    r.Bytes(d.idx.data(), d.idx.size() * 4);
    if (r.ok) draws.push_back(std::move(d));
  }
  printf("%zu draws\n", draws.size());
  if (!draws.empty()) {
    printf("vertex layout:");
    for (const auto& e : draws[0].decl)
      if (e.Stream != 0xFF) printf(" [usage %u.%u type %u @%u]", e.Usage, e.UsageIndex, e.Type, e.Offset);
    printf("\n");
  }
  const std::wstring out = argv[2];
  CreateDirectoryW(out.c_str(), nullptr);
  FILE* obj = nullptr;
  _wfopen_s(&obj, (out + L"\\sam.obj").c_str(), L"wb");
  size_t objBase = 1;
  // Optional zoom: samcap.exe <bin> <out> <draw> <zmin> <zmax> renders only that draw's triangles with every corner
  // in that height band (posed), 512 px a view, to zoom on a hand.
  const int zoomDraw = argc > 5 ? _wtoi(argv[3]) : -1;
  const double zMin = argc > 5 ? _wtof(argv[4]) : 0, zMax = argc > 5 ? _wtof(argv[5]) : 0;
  for (size_t di = 0; di < draws.size(); ++di) {
    if (zoomDraw >= 0 && int(di) != zoomDraw) continue;
    const Draw& d = draws[di];
    const size_t n = d.verts.size() / 36;
    std::map<int, int> slots;  // Slot -> vertices weighted to it.
    std::vector<V3> posed(n);
    V3 lo{1e9, 1e9, 1e9}, hi{-1e9, -1e9, -1e9};
    for (size_t i = 0; i < n; ++i) {
      const uint8_t* v = d.verts.data() + i * 36;
      int ids[4];
      double w[4];
      Blend(d, v, ids, w);
      for (int k = 0; k < 4; ++k)
        if (w[k] > 0.01) ++slots[ids[k]];
      posed[i] = Skin(d, Pos(d, v), ids, w);
      lo = {std::min(lo.x, posed[i].x), std::min(lo.y, posed[i].y), std::min(lo.z, posed[i].z)};
      hi = {std::max(hi.x, posed[i].x), std::max(hi.y, posed[i].y), std::max(hi.z, posed[i].z)};
    }
    printf("draw %2zu: pass %d, %u verts, %u prims (type %u), tex %08X, box (%.1f %.1f %.1f)-(%.1f %.1f %.1f), slots:", di, d.pass, d.numVertices,
           d.primCount, d.type, d.tex, lo.x, lo.y, lo.z, hi.x, hi.y, hi.z);
    for (const auto& [s, c] : slots) printf(" %d(%d)", s, c);
    printf("\n");
    // OBJ: every draw's posed vertices, as its own group.
    auto tris = Triangles(d);
    if (zoomDraw >= 0) {  // Only the band's triangles; the box shrinks to them.
      std::vector<uint32_t> keep;
      lo = {1e9, 1e9, 1e9}, hi = {-1e9, -1e9, -1e9};
      for (size_t t = 0; t + 2 < tris.size(); t += 3) {
        bool in = true;
        for (int k = 0; k < 3; ++k) in = in && tris[t + k] < n && posed[tris[t + k]].z >= zMin && posed[tris[t + k]].z <= zMax;
        if (!in) continue;
        for (int k = 0; k < 3; ++k) {
          const V3& p = posed[tris[t + k]];
          keep.push_back(tris[t + k]);
          lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)}, hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        }
      }
      tris.swap(keep);
      printf("zoom: %zu triangles between z %.1f and %.1f\n", tris.size() / 3, zMin, zMax);
      // The band's vertices: which slots weigh on them, and the pieces they make (joined by shared triangles, and
      // by vertices at the same place - seams split a surface into copies).
      std::map<int, double> weight;
      std::set<uint32_t> used(tris.begin(), tris.end());
      for (uint32_t i : used) {
        int ids[4];
        double w[4];
        Blend(d, d.verts.data() + size_t(i) * 36, ids, w);
        for (int k = 0; k < 4; ++k)
          if (w[k] > 0.01) weight[ids[k]] += w[k];
      }
      printf("  slots (summed weight):");
      for (const auto& [s, w] : weight) printf(" %d:%.1f", s, w);
      printf("\n");
      // Per slot: the vertices it dominates (its biggest weight), their centre and spread - finger bones sit in rows.
      std::map<int, std::vector<uint32_t>> dominant;
      for (uint32_t i : used) {
        int ids[4];
        double w[4];
        Blend(d, d.verts.data() + size_t(i) * 36, ids, w);
        int best = 0;
        for (int k = 1; k < 4; ++k)
          if (w[k] > w[best]) best = k;
        dominant[ids[best]].push_back(i);
      }
      for (const auto& [s, vs] : dominant) {
        V3 c{0, 0, 0}, a{1e9, 1e9, 1e9}, b{-1e9, -1e9, -1e9};
        for (uint32_t i : vs) {
          const V3& p = posed[i];
          c = {c.x + p.x, c.y + p.y, c.z + p.z};
          a = {std::min(a.x, p.x), std::min(a.y, p.y), std::min(a.z, p.z)}, b = {std::max(b.x, p.x), std::max(b.y, p.y), std::max(b.z, p.z)};
        }
        const double k = 1.0 / vs.size();
        const float* r = d.pal[s * 3];
        printf("  slot %2d leads %3zu verts: centre (%.1f %.1f %.1f), box (%.1f %.1f %.1f)-(%.1f %.1f %.1f), palette t (%.1f %.1f %.1f)\n", s,
               vs.size(), c.x * k, c.y * k, c.z * k, a.x, a.y, a.z, b.x, b.y, b.z, d.pal[s * 3][3], d.pal[s * 3 + 1][3], d.pal[s * 3 + 2][3]);
        (void)r;
      }
      std::vector<uint32_t> parent(n);
      for (uint32_t i = 0; i < n; ++i) parent[i] = i;
      auto find = [&](uint32_t a) {
        while (parent[a] != a) a = parent[a] = parent[parent[a]];
        return a;
      };
      auto join = [&](uint32_t a, uint32_t b) { parent[find(a)] = find(b); };
      for (size_t t = 0; t + 2 < tris.size(); t += 3) join(tris[t], tris[t + 1]), join(tris[t + 1], tris[t + 2]);
      std::vector<uint32_t> list(used.begin(), used.end());
      for (size_t a = 0; a < list.size(); ++a)
        for (size_t b = a + 1; b < list.size(); ++b) {
          const V3 &p = posed[list[a]], &q = posed[list[b]];
          if (std::fabs(p.x - q.x) + std::fabs(p.y - q.y) + std::fabs(p.z - q.z) < 0.05) join(list[a], list[b]);
        }
      std::map<uint32_t, std::vector<uint32_t>> pieces;
      for (uint32_t i : list) pieces[find(i)].push_back(i);
      printf("  %zu pieces:\n", pieces.size());
      for (const auto& [root, vs] : pieces) {
        V3 a{1e9, 1e9, 1e9}, b{-1e9, -1e9, -1e9};
        std::map<int, double> pw;
        for (uint32_t i : vs) {
          const V3& p = posed[i];
          a = {std::min(a.x, p.x), std::min(a.y, p.y), std::min(a.z, p.z)}, b = {std::max(b.x, p.x), std::max(b.y, p.y), std::max(b.z, p.z)};
          int ids[4];
          double w[4];
          Blend(d, d.verts.data() + size_t(i) * 36, ids, w);
          for (int k = 0; k < 4; ++k)
            if (w[k] > 0.01) pw[ids[k]] += w[k];
        }
        printf("    %3zu verts, box (%.1f %.1f %.1f)-(%.1f %.1f %.1f), slots", vs.size(), a.x, a.y, a.z, b.x, b.y, b.z);
        for (const auto& [s, w] : pw) printf(" %d:%.1f", s, w);
        printf("\n");
      }
    }
    if (obj && zoomDraw < 0) {
      fprintf(obj, "g draw%02zu\n", di);
      for (const V3& p : posed) fprintf(obj, "v %.3f %.3f %.3f\n", p.x, p.y, p.z);
      for (size_t t = 0; t + 2 < tris.size(); t += 3)
        if (tris[t] < n && tris[t + 1] < n && tris[t + 2] < n)
          fprintf(obj, "f %zu %zu %zu\n", objBase + tris[t], objBase + tris[t + 1], objBase + tris[t + 2]);
      objBase += n;
    }
    // A preview: flat-shaded triangles seen down each of the three axes, side by side (256 px each).
    const int S = zoomDraw >= 0 ? 512 : 256, W = S * 3;
    std::vector<uint8_t> img(size_t(W) * S * 4, 0);
    std::vector<float> depth(size_t(W) * S, 1e30f);
    const double span = std::max({hi.x - lo.x, hi.y - lo.y, hi.z - lo.z, 1e-3});
    for (int view = 0; view < 3; ++view) {
      auto project = [&](const V3& p, double& u, double& v, double& z) {
        const double c[3] = {p.x - lo.x, p.y - lo.y, p.z - lo.z};
        const int a = view == 0 ? 0 : view == 1 ? 0 : 1, bb = view == 0 ? 1 : view == 1 ? 2 : 2, dz = 3 - a - bb;
        u = view * S + 8 + c[a] / span * (S - 16), v = S - 8 - c[bb] / span * (S - 16), z = c[dz];
      };
      for (size_t t = 0; t + 2 < tris.size(); t += 3) {
        if (tris[t] >= n || tris[t + 1] >= n || tris[t + 2] >= n) continue;
        const V3 &A = posed[tris[t]], &B = posed[tris[t + 1]], &C = posed[tris[t + 2]];
        double ux[3], vy[3], zz[3];
        project(A, ux[0], vy[0], zz[0]), project(B, ux[1], vy[1], zz[1]), project(C, ux[2], vy[2], zz[2]);
        const V3 e1{B.x - A.x, B.y - A.y, B.z - A.z}, e2{C.x - A.x, C.y - A.y, C.z - A.z};
        V3 nrm{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
        const double nl = std::sqrt(nrm.x * nrm.x + nrm.y * nrm.y + nrm.z * nrm.z);
        const double shade = nl > 0 ? 0.35 + 0.65 * std::fabs((view == 0 ? nrm.z : view == 1 ? nrm.y : nrm.x) / nl) : 0.5;
        const int x0 = std::max(view * S, int(std::floor(std::min({ux[0], ux[1], ux[2]})))), x1 = std::min(view * S + S - 1, int(std::ceil(std::max({ux[0], ux[1], ux[2]}))));
        const int y0 = std::max(0, int(std::floor(std::min({vy[0], vy[1], vy[2]})))), y1 = std::min(S - 1, int(std::ceil(std::max({vy[0], vy[1], vy[2]}))));
        const double den = (vy[1] - vy[2]) * (ux[0] - ux[2]) + (ux[2] - ux[1]) * (vy[0] - vy[2]);
        if (std::fabs(den) < 1e-9) continue;
        for (int y = y0; y <= y1; ++y)
          for (int x = x0; x <= x1; ++x) {
            const double l0 = ((vy[1] - vy[2]) * (x + 0.5 - ux[2]) + (ux[2] - ux[1]) * (y + 0.5 - vy[2])) / den;
            const double l1 = ((vy[2] - vy[0]) * (x + 0.5 - ux[2]) + (ux[0] - ux[2]) * (y + 0.5 - vy[2])) / den;
            const double l2 = 1 - l0 - l1;
            if (l0 < 0 || l1 < 0 || l2 < 0) continue;
            const float z = static_cast<float>(-(l0 * zz[0] + l1 * zz[1] + l2 * zz[2]));
            float& dd = depth[size_t(y) * W + x];
            if (z >= dd) continue;
            dd = z;
            uint8_t* px = &img[(size_t(y) * W + x) * 4];
            px[0] = px[1] = px[2] = static_cast<uint8_t>(255 * shade), px[3] = 255;
          }
      }
    }
    wchar_t name[64];
    swprintf_s(name, zoomDraw >= 0 ? L"\\zoom%02zu.png" : L"\\draw%02zu.png", di);
    SavePng(out + name, W, S, img);
  }
  if (obj) fclose(obj);
  printf("wrote sam.obj and draw##.png (front | side | top) to the output folder\n");
  return 0;
}
