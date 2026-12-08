#pragma once
#include <d3d11.h>

// 7h (performance, user: "We gotta hit at least 60 fps here"): the eye image read back from the game at 16 bits a
// pixel (R5G6B5, half the bytes over the bus both ways) is uploaded as a B5G6R5 texture and drawn into the headset's
// 32-bit sRGB swapchain image by a full-screen pass. The game's 8-bit values are passed through as they are (the
// swapchain view is sRGB, so the shader undoes its encoding).
namespace scctvr::copy16 {

// True if this device can sample B5G6R5 textures (checked once per device).
bool Supported(ID3D11Device* dev);
// `bits` (w x h R5G6B5, rows `pitch` bytes apart) into `target` (a w x h swapchain image of `format`).
bool Upload(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* target, DXGI_FORMAT format, UINT w, UINT h, const void* bits,
            UINT pitch);
void Release();

}  // namespace scctvr::copy16
