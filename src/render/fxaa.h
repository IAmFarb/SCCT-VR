#pragma once
#include <d3d11.h>

// 9b (user: "in the VR settings see if it's possible for you to add any kind of additional anti-aliasing"): the game's
// own anti-aliasing doesn't reach its eye images here, so an FXAA pass (fast approximate anti-aliasing: each pixel's
// edge found from its neighbours' brightness and blended along it) is drawn as the eye image goes into the headset's
// swapchain image, instead of the plain copy. vr.fxaa turns it on; it costs a fraction of a millisecond per eye.
namespace scctvr::fxaa {

// 9b (user: "Could you add more settings for the anti-aliasing?"): what the pass does - FXAA (on or not, how faint an
// edge it treats: `edge` of the local brightness and at least `edgeMin`, and how much of the smoothed colour it keeps)
// and sharpening (0 none .. 1 strong). Settings() reads them (vr.fxaa, vr.fxaa_strength, vr.sharpen).
struct Params {
  bool fxaa = false;
  float edge = 0.125f, edgeMin = 0.0312f, keep = 1.f, sharpen = 0.f;
  bool Any() const { return fxaa || sharpen > 0.001f; }
};
Params Settings();

// `src` (the eye image, w x h, shared from the game's device) drawn smoothed and/or sharpened into `dst` (a w x h
// swapchain image of `format`). False if it couldn't (the caller copies as before).
bool Apply(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* src, ID3D11Texture2D* dst, DXGI_FORMAT format, UINT w, UINT h,
           const Params& p);
void Release();

}  // namespace scctvr::fxaa
