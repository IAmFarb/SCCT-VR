#include "render/managed_pool.h"

#include <windows.h>

#include <atomic>
#include <mutex>
#include <unordered_set>
#include <vector>

#include "diagnostics/log.h"

namespace scctvr::render::managed {
namespace {

bool g_active = false;
// The SYSTEMMEM twin of a stood-in texture, kept as the texture's private data (D3DSPD_IUNKNOWN: the texture holds a
// reference and drops it when it goes, so the twin lives exactly as long).
const GUID kTwin = {0x5c3a9e17, 0x2b64, 0x4f0d, {0x8e, 0x41, 0x7d, 0x92, 0x0a, 0x6b, 0x13, 0xc8}};

std::atomic<unsigned> g_textures{0}, g_cubes{0}, g_volumes{0}, g_failed{0}, g_uploads{0};

template <class T>
T* TwinOf(IDirect3DResource9* r) {
  IUnknown* u = nullptr;
  DWORD size = sizeof(u);
  if (FAILED(r->GetPrivateData(kTwin, &u, &size)) || !u) return nullptr;
  return static_cast<T*>(u);  // AddRef'd by GetPrivateData: the caller releases.
}

// Textures written since their last upload: pushed to the GPU when next bound (a mip chain is written level by level;
// one UpdateTexture then carries them all). Only a texture being bound is touched, so a stale entry is harmless.
std::unordered_set<void*> g_dirty;
std::atomic<size_t> g_dirtyCount{0};  // Read without the lock: most binds find nothing to push.
std::mutex g_dirtyMutex;
void MarkDirty(void* tex) {
  std::lock_guard lock(g_dirtyMutex);
  if (g_dirty.insert(tex).second) ++g_dirtyCount;
}

void Push(IDirect3DBaseTexture9* twin, IDirect3DBaseTexture9* tex) {
  IDirect3DDevice9* dev = nullptr;
  if (FAILED(tex->GetDevice(&dev)) || !dev) return;
  if (FAILED(dev->UpdateTexture(twin, tex))) ++g_failed;
  else ++g_uploads;
  dev->Release();
}

constexpr int kSlotLock = 19, kSlotUnlock = 20;  // LockRect/UnlockRect (cube: with the face), LockBox/UnlockBox.
constexpr DWORD kTwinFlags = ~DWORD(D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE);  // Not allowed on a SYSTEMMEM texture.

// Each kind of texture: its vtables as seen (one per class), with their own originals.
template <class Lock, class Unlock>
struct Tables {
  struct Entry {
    void** vt = nullptr;
    Lock lock = nullptr;
    Unlock unlock = nullptr;
  } e[4];
  int n = 0;
  const Entry* Of(void* obj) const {
    void** vt = *reinterpret_cast<void***>(obj);
    for (int i = 0; i < n; ++i)
      if (e[i].vt == vt) return &e[i];
    return nullptr;
  }
  void Hook(void* obj, Lock lockHook, Unlock unlockHook) {
    void** vt = *reinterpret_cast<void***>(obj);
    if (Of(obj) || n >= 4 || vt[kSlotLock] == reinterpret_cast<void*>(lockHook)) return;
    Entry& t = e[n++];
    t.vt = vt, t.lock = reinterpret_cast<Lock>(vt[kSlotLock]), t.unlock = reinterpret_cast<Unlock>(vt[kSlotUnlock]);
    DWORD old;
    VirtualProtect(&vt[kSlotLock], 2 * sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    vt[kSlotLock] = reinterpret_cast<void*>(lockHook), vt[kSlotUnlock] = reinterpret_cast<void*>(unlockHook);
    VirtualProtect(&vt[kSlotLock], 2 * sizeof(void*), old, &old);
    LOG_I("d3d9", "managed stand-in: Lock/Unlock hooked on a texture class (vtable %p)", vt);
  }
};

// --- 2D textures.
using TexLock_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DTexture9*, UINT, D3DLOCKED_RECT*, const RECT*, DWORD);
using TexUnlock_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DTexture9*, UINT);
Tables<TexLock_t, TexUnlock_t> g_tex;
HRESULT STDMETHODCALLTYPE TexLock(IDirect3DTexture9* t, UINT level, D3DLOCKED_RECT* lr, const RECT* r, DWORD flags) {
  if (IDirect3DTexture9* twin = TwinOf<IDirect3DTexture9>(t)) {
    const HRESULT hr = twin->LockRect(level, lr, r, flags & kTwinFlags);
    twin->Release();
    return hr;
  }
  const auto* e = g_tex.Of(t);
  return e ? e->lock(t, level, lr, r, flags) : D3DERR_INVALIDCALL;
}
HRESULT STDMETHODCALLTYPE TexUnlock(IDirect3DTexture9* t, UINT level) {
  if (IDirect3DTexture9* twin = TwinOf<IDirect3DTexture9>(t)) {
    const HRESULT hr = twin->UnlockRect(level);
    MarkDirty(t);
    twin->Release();
    return hr;
  }
  const auto* e = g_tex.Of(t);
  return e ? e->unlock(t, level) : D3DERR_INVALIDCALL;
}

// --- Cube textures.
using CubeLock_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DCubeTexture9*, D3DCUBEMAP_FACES, UINT, D3DLOCKED_RECT*, const RECT*, DWORD);
using CubeUnlock_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DCubeTexture9*, D3DCUBEMAP_FACES, UINT);
Tables<CubeLock_t, CubeUnlock_t> g_cube;
HRESULT STDMETHODCALLTYPE CubeLock(IDirect3DCubeTexture9* t, D3DCUBEMAP_FACES f, UINT level, D3DLOCKED_RECT* lr, const RECT* r, DWORD flags) {
  if (IDirect3DCubeTexture9* twin = TwinOf<IDirect3DCubeTexture9>(t)) {
    const HRESULT hr = twin->LockRect(f, level, lr, r, flags & kTwinFlags);
    twin->Release();
    return hr;
  }
  const auto* e = g_cube.Of(t);
  return e ? e->lock(t, f, level, lr, r, flags) : D3DERR_INVALIDCALL;
}
HRESULT STDMETHODCALLTYPE CubeUnlock(IDirect3DCubeTexture9* t, D3DCUBEMAP_FACES f, UINT level) {
  if (IDirect3DCubeTexture9* twin = TwinOf<IDirect3DCubeTexture9>(t)) {
    const HRESULT hr = twin->UnlockRect(f, level);
    MarkDirty(t);
    twin->Release();
    return hr;
  }
  const auto* e = g_cube.Of(t);
  return e ? e->unlock(t, f, level) : D3DERR_INVALIDCALL;
}

