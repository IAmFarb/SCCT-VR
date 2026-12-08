#include "render/copy16.h"

#include <windows.h>
#include <d3dcompiler.h>

#include <utility>
#include <vector>

#include "diagnostics/log.h"

namespace scctvr::copy16 {
namespace {

// One triangle over the whole target (from the vertex id); each pixel takes its texel. The swapchain view is sRGB, so
// the value is decoded first: written back it encodes to exactly what the game drew.
const char kShader[] = R"(
Texture2D src : register(t0);
float4 VS(uint id : SV_VertexID) : SV_POSITION {
  float2 uv = float2((id << 1) & 2, id & 2);
  return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 PS(float4 pos : SV_POSITION) : SV_TARGET {
  float3 c = src.Load(int3(pos.xy, 0)).rgb;
  float3 lin = c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
  return float4(lin, 1);
}
)";

struct State {
  ID3D11Device* dev = nullptr;
  bool failed = false, checked = false, supported = false;
  ID3D11VertexShader* vs = nullptr;
  ID3D11PixelShader* ps = nullptr;
  ID3D11RasterizerState* rs = nullptr;
  ID3D11Texture2D* tex = nullptr;
  ID3D11ShaderResourceView* srv = nullptr;
  UINT tw = 0, th = 0;
  std::vector<std::pair<ID3D11Texture2D*, ID3D11RenderTargetView*>> rtvs;
} g;

template <typename T>
void SafeRelease(T*& p) {
  if (p) p->Release(), p = nullptr;
}

bool Init(ID3D11Device* dev) {  // After Supported(dev), which starts over on a new device.
  if (g.vs) return true;
  if (g.failed) return false;
  using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**,
                                     ID3DBlob**);
  HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
  auto compile = dc ? reinterpret_cast<CompileFn>(GetProcAddress(dc, "D3DCompile")) : nullptr;
  ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
  bool ok = compile && SUCCEEDED(compile(kShader, sizeof(kShader) - 1, "copy16", nullptr, nullptr, "VS", "vs_4_0", 0, 0, &vsb, &err));
  if (err) LOG_W("copy16", "vertex shader: %s", static_cast<const char*>(err->GetBufferPointer())), SafeRelease(err);
  ok = ok && SUCCEEDED(compile(kShader, sizeof(kShader) - 1, "copy16", nullptr, nullptr, "PS", "ps_4_0", 0, 0, &psb, &err));
  if (err) LOG_W("copy16", "pixel shader: %s", static_cast<const char*>(err->GetBufferPointer())), SafeRelease(err);
  ok = ok && SUCCEEDED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g.vs)) &&
       SUCCEEDED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g.ps));
  SafeRelease(vsb), SafeRelease(psb);
  D3D11_RASTERIZER_DESC rd{};
  rd.FillMode = D3D11_FILL_SOLID, rd.CullMode = D3D11_CULL_NONE, rd.DepthClipEnable = TRUE;
  ok = ok && SUCCEEDED(dev->CreateRasterizerState(&rd, &g.rs));
  if (!ok) {
    LOG_E("copy16", "16-bit eye copy couldn't start (d3dcompiler_47 %s)", dc ? "found" : "missing");
    SafeRelease(g.vs), SafeRelease(g.ps), SafeRelease(g.rs);
    g.failed = true;
    return false;
  }
  LOG_I("copy16", "16-bit eye copy ready");
  return true;
}

}  // namespace

bool Supported(ID3D11Device* dev) {
  if (g.dev != dev) Release(), g.dev = dev;
  if (!g.checked) {
    g.checked = true;
    UINT s = 0;
    g.supported = dev && SUCCEEDED(dev->CheckFormatSupport(DXGI_FORMAT_B5G6R5_UNORM, &s)) && (s & D3D11_FORMAT_SUPPORT_TEXTURE2D) &&
                  (s & D3D11_FORMAT_SUPPORT_SHADER_LOAD);
    LOG_I("copy16", "B5G6R5 textures %s", g.supported ? "supported" : "NOT supported (32-bit eye copies)");
  }
  return g.supported;
}

bool Upload(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* target, DXGI_FORMAT format, UINT w, UINT h, const void* bits,
            UINT pitch) {
  if (!dev || !ctx || !target || !Supported(dev) || !Init(dev)) return false;
  if (g.tw != w || g.th != h || !g.srv) {
    SafeRelease(g.srv), SafeRelease(g.tex);
    D3D11_TEXTURE2D_DESC td{w, h, 1, 1, DXGI_FORMAT_B5G6R5_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &g.tex)) || FAILED(dev->CreateShaderResourceView(g.tex, nullptr, &g.srv))) {
      SafeRelease(g.srv), SafeRelease(g.tex);
      return false;
    }
    g.tw = w, g.th = h;
  }
  ID3D11RenderTargetView* rtv = nullptr;
  for (auto& [t, v] : g.rtvs)
    if (t == target) rtv = v;
  if (!rtv) {
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = format, rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(dev->CreateRenderTargetView(target, &rd, &rtv))) return false;
    g.rtvs.push_back({target, rtv});
  }
  ctx->UpdateSubresource(g.tex, 0, nullptr, bits, pitch, 0);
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
  ctx->PSSetShaderResources(0, 1, &g.srv);
  ctx->Draw(3, 0);
  ID3D11ShaderResourceView* noSrv = nullptr;
  ID3D11RenderTargetView* noRtv = nullptr;
  ctx->PSSetShaderResources(0, 1, &noSrv);
  ctx->OMSetRenderTargets(1, &noRtv, nullptr);
  return true;
}

void Release() {
  for (auto& [t, v] : g.rtvs) v->Release();
  g.rtvs.clear();
  SafeRelease(g.vs), SafeRelease(g.ps), SafeRelease(g.rs), SafeRelease(g.srv), SafeRelease(g.tex);
  g.tw = g.th = 0;
  g.dev = nullptr;
  g.failed = g.checked = g.supported = false;
}

}  // namespace scctvr::copy16
