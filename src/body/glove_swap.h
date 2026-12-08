#pragma once
#include <d3d9.h>

#include <cstdint>

#include "interact/model_capture.h"

// 9b (user: "Any level that loads different hands I want these hands on it"): Sam's gloves differ from outfit to outfit,
// so the same finger settings look different level to level. Here one outfit's gloves are saved (SCCTVR\hands_reference.bin:
// each glove's vertices as the game keeps them, which part of his hand each of their bones is, the triangles, and the
// textures they're drawn with) and, on a level whose gloves are different, drawn in place of that level's: with that
// level's own shader, lights and bones (each saved bone matched to the same part of his hand there), so the hand
// editor's settings and the pinning to the controllers apply as before. body.glove_swap turns it off.
namespace scctvr::gloveswap {

using DIP_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);

// Any thread.
void RequestSave();   // The gloves drawn next (in play, his hands shown) are saved as the ones for every level.
bool SavePending();
bool HaveSaved();
void Forget();        // The saved gloves deleted: each level's own again.

// Render thread, at each of his skinned draws in a view pass (palette already edited and set).
bool WantsDraw(unsigned chunkKey, int pass);  // This draw's vertices are needed (TakeDraw): saving, or a draw not looked at.
void TakeDraw(IDirect3DDevice9* dev, unsigned chunkKey, int pass, const modelcap::RawDraw& d);
bool Draw(IDirect3DDevice9* dev, unsigned chunkKey, int pass, DIP_t dip);  // True: the saved gloves were drawn instead.
void OnDeviceLost();  // Its GPU copies let go (a reset, a new level's device).

}  // namespace scctvr::gloveswap
