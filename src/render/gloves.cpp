#include "render/gloves.h"

#include <windows.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

#include "core/mod.h"
#include "diagnostics/log.h"
#include "render/mesh.h"

namespace scctvr::gloves {
namespace {

using xrmath::Vec3;
using namespace mesh;

// --- The model, in the right hand's grip frame (OpenXR: +X right, +Y up, -Z forward through the curled fingers),
// metres. The controller's handle runs along Z through the origin; the palm lies against its +X side, the fingers stack
// along it (index in front) and wrap over the top towards -X. The left hand is the mirror (x -> -x).
// Sam's Chaos Theory gloves: black, padded backs and knuckles in a slightly lighter grey, a cuff, the suit sleeve.
const Vec3 kGlove{0.011, 0.011, 0.013}, kPad{0.032, 0.033, 0.037}, kCuff{0.019, 0.019, 0.021}, kSleeve{0.016, 0.019, 0.015};

// 7e: with wrapR > 0 the fingers hug a handle of that radius (each segment a chord of the circle round it); `centre`
// gets the handle's axis (on Z) in the hand frame.
void BuildHand(Builder& b, double curl, double index, double thumb, double wrapR = -1, Vec3* centre = nullptr) {
  // Palm (against the handle's +X side), the padded back of the hand, the ridge over the knuckles, the wrist.
  Blob(b, {0.034, -0.012, -0.002}, {0.014, 0, 0}, {0, 0.050, 0}, {0, 0, 0.044}, 0.45, kGlove);
  Blob(b, {0.049, -0.008, -0.002}, {0.006, 0, 0}, {0, 0.034, 0}, {0, 0, 0.034}, 0.4, kPad);
  Blob(b, {0.043, 0.029, -0.002}, {0.009, 0, 0}, {0, 0.010, 0}, {0, 0, 0.041}, 0.5, kPad);
  Blob(b, {0.034, -0.056, 0.004}, {0.019, 0, 0}, {0, 0.017, 0}, {0, 0, 0.034}, 0.8, kGlove);
  // Cuff and sleeve along the forearm (down and back from the wrist).
  const Vec3 wrist{0.034, -0.062, 0.006}, fore = xrmath::Normalize(Vec3{0.02, -0.62, 0.78});
  Tube(b, Add(wrist, Mul(fore, -0.006)), Add(wrist, Mul(fore, 0.046)), 0.032, 0.035, kCuff, 14);
  Blob(b, Add(wrist, Mul(fore, 0.020)), {0.036, 0, 0}, Mul(fore, 0.007), xrmath::Cross({0.036, 0, 0}, fore), 0.6, kPad, 6, 14);  // Strap.
  Tube(b, Add(wrist, Mul(fore, 0.046)), Add(wrist, Mul(fore, 0.175)), 0.038, 0.043, kSleeve, 14);
  // Fingers: index (front, -z) to little. Each joint bends towards -X about Z (over the handle); `curl` closes the
  // middle, ring and little fingers, `index` the index.
  struct F {
    double z, y, l1, l2, l3, r;
  };
  const F fingers[4] = {{-0.031, 0.033, 0.044, 0.026, 0.021, 0.0095},
                        {-0.011, 0.036, 0.048, 0.030, 0.023, 0.0098},
                        {0.009, 0.034, 0.045, 0.028, 0.022, 0.0092},
                        {0.027, 0.028, 0.036, 0.021, 0.019, 0.0082}};
  Vec3 sum{0, 0, 0};
  for (int f = 0; f < 4; ++f) {
    const F& d = fingers[f];
    const double c = f == 0 ? index : curl;
    const double rad = xrmath::kPi / 180;
    double a1 = (8 + 74 * c) * rad, a2 = a1 + (8 + 74 * c) * rad, a3 = a2 + (4 + 48 * c) * rad;
    double spread = (f - 1.5) * 0.006 * (1 - c);  // Open fingers fan out a little.
    if (wrapR > 0) {
      // 7e (user: "fingers that grip the barrel and the butt of the gun"): each segment is a chord of the circle the
      // finger's centre line makes round the handle (radius = handle + finger), so the finger lies on it all the way.
      // The circle's centre is beside the knuckle (the knuckle sits on the circle, heading round it).
      const double rc = wrapR + d.r;
      double th[3] = {2 * std::asin(std::min(0.99, d.l1 / (2 * rc))), 2 * std::asin(std::min(0.99, d.l2 / (2 * rc))),
                      2 * std::asin(std::min(0.99, d.l3 / (2 * rc)))};
      const double total = th[0] + th[1] + th[2], most = 285 * rad;  // Never round into the palm.
      if (total > most)
        for (double& x : th) x *= most / total;
      // The index rests along the frame and closes on the trigger as it's pulled (`index` 0.12..0.62 when holding).
      // 7v: the other fingers open off the handle as `curl` drops below the default hold (0.8).
      const double k = f == 0 ? std::clamp(0.25 + 1.2 * index, 0.0, 1.0) : std::clamp(curl / 0.8, 0.0, 1.0);
      a1 = th[0] / 2 * k, a2 = (th[0] + th[1] / 2) * k, a3 = (th[0] + th[1] + th[2] / 2) * k;
      spread = 0;
      if (f > 0) sum = Add(sum, Vec3{0.034 - rc, d.y, 0});
    }
    auto dir = [&](double a) { return Vec3{-std::sin(a), std::cos(a), 0}; };
    const Vec3 j0{0.034, d.y, d.z};
    Vec3 j1 = Add(j0, Mul(dir(a1), d.l1)), j2 = Add(j1, Mul(dir(a2), d.l2)), tip = Add(j2, Mul(dir(a3), d.l3));
    j1.z += spread * 0.5, j2.z += spread * 0.8, tip.z += spread;
    const double r = d.r;
    Ball(b, j0, r * 1.05, kGlove);
    Tube(b, j0, j1, r, r * 0.95, kGlove);
    Ball(b, j1, r * 0.95, kGlove);
    Tube(b, j1, j2, r * 0.95, r * 0.88, kGlove);
    Ball(b, j2, r * 0.88, kGlove);
    Tube(b, j2, tip, r * 0.88, r * 0.8, kGlove);
    Ball(b, tip, r * 0.8, kGlove);
    // Knuckle pad on the back of the first segment.
    const Vec3 back{std::cos(a1), std::sin(a1), 0}, mid = Lerp(j0, j1, 0.45);
    Blob(b, Add(mid, Mul(back, r * 0.85)), Mul(back, 0.0035), Mul(dir(a1), d.l1 * 0.28), {0, 0, r * 0.85}, 0.5, kPad, 5, 8);
  }
  if (centre) *centre = Mul(sum, 1.0 / 3);  // The handle's axis: the middle, ring and little fingers' circles.
  // Thumb: from the front of the palm, forward and up when open, over the handle's top-left when closed.
  const double t = thumb;
  const Vec3 base{0.030, -0.014, -0.038};
  const Vec3 d1 = xrmath::Normalize(Lerp(xrmath::Normalize({-0.25, 0.55, -0.80}), xrmath::Normalize({-0.75, 0.40, -0.52}), t));
  const Vec3 d2 = xrmath::Normalize(Lerp(xrmath::Normalize({-0.20, 0.60, -0.78}), xrmath::Normalize({-0.85, 0.05, -0.50}), t));
  const Vec3 d3 = xrmath::Normalize(Lerp(xrmath::Normalize({-0.15, 0.60, -0.80}), xrmath::Normalize({-0.75, -0.45, -0.45}), t));
  Vec3 k1 = Add(base, Mul(d1, 0.034)), k2 = Add(k1, Mul(d2, 0.030)), k3 = Add(k2, Mul(d3, 0.025));
  if (wrapR > 0) {  // 7e: round the handle's other side, under it and up its far side in front of the index.
    const Vec3 c = Mul(sum, 1.0 / 3);
    const double s = std::clamp(t / 0.95, 0.0, 1.0);  // 7v: a thumb set below the hold opens off the handle.
    k1 = Lerp(k1, {c.x + wrapR * 0.7 + 0.012, c.y - wrapR - 0.012, -0.050}, s);
    k2 = Lerp(k2, {c.x - wrapR * 0.3, c.y - wrapR - 0.011, -0.055}, s);
    k3 = Lerp(k3, {c.x - wrapR - 0.010, c.y - 0.004, -0.052}, s);
  }
  Ball(b, base, 0.014, kGlove);
  Tube(b, base, k1, 0.014, 0.0115, kGlove);
  Ball(b, k1, 0.0115, kGlove);
  Tube(b, k1, k2, 0.0115, 0.0105, kGlove);
  Ball(b, k2, 0.0105, kGlove);
  Tube(b, k2, k3, 0.0105, 0.0092, kGlove);
  Ball(b, k3, 0.0092, kGlove);
}

// --- D3D11.
const char kShader[] = R"(
cbuffer CB : register(b0) { row_major float4x4 viewProj; float4 lightDir; float4 eyePos; float4 params; };
struct VSIn { float3 pos : POSITION; float3 nrm : NORMAL; float3 col : COLOR; };
struct PSIn { float4 pos : SV_POSITION; float3 world : TEXCOORD0; float3 nrm : NORMAL; float3 col : COLOR; };
PSIn VS(VSIn i) { PSIn o; o.pos = mul(viewProj, float4(i.pos, 1)); o.world = i.pos; o.nrm = i.nrm; o.col = i.col; return o; }
float4 PS(PSIn i) : SV_TARGET {
  float3 n = normalize(i.nrm), l = normalize(lightDir.xyz), v = normalize(eyePos.xyz - i.world);
  float diff = saturate(dot(n, l));
  float spec = pow(saturate(dot(reflect(-l, n), v)), 18) * 0.10;          // Leather sheen.
  float rim = pow(1 - saturate(dot(n, v)), 3) * 0.035;                       // Edge light, so it reads in the dark.
  float3 c = i.col * (0.45 + 0.9 * diff) * params.x + (spec + rim) * params.x;
  return float4(c, 1);
}
)";

struct CB {
  float viewProj[16];
  float lightDir[4], eyePos[4], params[4];
};

struct State {
  bool failed = false;
  ID3D11Device* dev = nullptr;
  ID3D11VertexShader* vs = nullptr;
  ID3D11PixelShader* ps = nullptr;
  ID3D11InputLayout* il = nullptr;
  ID3D11Buffer* vb = nullptr;
  ID3D11Buffer* cb = nullptr;
  ID3D11RasterizerState* rs = nullptr;
  ID3D11DepthStencilState* ds = nullptr;
  ID3D11BlendState* depthOnly = nullptr;  // 7e: the gun stand-ins write depth, no colour.
  ID3D11Texture2D* depth = nullptr;
  ID3D11DepthStencilView* dsv = nullptr;
  UINT dw = 0, dh = 0, vbVerts = 0;
  std::vector<std::pair<ID3D11Texture2D*, ID3D11RenderTargetView*>> rtvs;
} g;

template <typename T>
void SafeRelease(T*& p) {
  if (p) p->Release(), p = nullptr;
}

bool Init(ID3D11Device* dev) {
  if (g.dev == dev && g.vs) return true;
  if (g.failed) return false;
  Release();
  g.dev = dev;
  using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**,
                                     ID3DBlob**);
  HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
  auto compile = dc ? reinterpret_cast<CompileFn>(GetProcAddress(dc, "D3DCompile")) : nullptr;
  ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
  bool ok = compile && SUCCEEDED(compile(kShader, sizeof(kShader) - 1, "gloves", nullptr, nullptr, "VS", "vs_4_0", 0, 0, &vsb, &err));
  if (err) LOG_W("gloves", "vertex shader: %s", static_cast<const char*>(err->GetBufferPointer())), SafeRelease(err);
  ok = ok && SUCCEEDED(compile(kShader, sizeof(kShader) - 1, "gloves", nullptr, nullptr, "PS", "ps_4_0", 0, 0, &psb, &err));
  if (err) LOG_W("gloves", "pixel shader: %s", static_cast<const char*>(err->GetBufferPointer())), SafeRelease(err);
  const D3D11_INPUT_ELEMENT_DESC layout[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                             {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                             {"COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0}};
  ok = ok && SUCCEEDED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g.vs)) &&
       SUCCEEDED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g.ps)) &&
       SUCCEEDED(dev->CreateInputLayout(layout, 3, vsb->GetBufferPointer(), vsb->GetBufferSize(), &g.il));
  SafeRelease(vsb), SafeRelease(psb);
  D3D11_BUFFER_DESC cbd{sizeof(CB), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
  ok = ok && SUCCEEDED(dev->CreateBuffer(&cbd, nullptr, &g.cb));
  D3D11_RASTERIZER_DESC rd{};
  rd.FillMode = D3D11_FILL_SOLID, rd.CullMode = D3D11_CULL_NONE, rd.DepthClipEnable = TRUE;
  ok = ok && SUCCEEDED(dev->CreateRasterizerState(&rd, &g.rs));
  D3D11_DEPTH_STENCIL_DESC dd{};
  dd.DepthEnable = TRUE, dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL, dd.DepthFunc = D3D11_COMPARISON_LESS;
  ok = ok && SUCCEEDED(dev->CreateDepthStencilState(&dd, &g.ds));
  D3D11_BLEND_DESC bd{};
  bd.RenderTarget[0].RenderTargetWriteMask = 0;
  ok = ok && SUCCEEDED(dev->CreateBlendState(&bd, &g.depthOnly));
  if (!ok) {
    LOG_E("gloves", "glove renderer couldn't start (d3dcompiler_47 %s)", dc ? "found" : "missing");
    Release();
    g.failed = true;
    return false;
  }
  LOG_I("gloves", "glove renderer ready");
  return true;
}

