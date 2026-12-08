#include "render/fxaa.h"

#include <windows.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

#include "core/mod.h"
#include "diagnostics/log.h"

namespace scctvr::fxaa {
namespace {

// The classic FXAA: the brightness of the pixel and its four diagonal neighbours gives the edge's direction; two and
// four samples along it are averaged (the four only if they stay within the neighbours' range); flat areas are left
// alone. The eye image holds the game's 8-bit (sRGB-encoded) values; a sRGB target view encodes again, so the result
// is decoded first (as render/copy16 does).
const char kShader[] = R"(
Texture2D src : register(t0);
SamplerState smp : register(s0);
// 9b (user: "Could you add more settings for the anti-aliasing?"): its strength (how faint an edge it treats and how much
// of the smoothed colour it keeps) and a sharpening pass (contrast-adaptive: each pixel pushed away from its four
// neighbours' average, more where the area is flat, kept within their range so edges don't ring) - either can run alone.
cbuffer C : register(b0) { float2 rcp; float decode; float fxaaOn; float edge; float edgeMin; float keep; float sharpen; };
float4 VS(uint id : SV_VertexID) : SV_POSITION {
  float2 uv = float2((id << 1) & 2, id & 2);
  return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float Luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
float3 S(float2 uv) { return src.SampleLevel(smp, uv, 0).rgb; }
float4 PS(float4 pos : SV_POSITION) : SV_TARGET {
  float2 uv = pos.xy * rcp;
  float3 rgbM = S(uv);
  float3 c = rgbM;
  if (fxaaOn > 0.5) {
    float lM = Luma(rgbM), lNW = Luma(S(uv + float2(-1, -1) * rcp)), lNE = Luma(S(uv + float2(1, -1) * rcp));
    float lSW = Luma(S(uv + float2(-1, 1) * rcp)), lSE = Luma(S(uv + float2(1, 1) * rcp));
    float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE))), lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));
    if (lMax - lMin >= max(edgeMin, lMax * edge)) {
      float2 dir = float2(-((lNW + lNE) - (lSW + lSE)), (lNW + lSW) - (lNE + lSE));
      float reduce = max((lNW + lNE + lSW + lSE) * (0.25 / 8.0), 1.0 / 128.0);
      float rcpMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);
      dir = clamp(dir * rcpMin, -8.0, 8.0) * rcp;
      float3 a = 0.5 * (S(uv + dir * (1.0 / 3.0 - 0.5)) + S(uv + dir * (2.0 / 3.0 - 0.5)));
      float3 b = a * 0.5 + 0.25 * (S(uv - dir * 0.5) + S(uv + dir * 0.5));
      float lB = Luma(b);
      c = lerp(rgbM, (lB < lMin || lB > lMax) ? a : b, keep);
    }
  }
  if (sharpen > 0.001) {
    float3 n = S(uv + float2(0, -1) * rcp), s = S(uv + float2(0, 1) * rcp), e = S(uv + float2(1, 0) * rcp), w = S(uv + float2(-1, 0) * rcp);
    float3 mn = min(c, min(min(n, s), min(e, w))), mx = max(c, max(max(n, s), max(e, w)));
    float3 amp = saturate(min(mn, 1.0 - mx) / max(mx, 1e-4));  // Less where the contrast is already high.
    c = clamp(c + (c - 0.25 * (n + s + e + w)) * sharpen * sqrt(amp) * 2.0, mn, mx);
  }
  if (decode > 0.5) c = c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
  return float4(c, 1);
}
)";

struct State {
  ID3D11Device* dev = nullptr;
  bool failed = false;
  ID3D11VertexShader* vs = nullptr;
  ID3D11PixelShader* ps = nullptr;
  ID3D11RasterizerState* rs = nullptr;
  ID3D11SamplerState* smp = nullptr;
  ID3D11Buffer* cb = nullptr;
  float cbNow[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
  std::vector<std::pair<ID3D11Texture2D*, ID3D11ShaderResourceView*>> srvs;  // The two eye images.
  std::vector<std::pair<ID3D11Texture2D*, ID3D11RenderTargetView*>> rtvs;    // The swapchain images.
} g;

template <typename T>
void SafeRelease(T*& p) {
  if (p) p->Release(), p = nullptr;
}

bool Init(ID3D11Device* dev) {
  if (g.dev != dev) Release(), g.dev = dev;
  if (g.vs) return true;
  if (g.failed) return false;
  using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**,
                                     ID3DBlob**);
  HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
  auto compile = dc ? reinterpret_cast<CompileFn>(GetProcAddress(dc, "D3DCompile")) : nullptr;
  ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
  bool ok = compile && SUCCEEDED(compile(kShader, sizeof(kShader) - 1, "fxaa", nullptr, nullptr, "VS", "vs_4_0", 0, 0, &vsb, &err));
  if (err) LOG_W("fxaa", "vertex shader: %s", static_cast<const char*>(err->GetBufferPointer())), SafeRelease(err);
  ok = ok && SUCCEEDED(compile(kShader, sizeof(kShader) - 1, "fxaa", nullptr, nullptr, "PS", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psb, &err));
  if (err) LOG_W("fxaa", "pixel shader: %s", static_cast<const char*>(err->GetBufferPointer())), SafeRelease(err);
  ok = ok && SUCCEEDED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g.vs)) &&
       SUCCEEDED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g.ps));
  SafeRelease(vsb), SafeRelease(psb);
  D3D11_RASTERIZER_DESC rd{};
  rd.FillMode = D3D11_FILL_SOLID, rd.CullMode = D3D11_CULL_NONE, rd.DepthClipEnable = TRUE;
  D3D11_SAMPLER_DESC sd{};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR, sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP, sd.MaxLOD = D3D11_FLOAT32_MAX;
  D3D11_BUFFER_DESC bd{32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  ok = ok && SUCCEEDED(dev->CreateRasterizerState(&rd, &g.rs)) && SUCCEEDED(dev->CreateSamplerState(&sd, &g.smp)) &&
       SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &g.cb));
  if (!ok) {
    LOG_E("fxaa", "FXAA couldn't start (d3dcompiler_47 %s): eye images copied plainly", dc ? "found" : "missing");
    SafeRelease(g.vs), SafeRelease(g.ps), SafeRelease(g.rs), SafeRelease(g.smp), SafeRelease(g.cb);
    g.failed = true;
    return false;
  }
  LOG_I("fxaa", "FXAA ready");
  return true;
}

