// Probe: can a D3D9 device made the game's way (CreateDevice, managed textures) on a 9Ex factory share a render
// target with D3D11? If so the eye images can stay on the GPU (no read back + upload each eye).
#include <windows.h>
#include <d3d9.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdio>

#pragma comment(lib, "d3d9.lib")
#pragma comment(lib, "d3d11.lib")

int main() {
  HWND wnd = CreateWindowA("STATIC", "probe", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, nullptr, nullptr);
  IDirect3D9Ex* d3d = nullptr;
  if (FAILED(Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d))) return printf("Direct3DCreate9Ex failed\n"), 1;
  D3DPRESENT_PARAMETERS pp{};
  pp.Windowed = TRUE, pp.SwapEffect = D3DSWAPEFFECT_DISCARD, pp.BackBufferFormat = D3DFMT_X8R8G8B8, pp.hDeviceWindow = wnd;
  pp.BackBufferWidth = 256, pp.BackBufferHeight = 128, pp.EnableAutoDepthStencil = TRUE, pp.AutoDepthStencilFormat = D3DFMT_D24S8;
  IDirect3DDevice9* dev = nullptr;
  HRESULT hr = d3d->CreateDevice(0, D3DDEVTYPE_HAL, wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
  printf("CreateDevice (on the 9Ex factory) -> 0x%08lX\n", hr);
  if (FAILED(hr)) return 1;
  IDirect3DTexture9* managed = nullptr;
  hr = dev->CreateTexture(64, 64, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &managed, nullptr);
  printf("managed texture -> 0x%08lX\n", hr);
  if (managed) {
    D3DLOCKED_RECT lr;
    printf("  lock -> 0x%08lX\n", managed->LockRect(0, &lr, nullptr, 0));
    managed->UnlockRect(0);
  }
  IDirect3DVertexBuffer9* vb = nullptr;
  printf("managed vertex buffer -> 0x%08lX\n", dev->CreateVertexBuffer(1024, 0, 0, D3DPOOL_MANAGED, &vb, nullptr));
  HANDLE shared = nullptr;
  IDirect3DTexture9* tex = nullptr;
  hr = dev->CreateTexture(256, 128, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, &shared);
  printf("shared render target texture -> 0x%08lX handle %p\n", hr, shared);
  if (FAILED(hr)) return 1;
  // Fill it from the back buffer with a known colour, then read it through D3D11.
  IDirect3DSurface9* bb = nullptr, *surf = nullptr;
  dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
  tex->GetSurfaceLevel(0, &surf);
  dev->ColorFill(bb, nullptr, D3DCOLOR_XRGB(10, 200, 30));
  printf("StretchRect -> 0x%08lX\n", dev->StretchRect(bb, nullptr, surf, nullptr, D3DTEXF_LINEAR));
  IDirect3DQuery9* q = nullptr;
  dev->CreateQuery(D3DQUERYTYPE_EVENT, &q);
  q->Issue(D3DISSUE_END);
  while (q->GetData(nullptr, 0, D3DGETDATA_FLUSH) == S_FALSE) {}
  ID3D11Device* d11 = nullptr;
  ID3D11DeviceContext* ctx = nullptr;
  hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d11, nullptr, &ctx);
  if (FAILED(hr)) return printf("D3D11CreateDevice failed\n"), 1;
  ID3D11Texture2D* t11 = nullptr;
  hr = d11->OpenSharedResource(shared, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t11));
  printf("D3D11 OpenSharedResource -> 0x%08lX\n", hr);
  if (FAILED(hr)) return 1;
  D3D11_TEXTURE2D_DESC d;
  t11->GetDesc(&d);
  printf("  %ux%u format %d\n", d.Width, d.Height, d.Format);
  d.Usage = D3D11_USAGE_STAGING, d.BindFlags = 0, d.CPUAccessFlags = D3D11_CPU_ACCESS_READ, d.MiscFlags = 0;
  ID3D11Texture2D* st = nullptr;
  d11->CreateTexture2D(&d, nullptr, &st);
  ctx->CopyResource(st, t11);
  D3D11_MAPPED_SUBRESOURCE m;
  ctx->Map(st, 0, D3D11_MAP_READ, 0, &m);
  const unsigned char* p = static_cast<const unsigned char*>(m.pData);
  printf("  pixel B%u G%u R%u A%u (want B30 G200 R10)\n", p[0], p[1], p[2], p[3]);
  ctx->Unmap(st, 0);
  // The swapchain's format: copy into a B8G8R8A8_UNORM_SRGB texture.
  d.Usage = D3D11_USAGE_DEFAULT, d.BindFlags = D3D11_BIND_RENDER_TARGET, d.CPUAccessFlags = 0, d.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
  ID3D11Texture2D* srgb = nullptr;
  printf("sRGB target -> 0x%08lX\n", d11->CreateTexture2D(&d, nullptr, &srgb));
  ctx->CopyResource(srgb, t11);
  ctx->CopyResource(st, srgb);
  ctx->Map(st, 0, D3D11_MAP_READ, 0, &m);
  p = static_cast<const unsigned char*>(m.pData);
  printf("  after copy to sRGB: B%u G%u R%u\n", p[0], p[1], p[2]);
  ctx->Unmap(st, 0);
  printf("OK\n");
  return 0;
}