bool EnsureTargets(ID3D11Texture2D* target, DXGI_FORMAT format, UINT w, UINT h, ID3D11RenderTargetView*& rtv) {
  if (g.dw != w || g.dh != h || !g.dsv) {
    SafeRelease(g.dsv), SafeRelease(g.depth);
    D3D11_TEXTURE2D_DESC td{w, h, 1, 1, DXGI_FORMAT_D32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0, 0};
    if (FAILED(g.dev->CreateTexture2D(&td, nullptr, &g.depth)) || FAILED(g.dev->CreateDepthStencilView(g.depth, nullptr, &g.dsv))) return false;
    g.dw = w, g.dh = h;
  }
  rtv = nullptr;
  for (auto& [t, v] : g.rtvs)
    if (t == target) rtv = v;
  if (!rtv) {
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = format, rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(g.dev->CreateRenderTargetView(target, &rd, &rtv))) return false;
    g.rtvs.push_back({target, rtv});
  }
  return true;
}

}  // namespace

void Release() {
  for (auto& [t, v] : g.rtvs) v->Release();
  g.rtvs.clear();
  SafeRelease(g.vs), SafeRelease(g.ps), SafeRelease(g.il), SafeRelease(g.vb), SafeRelease(g.cb), SafeRelease(g.rs), SafeRelease(g.ds), SafeRelease(g.depthOnly);
  SafeRelease(g.dsv), SafeRelease(g.depth);
  g.dw = g.dh = g.vbVerts = 0;
  g.dev = nullptr;
}