// --- Volume textures.
using VolLock_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DVolumeTexture9*, UINT, D3DLOCKED_BOX*, const D3DBOX*, DWORD);
using VolUnlock_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DVolumeTexture9*, UINT);
Tables<VolLock_t, VolUnlock_t> g_vol;
HRESULT STDMETHODCALLTYPE VolLock(IDirect3DVolumeTexture9* t, UINT level, D3DLOCKED_BOX* lb, const D3DBOX* b, DWORD flags) {
  if (IDirect3DVolumeTexture9* twin = TwinOf<IDirect3DVolumeTexture9>(t)) {
    const HRESULT hr = twin->LockBox(level, lb, b, flags & kTwinFlags);
    twin->Release();
    return hr;
  }
  const auto* e = g_vol.Of(t);
  return e ? e->lock(t, level, lb, b, flags) : D3DERR_INVALIDCALL;
}
HRESULT STDMETHODCALLTYPE VolUnlock(IDirect3DVolumeTexture9* t, UINT level) {
  if (IDirect3DVolumeTexture9* twin = TwinOf<IDirect3DVolumeTexture9>(t)) {
    const HRESULT hr = twin->UnlockBox(level);
    MarkDirty(t);
    twin->Release();
    return hr;
  }
  const auto* e = g_vol.Of(t);
  return e ? e->unlock(t, level) : D3DERR_INVALIDCALL;
}

// The twin's levels: an AUTOGENMIPMAP texture gets its top level only (the GPU makes the rest on UpdateTexture).
UINT TwinLevels(IDirect3DBaseTexture9* tex, DWORD usage) { return (usage & D3DUSAGE_AUTOGENMIPMAP) ? 1 : tex->GetLevelCount(); }

