#pragma once
#include <d3d9.h>

// 8k: the game's device made on a Direct3D 9Ex factory (vr.gpu_eye_copy), so the eye images can be shared with the
// headset's D3D11 device on the GPU instead of read back and uploaded (~5 ms a frame). 9Ex refuses D3DPOOL_MANAGED,
// which the game (UE2) uses for its textures and static buffers, so this stands in for it: each managed texture is made
// in D3DPOOL_DEFAULT with a D3DPOOL_SYSTEMMEM twin (held by the texture itself, as private data); the game's
// LockRect/LockBox go to the twin, and a texture written to is pushed to the GPU (UpdateTexture) when next bound. Managed vertex and index
// buffers are simply made in DEFAULT (lockable there).
namespace scctvr::render::managed {

void SetActive(bool on);  // The device about to be made is a 9Ex one.
bool Active();

// Called before the game binds a texture (SetTexture): one written since its last upload goes to the GPU now.
void BeforeBind(IDirect3DBaseTexture9* tex);

using CreateTexture_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*);
using CreateVolume_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DVolumeTexture9**,
                                                   HANDLE*);
using CreateCube_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DCubeTexture9**, HANDLE*);

// A managed texture made the 9Ex way (call only with pool == D3DPOOL_MANAGED and Active()).
HRESULT CreateTexture(CreateTexture_t orig, IDirect3DDevice9* dev, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt,
                      IDirect3DTexture9** out);
HRESULT CreateVolume(CreateVolume_t orig, IDirect3DDevice9* dev, UINT w, UINT h, UINT d, UINT levels, DWORD usage, D3DFORMAT fmt,
                     IDirect3DVolumeTexture9** out);
HRESULT CreateCube(CreateCube_t orig, IDirect3DDevice9* dev, UINT edge, UINT levels, DWORD usage, D3DFORMAT fmt, IDirect3DCubeTexture9** out);

// 8k: managed vertex/index buffers made in DEFAULT keep a CPU copy of what the game wrote (MarkBuffer at creation,
// NoteBufferWrite at each Unlock), read by the model capture (ReadBuffer); false if the buffer isn't one of these.
void MarkBuffer(IDirect3DResource9* buf, UINT size);
void NoteBufferWrite(IDirect3DResource9* buf, UINT offset, const void* data, UINT size);
bool ReadBuffer(IDirect3DResource9* buf, UINT offset, UINT size, void* out);
// 9b: a stood-in texture's SYSTEMMEM twin (readable), AddRef'd; null if it isn't one.
IDirect3DTexture9* TwinTexture(IDirect3DTexture9* tex);

// Every 10 s while active: how many managed resources were stood in for, and any failures.
void LogStats();

}  // namespace scctvr::render::managed