bool Draw(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* target, DXGI_FORMAT format, UINT w, UINT h,
          const xrmath::Quat& eyeOrientation, const xrmath::Vec3& eyePosition, double tanH, double tanV, const Hand hands[2],
          const std::vector<mesh::Vertex>* extra, bool reuse) {
  if (!dev || !ctx || !target || !Init(dev)) return false;
  ID3D11RenderTargetView* rtv = nullptr;
  if (!EnsureTargets(target, format, w, h, rtv)) return false;
  auto cfg = mod::Cfg();
  // 7h (performance): what the vertex buffer holds - the last call's hands and models, drawn again for the other eye.
  static UINT lastCount = 0, lastOccluders = 0;
  if (!reuse || !lastCount) {
    const double scale = cfg->GetFloat("body.glove_scale", 1.0);
    const Vec3 offset{cfg->GetFloat("body.glove_offset_x_cm", 0) / 100, cfg->GetFloat("body.glove_offset_y_cm", 0) / 100,
                      cfg->GetFloat("body.glove_offset_z_cm", 0) / 100};
    // Both hands, in LOCAL space. 7e: the gun stand-ins (depth only) go first in the buffer, `occluders` vertices.
    std::vector<Vertex> all, hidden;
    for (int k = 0; k < 2; ++k) {
      const Hand& hd = hands[k];
      if (!hd.valid) continue;
      Builder b, occ;
      const double curl = hd.curl >= 0 ? hd.curl : std::clamp(0.12 + 0.88 * hd.grip, 0.0, 1.0);
      const double index = hd.index >= 0 ? hd.index : std::clamp(0.10 + 0.90 * hd.trigger, 0.0, 1.0);
      const double thumb = hd.thumb >= 0 ? hd.thumb : std::max(curl, index) * 0.9;
      Vec3 centre{0, 0, 0}, shift = offset;
      // 7h (performance: ~0.9 ms a hand, 11.7k vertices): each hand's shape is kept and only built again when its
      // finger poses change (in 1/64 steps), which while holding a gun is only as the trigger moves.
      struct Shape {
        long key[4] = {-1, -1, -1, -1};
        std::vector<Vertex> v;
        Vec3 centre{0, 0, 0};
      };
      static Shape shapes[2];
      const long key[4] = {std::lround(curl * 64), std::lround(index * 64), std::lround(thumb * 64), std::lround(hd.wrapRadius * 1e4)};
      Shape& sh = shapes[k];
      if (!std::equal(key, key + 4, sh.key)) {
        Builder fresh;
        BuildHand(fresh, curl, index, thumb, hd.wrapRadius, &sh.centre);
        sh.v = std::move(fresh.v);
        std::copy(key, key + 4, sh.key);
      }
      b.v = sh.v, centre = sh.centre;
      if (hd.wrapRadius > 0) {
        // Gripping: the handle's axis onto the grip pose's Z axis (where the gun's grip is), nudged by
        // body.glove_grip_*_cm; the handle itself as a depth-only stand-in, so the fingers behind it are hidden.
        shift = {cfg->GetFloat("body.glove_grip_x_cm", 0) / 100 - centre.x, cfg->GetFloat("body.glove_grip_y_cm", 0) / 100 - centre.y,
                 cfg->GetFloat("body.glove_grip_z_cm", 0) / 100};
        if (cfg->GetBool("body.glove_grip_hide", true))
          Tube(occ, {centre.x, centre.y, -0.07}, {centre.x, centre.y, 0.06}, hd.wrapRadius * 0.97, hd.wrapRadius * 0.97, kGlove, 16);
      }
      const double mirror = k == 0 ? -1.0 : 1.0;  // 0 = left.
      auto place = [&](std::vector<Vertex>& from, std::vector<Vertex>& to) {
        for (Vertex& vx : from) {
          Vec3 p{(vx.p[0] + shift.x) * mirror * scale, (vx.p[1] + shift.y) * scale, (vx.p[2] + shift.z) * scale};
          Vec3 n{vx.n[0] * mirror, vx.n[1], vx.n[2]};
          p = Add(xrmath::Rotate(hd.orientation, p), hd.position);
          n = xrmath::Rotate(hd.orientation, n);
          vx.p[0] = float(p.x), vx.p[1] = float(p.y), vx.p[2] = float(p.z);
          vx.n[0] = float(n.x), vx.n[1] = float(n.y), vx.n[2] = float(n.z);
          to.push_back(vx);
        }
      };
      place(b.v, all);
      place(occ.v, hidden);
    }
    const UINT occluders = static_cast<UINT>(hidden.size());
    all.insert(all.begin(), hidden.begin(), hidden.end());
    if (extra) all.insert(all.end(), extra->begin(), extra->end());
    lastCount = 0;
    if (all.empty()) return true;
    if (g.vbVerts < all.size()) {
      SafeRelease(g.vb);
      g.vbVerts = static_cast<UINT>(all.size() + 4096);
      D3D11_BUFFER_DESC bd{g.vbVerts * static_cast<UINT>(sizeof(Vertex)), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
      if (FAILED(dev->CreateBuffer(&bd, nullptr, &g.vb))) return g.vbVerts = 0, false;
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(g.vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
    memcpy(m.pData, all.data(), all.size() * sizeof(Vertex));
    ctx->Unmap(g.vb, 0);
    lastCount = static_cast<UINT>(all.size()), lastOccluders = occluders;
  }
  const UINT count = lastCount, occluders = lastOccluders;
  // View (inverse eye pose) then projection (right-handed, looking -Z, depth 0..1), as one matrix for column vectors.
  const xrmath::Quat inv = xrmath::Conjugate(eyeOrientation);
  const Vec3 ex = xrmath::Rotate(inv, {1, 0, 0}), ey = xrmath::Rotate(inv, {0, 1, 0}), ez = xrmath::Rotate(inv, {0, 0, 1});
  const Vec3 t = Mul(xrmath::Rotate(inv, eyePosition), -1.0);
  const double view[4][4] = {{ex.x, ey.x, ez.x, t.x}, {ex.y, ey.y, ez.y, t.y}, {ex.z, ey.z, ez.z, t.z}, {0, 0, 0, 1}};
  const double n = 0.02, f = 20.0;
  const double proj[4][4] = {{1 / tanH, 0, 0, 0}, {0, 1 / tanV, 0, 0}, {0, 0, f / (n - f), n * f / (n - f)}, {0, 0, -1, 0}};
  CB cb{};
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) {
      double s = 0;
      for (int k = 0; k < 4; ++k) s += proj[r][k] * view[k][c];
      cb.viewProj[r * 4 + c] = static_cast<float>(s);
    }
  const Vec3 light = xrmath::Normalize({0.3, 1.0, 0.4});
  cb.lightDir[0] = float(light.x), cb.lightDir[1] = float(light.y), cb.lightDir[2] = float(light.z);
  cb.eyePos[0] = float(eyePosition.x), cb.eyePos[1] = float(eyePosition.y), cb.eyePos[2] = float(eyePosition.z);
  cb.params[0] = static_cast<float>(cfg->GetFloat("body.glove_brightness", 1.0));
  D3D11_MAPPED_SUBRESOURCE m{};
  if (FAILED(ctx->Map(g.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
  memcpy(m.pData, &cb, sizeof cb);
  ctx->Unmap(g.cb, 0);

  ctx->ClearDepthStencilView(g.dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
  ctx->OMSetRenderTargets(1, &rtv, g.dsv);
  ctx->OMSetDepthStencilState(g.ds, 0);
  ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
  const D3D11_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
  ctx->RSSetViewports(1, &vp);
  ctx->RSSetState(g.rs);
  const UINT stride = sizeof(Vertex), zero = 0;
  ctx->IASetVertexBuffers(0, 1, &g.vb, &stride, &zero);
  ctx->IASetInputLayout(g.il);
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx->VSSetShader(g.vs, nullptr, 0);
  ctx->VSSetConstantBuffers(0, 1, &g.cb);
  ctx->PSSetShader(g.ps, nullptr, 0);
  ctx->PSSetConstantBuffers(0, 1, &g.cb);
  if (occluders) {  // 7e: the gun's grip, depth only: fingers behind it stay hidden and the game's gun shows there.
    ctx->OMSetBlendState(g.depthOnly, nullptr, 0xFFFFFFFF);
    ctx->Draw(occluders, 0);
    ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
  }
  ctx->Draw(count - occluders, occluders);
  ID3D11RenderTargetView* none = nullptr;
  ctx->OMSetRenderTargets(1, &none, nullptr);
  return true;
}

}  // namespace scctvr::gloves