// With D3DSPD_IUNKNOWN, pData is the interface itself (not a pointer to it) and the size that of a pointer; the
// resource AddRefs it. (Passing &twin made the runtime AddRef a stack address: the crash at startup, 2026-11-14.)
// GetPrivateData then copies the pointer out, AddRef'd.
bool Attach(IDirect3DResource9* tex, IUnknown* twin) {
  const HRESULT hr = tex->SetPrivateData(kTwin, twin, sizeof(IUnknown*), D3DSPD_IUNKNOWN);
  twin->Release();  // The texture holds it now (or, failed, it goes).
  if (FAILED(hr)) {
    ++g_failed;
    static int logs = 0;
    if (logs++ < 3) LOG_E("d3d9", "managed stand-in: SetPrivateData failed 0x%08lX - this texture can't be written", hr);
  }
  return SUCCEEDED(hr);
}

}  // namespace

void SetActive(bool on) {
  g_active = on;
  std::lock_guard lock(g_dirtyMutex);  // A new device: the last one's textures are gone.
  g_dirty.clear(), g_dirtyCount = 0;
}
bool Active() { return g_active; }

void BeforeBind(IDirect3DBaseTexture9* tex) {
  if (!g_active || !tex || !g_dirtyCount.load(std::memory_order_relaxed)) return;
  {
    std::lock_guard lock(g_dirtyMutex);
    auto it = g_dirty.find(tex);
    if (it == g_dirty.end()) return;
    g_dirty.erase(it);
    --g_dirtyCount;
  }
  if (IDirect3DBaseTexture9* twin = TwinOf<IDirect3DBaseTexture9>(tex)) Push(twin, tex), twin->Release();
}

HRESULT CreateTexture(CreateTexture_t orig, IDirect3DDevice9* dev, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt,
                      IDirect3DTexture9** out) {
  const DWORD gpuUsage = usage & ~DWORD(D3DUSAGE_DYNAMIC);
  HRESULT hr = orig(dev, w, h, levels, gpuUsage, fmt, D3DPOOL_DEFAULT, out, nullptr);
  if (FAILED(hr) || !out || !*out) return ++g_failed, hr;
  IDirect3DTexture9* twin = nullptr;
  if (FAILED(orig(dev, w, h, TwinLevels(*out, usage), 0, fmt, D3DPOOL_SYSTEMMEM, &twin, nullptr)) || !twin) {
    (*out)->Release(), *out = nullptr, ++g_failed;
    return D3DERR_OUTOFVIDEOMEMORY;
  }
  g_tex.Hook(*out, TexLock, TexUnlock);
  g_tex.Hook(twin, TexLock, TexUnlock);  // (The same class, usually.)
  Attach(*out, twin);
  ++g_textures;
  return hr;
}

HRESULT CreateVolume(CreateVolume_t orig, IDirect3DDevice9* dev, UINT w, UINT h, UINT d, UINT levels, DWORD usage, D3DFORMAT fmt,
                     IDirect3DVolumeTexture9** out) {
  HRESULT hr = orig(dev, w, h, d, levels, usage & ~DWORD(D3DUSAGE_DYNAMIC), fmt, D3DPOOL_DEFAULT, out, nullptr);
  if (FAILED(hr) || !out || !*out) return ++g_failed, hr;
  IDirect3DVolumeTexture9* twin = nullptr;
  if (FAILED(orig(dev, w, h, d, TwinLevels(*out, usage), 0, fmt, D3DPOOL_SYSTEMMEM, &twin, nullptr)) || !twin) {
    (*out)->Release(), *out = nullptr, ++g_failed;
    return D3DERR_OUTOFVIDEOMEMORY;
  }
  g_vol.Hook(*out, VolLock, VolUnlock);
  g_vol.Hook(twin, VolLock, VolUnlock);
  Attach(*out, twin);
  ++g_volumes;
  return hr;
}