bool IsSrgb(DXGI_FORMAT f) { return f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; }

}  // namespace

Params Settings() {  // Read again only when the settings change (it's asked twice a frame).
  static unsigned gen = ~0u;
  static Params p;
  if (gen != mod::CfgGeneration()) {
    gen = mod::CfgGeneration();
    auto cfg = mod::Cfg();
    p.fxaa = cfg->GetBool("vr.fxaa", false);
    // Strength 1 low .. 4 ultra: the edge it needs (of the brightness there) and how much of the blend it keeps.
    static const float kEdge[4] = {0.25f, 0.166f, 0.125f, 0.063f}, kMin[4] = {0.0833f, 0.0625f, 0.0312f, 0.0156f}, kKeep[4] = {0.5f, 0.75f, 1.f, 1.f};
    const int s = std::clamp(static_cast<int>(cfg->GetFloat("vr.fxaa_strength", 3) + 0.5), 1, 4) - 1;
    p.edge = kEdge[s], p.edgeMin = kMin[s], p.keep = kKeep[s];
    p.sharpen = static_cast<float>(std::clamp(cfg->GetFloat("vr.sharpen", 0), 0.0, 1.0));
  }
  return p;
}

bool Apply(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* src, ID3D11Texture2D* dst, DXGI_FORMAT format, UINT w, UINT h,
           const Params& prm) {
  if (!dev || !ctx || !src || !dst || !w || !h || !Init(dev)) return false;
  ID3D11ShaderResourceView* srv = nullptr;
  for (auto& [t, v] : g.srvs)
    if (t == src) srv = v;
  if (!srv) {
    if (FAILED(dev->CreateShaderResourceView(src, nullptr, &srv))) {
      static bool warned = false;
      if (!warned) warned = true, LOG_W("fxaa", "the eye image can't be read by a shader: FXAA off (plain copies)");
      g.failed = true;
      return false;
    }
    g.srvs.push_back({src, srv});
  }
  ID3D11RenderTargetView* rtv = nullptr;
  for (auto& [t, v] : g.rtvs)
    if (t == dst) rtv = v;
  if (!rtv) {
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = format, rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(dev->CreateRenderTargetView(dst, &rd, &rtv))) return false;
    g.rtvs.push_back({dst, rtv});
  }
  const float cb[8] = {1.f / w, 1.f / h, IsSrgb(format) ? 1.f : 0.f, prm.fxaa ? 1.f : 0.f, prm.edge, prm.edgeMin, prm.keep, prm.sharpen};
  if (memcmp(cb, g.cbNow, sizeof cb)) ctx->UpdateSubresource(g.cb, 0, nullptr, cb, 0, 0), memcpy(g.cbNow, cb, sizeof cb);
  ctx->OMSetRenderTargets(1, &rtv, nullptr);
  ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
  ctx->OMSetDepthStencilState(nullptr, 0);
  const D3D11_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
  ctx->RSSetViewports(1, &vp);
  ctx->RSSetState(g.rs);
  ctx->IASetInputLayout(nullptr);
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx->VSSetShader(g.vs, nullptr, 0);
  ctx->PSSetShader(g.ps, nullptr, 0);
  ctx->PSSetShaderResources(0, 1, &srv);
  ctx->PSSetSamplers(0, 1, &g.smp);
  ctx->PSSetConstantBuffers(0, 1, &g.cb);
  ctx->Draw(3, 0);
  ID3D11ShaderResourceView* noSrv = nullptr;
  ID3D11RenderTargetView* noRtv = nullptr;
  ctx->PSSetShaderResources(0, 1, &noSrv);
  ctx->OMSetRenderTargets(1, &noRtv, nullptr);
  return true;
}

void Release() {
  for (auto& [t, v] : g.srvs) v->Release();
  for (auto& [t, v] : g.rtvs) v->Release();
  g.srvs.clear(), g.rtvs.clear();
  SafeRelease(g.vs), SafeRelease(g.ps), SafeRelease(g.rs), SafeRelease(g.smp), SafeRelease(g.cb);
  for (float& f : g.cbNow) f = -1;
  g.dev = nullptr, g.failed = false;
}

}  // namespace scctvr::fxaa