HRESULT CreateCube(CreateCube_t orig, IDirect3DDevice9* dev, UINT edge, UINT levels, DWORD usage, D3DFORMAT fmt, IDirect3DCubeTexture9** out) {
  HRESULT hr = orig(dev, edge, levels, usage & ~DWORD(D3DUSAGE_DYNAMIC), fmt, D3DPOOL_DEFAULT, out, nullptr);
  if (FAILED(hr) || !out || !*out) return ++g_failed, hr;
  IDirect3DCubeTexture9* twin = nullptr;
  if (FAILED(orig(dev, edge, TwinLevels(*out, usage), 0, fmt, D3DPOOL_SYSTEMMEM, &twin, nullptr)) || !twin) {
    (*out)->Release(), *out = nullptr, ++g_failed;
    return D3DERR_OUTOFVIDEOMEMORY;
  }
  g_cube.Hook(*out, CubeLock, CubeUnlock);
  g_cube.Hook(twin, CubeLock, CubeUnlock);
  Attach(*out, twin);
  ++g_cubes;
  return hr;
}

void LogStats() {
  static DWORD last = 0;
  static unsigned lastTotal = ~0u;
  if (!g_active || GetTickCount() - last < 10000) return;
  last = GetTickCount();
  const unsigned total = g_textures + g_cubes + g_volumes + g_failed;
  if (total == lastTotal) return;
  lastTotal = total;
  LOG_I("d3d9", "managed stand-in: %u textures, %u cube, %u volume made in GPU memory with a twin; %u uploads; %u failed", g_textures.load(),
        g_cubes.load(), g_volumes.load(), g_uploads.load(), g_failed.load());
}

}  // namespace scctvr::render::managed

namespace scctvr::render::managed {
namespace {
// 8k: a stood-in managed vertex or index buffer (DEFAULT, so not readable back) keeps what the game wrote, for the hand
// editor's model capture (render's ReadDraw). The copy is a small COM object held by the buffer as private data
// (D3DSPD_IUNKNOWN: it lives exactly as long), written in place - each write costs only its own bytes.
const GUID kBufCopy = {0x9f2d4b81, 0x6e07, 0x4a3c, {0xb5, 0x19, 0x42, 0x8c, 0xe1, 0x37, 0x0d, 0x5a}};
class BufCopy final : public IUnknown {
 public:
  explicit BufCopy(UINT size) : bytes(size) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (!out) return E_POINTER;
    if (id != IID_IUnknown) return *out = nullptr, E_NOINTERFACE;
    AddRef();
    return *out = this, S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG n = InterlockedDecrement(&refs_);
    if (!n) delete this;
    return n;
  }
  std::vector<uint8_t> bytes;

 private:
  LONG refs_ = 1;
};
BufCopy* CopyOf(IDirect3DResource9* buf) {  // AddRef'd; the caller releases.
  IUnknown* u = nullptr;
  DWORD size = sizeof(u);
  return SUCCEEDED(buf->GetPrivateData(kBufCopy, &u, &size)) && u ? static_cast<BufCopy*>(u) : nullptr;
}
}  // namespace

void MarkBuffer(IDirect3DResource9* buf, UINT size) {
  if (!buf || !size) return;
  BufCopy* c = new BufCopy(size);
  buf->SetPrivateData(kBufCopy, c, sizeof(IUnknown*), D3DSPD_IUNKNOWN);
  c->Release();  // The buffer holds it now.
}

void NoteBufferWrite(IDirect3DResource9* buf, UINT offset, const void* data, UINT size) {
  if (!g_active || !buf || !data || !size) return;
  BufCopy* c = CopyOf(buf);
  if (!c) return;  // Not one of the stand-ins.
  if (size_t(offset) + size <= c->bytes.size()) memcpy(c->bytes.data() + offset, data, size);
  c->Release();
}

bool ReadBuffer(IDirect3DResource9* buf, UINT offset, UINT size, void* out) {
  if (!g_active || !buf || !out) return false;
  BufCopy* c = CopyOf(buf);
  if (!c) return false;
  const bool ok = size_t(offset) + size <= c->bytes.size();
  if (ok) memcpy(out, c->bytes.data() + offset, size);
  c->Release();
  return ok;
}

}  // namespace scctvr::render::managed

namespace scctvr::render::managed {
// 9b (glove swap): a stood-in texture's SYSTEMMEM twin (its pixels, readable), AddRef'd; null if it isn't one.
IDirect3DTexture9* TwinTexture(IDirect3DTexture9* tex) { return tex ? TwinOf<IDirect3DTexture9>(tex) : nullptr; }
}  // namespace scctvr::render::managed
