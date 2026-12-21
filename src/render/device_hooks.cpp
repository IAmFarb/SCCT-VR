// Stage 0 device hooks: observe device creation and presentation, change nothing.
// Hooks patch the COM vtables shared by every instance of the class inside d3d9.dll.
#include <windows.h>
#include <d3d9.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <string>
#include <cmath>
#include <intrin.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "body/hand_palette.h"
#include "body/sam_hands.h"
#include "core/mod.h"
#include "debug/debug_menu.h"
#include "diagnostics/log.h"
#include "diagnostics/mesh_capture.h"
#include "diagnostics/stack.h"
#include "interact/model_capture.h"
#include "input/xr_session.h"
#include "render/managed_pool.h"
#include "ui/vr_menu.h"
#include "body/glove_swap.h"

namespace scctvr::camera {
uintptr_t LastController();
bool ScreenContext();
bool HudInView();
bool EyeCamera(int pass, double loc[3], int32_t rot[3]);
}

namespace scctvr::render {
namespace {

// IDirect3D9 / IDirect3DDevice9 vtable slots (order from d3d9.h).
constexpr int kSlotCreateDevice = 16;
constexpr int kSlotReset = 16;
constexpr int kSlotPresent = 17;
constexpr int kSlotSetTransform = 44;  // IDirect3DDevice9::SetTransform (d3d9.h order).
constexpr int kSlotSetVSConstF = 94;   // IDirect3DDevice9::SetVertexShaderConstantF.
constexpr int kSlotSetCursorProperties = 10, kSlotSetCursorPosition = 11, kSlotShowCursor = 12;

using CreateDevice_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD,
                                                   D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);
using Reset_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
using Present_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);

using SetTransform_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DTRANSFORMSTATETYPE, const D3DMATRIX*);
SetTransform_t g_origSetTransform = nullptr;
using SetVSConstF_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, const float*, UINT);
SetVSConstF_t g_origSetVSConstF = nullptr;
int g_captureFrames = 0;       // Draw recon (below): Presents left to log (2 = both eyes).
bool g_captureRequested = false;  // 7h: a capture asked for by the mod (the reticle hunt, the Sam capture).
std::string g_constsSinceDraw;  // Draw recon: "start+count" VS constant writes since the last draw.
float g_vsc[256][4];            // A mirror of the vertex shader constants (Sam's hands scan reads his world matrix).
std::atomic<unsigned> g_transformCalls[32];

// Menu-cursor recon (PLAYTEST-3b): the game's pointer shows on the monitor but never in the headset
// image, so it may be a D3D hardware cursor. Log its use and remember its position.
using SetCursorProperties_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, IDirect3DSurface9*);
using SetCursorPosition_t = void(STDMETHODCALLTYPE*)(IDirect3DDevice9*, int, int, DWORD);
using ShowCursor_t = BOOL(STDMETHODCALLTYPE*)(IDirect3DDevice9*, BOOL);
SetCursorProperties_t g_origSetCursorProperties = nullptr;
SetCursorPosition_t g_origSetCursorPosition = nullptr;
ShowCursor_t g_origShowCursor = nullptr;
std::atomic<int> g_hwCursorX{-1}, g_hwCursorY{-1};
std::atomic<bool> g_hwCursorShown{false};
std::atomic<unsigned> g_cursorPosCalls{0};

HRESULT STDMETHODCALLTYPE HookSetCursorProperties(IDirect3DDevice9* dev, UINT hx, UINT hy, IDirect3DSurface9* bmp) {
  D3DSURFACE_DESC d{};
  if (bmp) bmp->GetDesc(&d);
  LOG_I("cursor", "D3D SetCursorProperties: hotspot (%u, %u), image %ux%u fmt %u", hx, hy, d.Width, d.Height, d.Format);
  return g_origSetCursorProperties(dev, hx, hy, bmp);
}

void STDMETHODCALLTYPE HookSetCursorPosition(IDirect3DDevice9* dev, int x, int y, DWORD flags) {
  g_hwCursorX = x;
  g_hwCursorY = y;
  if (++g_cursorPosCalls == 1) LOG_I("cursor", "D3D SetCursorPosition first call: (%d, %d) flags 0x%lX", x, y, flags);
  g_origSetCursorPosition(dev, x, y, flags);
}

BOOL STDMETHODCALLTYPE HookShowCursor(IDirect3DDevice9* dev, BOOL show) {
  if (static_cast<bool>(show) != g_hwCursorShown.exchange(show != FALSE)) LOG_I("cursor", "D3D ShowCursor(%s)", show ? "TRUE" : "FALSE");
  return g_origShowCursor(dev, show);
}

CreateDevice_t g_origCreateDevice = nullptr;
Reset_t g_origReset = nullptr;
Present_t g_origPresent = nullptr;

std::atomic<unsigned> g_frames{0};
std::atomic<bool> g_logPresentStack{false};
// The device the game presented with most recently, and a counter of Presents. BUG-008: the game
// destroys and re-creates its device while loading levels, so a remembered pointer can dangle.
// Captures only use a device seen presenting during the same Draw pass (see stereo.cpp).
IDirect3DDevice9* g_device = nullptr;
std::atomic<unsigned> g_presentSerial{0};
HWND g_gameWindow = nullptr;  // The game's render/focus window (from CreateDevice).
unsigned g_width = 0, g_height = 0;
DWORD g_fpsTick = 0;
unsigned g_fpsFrames = 0;
uint32_t g_drawStatTex = 0, g_drawStatRT = 0;  // 9b: texture binds, render target switches (DrawStats, logged with it).
uint64_t g_presentCycles = 0;  // 9b: cycles spent in Present (the copy to the headset and the game's own).

template <typename T>
T PatchSlot(void* object, int slot, T replacement) {
  void** vtable = *reinterpret_cast<void***>(object);
  T original = reinterpret_cast<T>(vtable[slot]);
  if (original == replacement) return nullptr;  // Already patched.
  DWORD old;
  VirtualProtect(&vtable[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
  vtable[slot] = reinterpret_cast<void*>(replacement);
  VirtualProtect(&vtable[slot], sizeof(void*), old, &old);
  return original;
}

void LogParams(const char* what, const D3DPRESENT_PARAMETERS* pp) {
  if (!pp) return;
  LOG_I("d3d9", "%s: %ux%u fmt=%u buffers=%u windowed=%d msaa=%u swap=%u depth=%u refresh=%u interval=0x%X", what,
        pp->BackBufferWidth, pp->BackBufferHeight, pp->BackBufferFormat, pp->BackBufferCount, pp->Windowed,
        pp->MultiSampleType, pp->SwapEffect, pp->AutoDepthStencilFormat, pp->FullScreen_RefreshRateInHz,
        pp->PresentationInterval);
}

// Stage 2 check: the projection the game *actually* draws with. For a D3D perspective matrix,
// _11 = 1/tan(hfov/2) and _22 = 1/tan(vfov/2). Logged every few seconds per distinct perspective
// (the HUD's orthographic projections are skipped: their _34 is 0), so it can be compared with the
// frustum declared to the headset.
HRESULT STDMETHODCALLTYPE HookSetTransform(IDirect3DDevice9* dev, D3DTRANSFORMSTATETYPE state, const D3DMATRIX* m) {
  if (state < 32) ++g_transformCalls[state];
  if (state == D3DTS_PROJECTION && m) {  // Raw projection, once, whatever its shape.
    static bool logged = false;
    if (!logged) {
      logged = true;
      LOG_D("proj", "first SetTransform(PROJECTION): [%.4f %.4f %.4f %.4f] [%.4f %.4f %.4f %.4f] [%.4f %.4f %.4f %.4f] [%.4f %.4f %.4f %.4f]",
            m->_11, m->_12, m->_13, m->_14, m->_21, m->_22, m->_23, m->_24, m->_31, m->_32, m->_33, m->_34, m->_41,
            m->_42, m->_43, m->_44);
    }
  }
  if (state == D3DTS_PROJECTION && m && m->_34 > 0.5f && m->_44 == 0.f && m->_11 > 0.f && m->_22 > 0.f) {
    static DWORD last = 0;
    static float lastX = 0, lastY = 0;
    const DWORD now = GetTickCount();
    if (now - last > 3000 || (std::fabs(m->_11 - lastX) > 0.01f && now - last > 500)) {
      last = now;
      lastX = m->_11;
      lastY = m->_22;
      const double rad2deg = 180.0 / 3.14159265358979;
      const double h = 2 * std::atan(1.0 / m->_11) * rad2deg, v = 2 * std::atan(1.0 / m->_22) * rad2deg;
      LOG_D("proj", "game projection: %.1f x %.1f deg (x %.4f y %.4f, aspect %.3f, off-centre %.4f/%.4f) | pass %d",
            h, v, m->_11, m->_22, m->_22 / m->_11, m->_31, m->_32, xr::Pass());
    }
  }
  return g_origSetTransform(dev, state, m);
}

// Stage 2 check, shader path: a vertex shader's world-view-projection matrix arrives as 4 constant
// registers, one per output row (oPos.x = dot(v, c[n]) ...). For a perspective projection, the w row
// (r3) is the view-space forward axis and the z row (r2) is parallel to it; |r0|/|r3| = 1/tan(hfov/2)
// and |r1|/|r3| = 1/tan(vfov/2) regardless of the object's position or uniform scale.
// 7i (user: "the original game hud is still there, find a way to get rid of that"). The draw log with a gun raised:
// the HUD is the frame's last draws, one vertex shader over a 4-byte quad-index stream, each quad's corners in
// constants c24 onwards (3 a quad); nothing else draws that way (the screen effects before it use other shaders and
// no c24). The first such draw names the HUD's shader; its draws are skipped in the headset view (stereo passes) with
// ui.hide_game_hud on. Menus, loading screens and cinematics (the virtual screen) keep it.
bool g_c24Quads = false;  // c24.. written in groups of 3 since the last draw.
void* g_hudVS = nullptr;  // The HUD's vertex shader, once seen (forgotten with the device).
bool g_hideHud = true;    // ui.hide_game_hud, read once a Present.

// 8k: which of the 19 bone slots (c36-c92) were written since the last draw - the slots a skinned draw really uses (the
// rest of the palette holds whatever the draw before left there: a guard's draw after Sam's showed his stale slots).
uint32_t g_slotsWritten = 0, g_slotsOfDraw = 0;
HRESULT STDMETHODCALLTYPE HookSetVSConstF(IDirect3DDevice9* dev, UINT start, const float* c, UINT count) {
  if (start == 24 && count >= 3 && count % 3 == 0) g_c24Quads = true;
  if (c && start < 93 && start + count > 36)
    for (UINT s = 0; s < 19; ++s)
      if (start <= 36 + 3 * s && start + count >= 36 + 3 * s + 3) g_slotsWritten |= 1u << s;
  if (c && start < 256) memcpy(g_vsc[start], c, std::min<UINT>(count, 256 - start) * 16);  // Mirror (5r scan).
  static DWORD last = 0;
  const DWORD now = GetTickCount();
  if (c && count >= 4 && now - last > 3000) {
    for (UINT i = 0; i + 4 <= count && i < 64; ++i) {
      const float* r = c + i * 4;
      auto len = [](const float* v) { return std::sqrt(double(v[0]) * v[0] + double(v[1]) * v[1] + double(v[2]) * v[2]); };
      const double l0 = len(r), l1 = len(r + 4), l2 = len(r + 8), l3 = len(r + 12);
      if (l3 < 1e-6 || l2 < 1e-6) continue;
      const double cosZW = (double(r[8]) * r[12] + double(r[9]) * r[13] + double(r[10]) * r[14]) / (l2 * l3);
      const double x = l0 / l3, y = l1 / l3;
      if (cosZW < 0.9999 || x < 0.15 || x > 6 || y < 0.15 || y > 6) continue;
      last = now;
      const double rad2deg = 180.0 / 3.14159265358979;
      LOG_D("proj", "VS constants c%u-c%u: %.1f x %.1f deg (x %.4f y %.4f, aspect %.3f) | pass %d", start + i, start + i + 3,
            2 * std::atan(1.0 / x) * rad2deg, 2 * std::atan(1.0 / y) * rad2deg, x, y, y / x, xr::Pass());
      break;
    }
  }
  if (g_captureFrames > 0) g_constsSinceDraw += " c" + std::to_string(start) + "+" + std::to_string(count);
  return g_origSetVSConstF(dev, start, c, count);
}

// --- Draw-call recon (PLAYTEST-5r: isolating Sam's hands at the graphics level). Changing diag.draw_capture (any new
// value, from the settings file while the game runs) logs every DrawIndexedPrimitive of the next two Presents (both
// eyes): counts, vertex shader, stream 0 buffer/stride, texture 0, and the vertex shader constants written since the
// previous draw (a skinned mesh sends its bone matrices there). Comparing a capture with Sam shown and hidden finds his
// draw call and how it's skinned.
constexpr int kSlotDrawIndexedPrimitive = 82, kSlotSetVertexShader = 92, kSlotSetStreamSource = 100, kSlotSetTexture = 65;
using DrawIndexedPrimitive_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
using SetVertexShader_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexShader9*);
using SetStreamSource_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, IDirect3DVertexBuffer9*, UINT, UINT);
using SetTexture_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*);
DrawIndexedPrimitive_t g_origDIP = nullptr;
SetVertexShader_t g_origSetVS = nullptr;
SetStreamSource_t g_origSetSS = nullptr;
SetTexture_t g_origSetTex = nullptr;
unsigned g_captureDraw = 0;
void* g_curVS = nullptr;
void* g_curVB = nullptr;
UINT g_curStride = 0;
UINT g_curOffset = 0;  // Stream 0's byte offset (6e: his body may sit in a shared buffer).
void* g_curTex0 = nullptr;

HRESULT STDMETHODCALLTYPE HookSetVS(IDirect3DDevice9* dev, IDirect3DVertexShader9* vs) {
  g_curVS = vs;
  return g_origSetVS(dev, vs);
}
void InstallVBHooks(IDirect3DVertexBuffer9* vb);  // Below (Sam's hands scan).
HRESULT STDMETHODCALLTYPE HookSetSS(IDirect3DDevice9* dev, UINT stream, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride) {
  if (stream == 0) g_curVB = vb, g_curStride = stride, g_curOffset = offset, InstallVBHooks(vb);
  return g_origSetSS(dev, stream, vb, offset, stride);
}
HRESULT STDMETHODCALLTYPE HookSetTex(IDirect3DDevice9* dev, DWORD stage, IDirect3DBaseTexture9* tex) {
  if (stage == 0) g_curTex0 = tex;
  ++g_drawStatTex;  // 9b: counted (DrawStats).
  managed::BeforeBind(tex);  // 8k: a stood-in managed texture written since its last upload.
  return g_origSetTex(dev, stage, tex);
}
// --- Sam's sections (PLAYTEST-5r): Sam is drawn as ~10 CPU-skinned sections (stride 28 vertex buffers, no bone
// constants), each in several passes. When his body is switched on (body.sam_hands), the vertex buffers that only
// appear then are his; diag.sam_sections is a bit mask of which of them (in first-drawn order) are drawn, the rest
// skipped (-1 = all). Used to find the gloves' section(s) live.
std::vector<void*> g_frameVBs, g_hiddenVBs, g_samVBs;
// 7r (user: "Guards are now invisible when I grab them"; the log: "Sam's sections: 1 vertex buffers"): the skinned characters
// share one big buffer, so a buffer can't say whose draw it is - the guards' draws from it were edited (folded away) too.
// Each skinned draw is told by its buffer AND its first vertex (minIndex): Sam's are the ones new when he appears.
std::vector<uint64_t> g_frameKeys, g_hiddenKeys, g_samKeys;
std::vector<uint64_t> g_frameShadowKeys, g_hiddenShadowKeys;  // 8j: skinned draws into the shadow map (kept apart).
uint64_t DrawKey(void* vb, UINT minIndex) { return (uint64_t(reinterpret_cast<uintptr_t>(vb)) << 32) | minIndex; }
bool IsSamDraw(void* vb, UINT minIndex) { return std::find(g_samKeys.begin(), g_samKeys.end(), DrawKey(vb, minIndex)) != g_samKeys.end(); }
int g_samScanFrames = -1;  // Frames since his body was switched on (-1: not scanning).
bool g_scanPending = false;  // diag.sam_scan: scan his sections at their next draws.
unsigned g_scanned = 0;      // Which sections this scan has done.
int g_passes[32] = {};    // 6d: passes dumped per section this scan.
bool g_samWasShown = false;
bool g_samActive = false;  // 6z: his body shown (sections tracked) - else no per-draw bookkeeping.
bool g_shadowOn = false;   // 6z: copying small vertex buffers at Unlock (body scans only, diag.sam_shadow).
int g_sectionMask = -1;
bool g_samWanted = false;  // 6z: body.sam_hands on (his buffers are being found).
bool g_samGather = false;  // 9b: this frame's buffers and skinned draws are needed (him hidden, or being found) - else not gathered.
std::unordered_set<void*> g_frameVBSet;  // 9b: g_frameVBs' members, for a quick "seen this frame?" (was a search per draw).
std::atomic<unsigned> g_deviceGen{0};  // 8g: devices made (one per mission).
std::atomic<int> g_hiddenFrames{0};    // 8h: gameplay frames gathered without Sam since the last forget.
std::atomic<int> g_samFound{-1};       // 8h: his draws found by the last scan (-1: none yet).
std::atomic<bool> g_forgetPending{false};

int SamSection(void* vb) {
  for (size_t i = 0; i < g_samVBs.size(); ++i)
    if (g_samVBs[i] == vb) return static_cast<int>(i);
  return -1;
}

// Sam's vertices (PLAYTEST-5r: "can't you scan the models ... and find the hand?"). His sections are rewritten by the
// CPU every frame (dynamic buffers the GPU can't be asked for), so Lock/Unlock of vertex buffers is hooked and, for
// his buffers, the bytes the game wrote are copied at Unlock. diag.sam_scan (change it, live) then logs, per section,
// how many of its vertices lie within 12 units of each of Sam's hand bones (positions through his world matrix, the
// constants c96-c98 of the draw), which finds the gloves even inside a bigger section.
constexpr int kSlotVBLock = 11, kSlotVBUnlock = 12;
using VBLock_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DVertexBuffer9*, UINT, UINT, void**, DWORD);
using VBUnlock_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DVertexBuffer9*);
VBLock_t g_origVBLock = nullptr;
VBUnlock_t g_origVBUnlock = nullptr;
// 7k (the Sam capture: "vertices unreadable" even with the copies on): Direct3D has a class per kind of vertex buffer,
// each with its own vtable, and only the first one seen (a menu's) was hooked - his static buffers were never copied.
// Every vtable is hooked as its first buffer is made (CreateVertexBuffer) or used, with its own originals.
struct VBTable {
  void** vt = nullptr;
  VBLock_t lock = nullptr;
  VBUnlock_t unlock = nullptr;
} g_vbTables[8];
int g_vbTableCount = 0;
const VBTable* TableOf(IDirect3DVertexBuffer9* vb) {
  void** vt = *reinterpret_cast<void***>(vb);
  for (int i = 0; i < g_vbTableCount; ++i)
    if (g_vbTables[i].vt == vt) return &g_vbTables[i];
  return nullptr;
}
HRESULT VBLockRaw(IDirect3DVertexBuffer9* vb, UINT offset, UINT size, void** data, DWORD flags) {
  const VBTable* t = TableOf(vb);
  return t ? t->lock(vb, offset, size, data, flags) : vb->Lock(offset, size, data, flags);
}
HRESULT VBUnlockRaw(IDirect3DVertexBuffer9* vb) {
  const VBTable* t = TableOf(vb);
  return t ? t->unlock(vb) : vb->Unlock();
}
struct VBLockInfo {
  IDirect3DVertexBuffer9* vb = nullptr;
  uint8_t* data = nullptr;
  UINT offset = 0, size = 0;
  DWORD flags = 0;  // 8k.
};
VBLockInfo g_vbLocks[8];
std::vector<std::pair<void*, std::vector<uint8_t>>> g_samShadow;  // Sam's buffers: a copy of their contents.
// 8k (user: "the model adjustor isn't grabbing models in general"): while a capture is under way, what the game writes into
// any buffer is kept too (dynamic ones are written every frame and can't be read back), for ReadDraw.
std::unordered_map<void*, std::vector<uint8_t>> g_capVB, g_capIB;
void KeepCapWrite(std::unordered_map<void*, std::vector<uint8_t>>& m, void* buf, UINT offset, const uint8_t* data, UINT size) {
  if (!data || !size || offset + size > (16u << 20)) return;
  std::vector<uint8_t>& v = m[buf];
  if (v.size() < offset + size) v.resize(offset + size);
  memcpy(v.data() + offset, data, size);
}
bool CapRead(const std::unordered_map<void*, std::vector<uint8_t>>& m, void* buf, size_t offset, size_t size, uint8_t* out) {
  auto it = m.find(buf);
  if (it == m.end() || it->second.size() < offset + size) return false;
  memcpy(out, it->second.data() + offset, size);
  return true;
}

std::vector<uint8_t>* SamShadow(void* vb) {
  for (auto& [k, v] : g_samShadow)
    if (k == vb) return &v;
  return nullptr;
}

HRESULT STDMETHODCALLTYPE HookVBLock(IDirect3DVertexBuffer9* vb, UINT offset, UINT size, void** data, DWORD flags) {
  const HRESULT hr = VBLockRaw(vb, offset, size, data, flags);
  if (SamSection(vb) >= 0) {  // 6e: how the game writes his buffers (his body is posed on the CPU every frame).
    static DWORD last = 0;
    static unsigned count = 0;
    ++count;
    if (GetTickCount() - last > 2000)
      last = GetTickCount(), LOG_I("draw", "Sam buffer %p locked: offset %u size %u flags 0x%lX (%u locks of his buffers)", vb, offset, size, flags, count);
  }
  if (SUCCEEDED(hr) && data && *data) {
    if (!size) {
      D3DVERTEXBUFFER_DESC d{};
      if (SUCCEEDED(vb->GetDesc(&d))) size = d.Size - offset;
    }
    for (VBLockInfo& l : g_vbLocks)
      if (!l.vb || l.vb == vb) {
        l = {vb, static_cast<uint8_t*>(*data), offset, size, flags};
        break;
      }
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE HookVBUnlock(IDirect3DVertexBuffer9* vb) {
  for (VBLockInfo& l : g_vbLocks) {
    if (l.vb != vb) continue;
    if (!(l.flags & D3DLOCK_READONLY)) managed::NoteBufferWrite(vb, l.offset, l.data, l.size);  // 8k: a stood-in managed buffer's copy.
    if (!(l.flags & D3DLOCK_READONLY) && modelcap::Busy()) KeepCapWrite(g_capVB, vb, l.offset, l.data, l.size);  // 8k.
    // 6d: every small buffer (his are filled once, at level load, before they are known to be his): <= 16 KB.
    if (g_shadowOn && l.size && l.offset + l.size <= (4u << 20)) {  // 6e/7i: up to 4 MB; 6z: only for a body scan (diag.sam_shadow).
      std::vector<uint8_t>* s = SamShadow(vb);
      if (!s) g_samShadow.push_back({vb, {}}), s = &g_samShadow.back().second;
      if (s->size() < l.offset + l.size) s->resize(l.offset + l.size);
      memcpy(s->data() + l.offset, l.data, l.size);
    }
    l = {};
    break;
  }
  return VBUnlockRaw(vb);
}

// 7i (the Sam capture: "a draw's buffers couldn't be read"): his body's buffers are filled once at level load and can't
// be read back from the GPU, so with diag.sam_shadow on the index buffers are copied at Unlock too (the vertex buffers
// above). Hooked on a throwaway index buffer at device creation (the vtable is shared by every index buffer).
using IBLock_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DIndexBuffer9*, UINT, UINT, void**, DWORD);
using IBUnlock_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DIndexBuffer9*);
// 8k: one table per index buffer class (the SYSTEMMEM throwaway's and a DEFAULT one's differ on a 9Ex device), each
// with its own originals - as the vertex buffers (7k).
struct IBTable {
  void** vt = nullptr;
  IBLock_t lock = nullptr;
  IBUnlock_t unlock = nullptr;
} g_ibTables[4];
int g_ibTableCount = 0;
const IBTable* IBTableOf(IDirect3DIndexBuffer9* ib) {
  void** vt = *reinterpret_cast<void***>(ib);
  for (int i = 0; i < g_ibTableCount; ++i)
    if (g_ibTables[i].vt == vt) return &g_ibTables[i];
  return nullptr;
}
HRESULT IBLockRaw(IDirect3DIndexBuffer9* ib, UINT offset, UINT size, void** data, DWORD flags) {
  const IBTable* t = IBTableOf(ib);
  return t ? t->lock(ib, offset, size, data, flags) : ib->Lock(offset, size, data, flags);
}
HRESULT IBUnlockRaw(IDirect3DIndexBuffer9* ib) {
  const IBTable* t = IBTableOf(ib);
  return t ? t->unlock(ib) : ib->Unlock();
}
struct IBLockInfo {
  IDirect3DIndexBuffer9* ib = nullptr;
  uint8_t* data = nullptr;
  UINT offset = 0, size = 0;
} g_ibLocks[8];
std::vector<std::pair<void*, std::vector<uint8_t>>> g_ibShadow;
std::vector<uint8_t>* IBShadow(void* ib) {
  for (auto& [k, v] : g_ibShadow)
    if (k == ib) return &v;
  return nullptr;
}
HRESULT STDMETHODCALLTYPE HookIBLock(IDirect3DIndexBuffer9* ib, UINT offset, UINT size, void** data, DWORD flags) {
  const HRESULT hr = IBLockRaw(ib, offset, size, data, flags);
  if ((g_shadowOn || managed::Active() || modelcap::Busy()) && SUCCEEDED(hr) && data && *data && !(flags & D3DLOCK_READONLY)) {
    if (!size) {
      D3DINDEXBUFFER_DESC d{};
      if (SUCCEEDED(ib->GetDesc(&d))) size = d.Size - offset;
    }
    for (IBLockInfo& l : g_ibLocks)
      if (!l.ib || l.ib == ib) {
        l = {ib, static_cast<uint8_t*>(*data), offset, size};
        break;
      }
  }
  return hr;
}
HRESULT STDMETHODCALLTYPE HookIBUnlock(IDirect3DIndexBuffer9* ib) {
  for (IBLockInfo& l : g_ibLocks) {
    if (l.ib != ib) continue;
    managed::NoteBufferWrite(ib, l.offset, l.data, l.size);  // 8k.
    if (modelcap::Busy()) KeepCapWrite(g_capIB, ib, l.offset, l.data, l.size);
    if (g_shadowOn && l.size && l.offset + l.size <= (1u << 20)) {
      std::vector<uint8_t>* s = IBShadow(ib);
      if (!s) g_ibShadow.push_back({ib, {}}), s = &g_ibShadow.back().second;
      if (s->size() < l.offset + l.size) s->resize(l.offset + l.size);
      memcpy(s->data() + l.offset, l.data, l.size);
    }
    l = {};
    break;
  }
  return IBUnlockRaw(ib);
}
// An index buffer's class hooked (once per class).
void HookIBClass(IDirect3DIndexBuffer9* ib) {
  if (!ib || IBTableOf(ib) || g_ibTableCount >= 4) return;
  void** vt = *reinterpret_cast<void***>(ib);
  if (vt[kSlotVBLock] == reinterpret_cast<void*>(HookIBLock)) return;
  IBTable& t = g_ibTables[g_ibTableCount++];
  t.vt = vt, t.lock = reinterpret_cast<IBLock_t>(vt[kSlotVBLock]), t.unlock = reinterpret_cast<IBUnlock_t>(vt[kSlotVBUnlock]);
  PatchSlot<IBLock_t>(ib, kSlotVBLock, HookIBLock), PatchSlot<IBUnlock_t>(ib, kSlotVBUnlock, HookIBUnlock);
  LOG_I("draw", "index buffer Lock/Unlock hooked (vtable %p, %d so far)", vt, g_ibTableCount);
}
void InstallIBHooks(IDirect3DDevice9* dev) {
  static bool done = false;
  if (done || !dev) return;
  IDirect3DIndexBuffer9* ib = nullptr;
  if (FAILED(dev->CreateIndexBuffer(16, 0, D3DFMT_INDEX16, D3DPOOL_SYSTEMMEM, &ib, nullptr)) || !ib) return;
  done = true;
  HookIBClass(ib);
  ib->Release();
}

void InstallVBHooks(IDirect3DVertexBuffer9* vb) {
  if (!vb || TableOf(vb) || g_vbTableCount >= 8) return;
  void** vt = *reinterpret_cast<void***>(vb);
  VBTable& t = g_vbTables[g_vbTableCount];
  t.vt = vt, t.lock = reinterpret_cast<VBLock_t>(vt[kSlotVBLock]), t.unlock = reinterpret_cast<VBUnlock_t>(vt[kSlotVBUnlock]);
  if (t.lock == HookVBLock) return;  // Shared with one already hooked.
  ++g_vbTableCount;
  PatchSlot<VBLock_t>(vb, kSlotVBLock, HookVBLock), PatchSlot<VBUnlock_t>(vb, kSlotVBUnlock, HookVBUnlock);
  if (!g_origVBLock) g_origVBLock = t.lock, g_origVBUnlock = t.unlock;
  LOG_I("draw", "vertex buffer Lock/Unlock hooked (vtable %p, %d so far)", vt, g_vbTableCount);
}

// 7k: each new kind of vertex buffer hooked as it's made, before the game fills it (his body's are filled at load).
constexpr int kSlotCreateVertexBuffer = 26;
using CreateVB_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*);
CreateVB_t g_origCreateVB = nullptr;
HRESULT STDMETHODCALLTYPE HookCreateVB(IDirect3DDevice9* dev, UINT length, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9** vb,
                                       HANDLE* shared) {
  const bool standIn = pool == D3DPOOL_MANAGED && managed::Active();  // 8k: 9Ex has no managed pool; DEFAULT buffers lock.
  if (standIn) pool = D3DPOOL_DEFAULT;
  const HRESULT hr = g_origCreateVB(dev, length, usage, fvf, pool, vb, shared);
  if (SUCCEEDED(hr) && vb && *vb) {
    InstallVBHooks(*vb);
    if (standIn) managed::MarkBuffer(*vb, length);  // Its CPU copy, for the model capture.
  }
  return hr;
}

// One section's scan: its vertices in the world (through the draw's c96-c98) against Sam's hand bones.
void ScanSamSection(int section, INT baseVertex, UINT minIndex, UINT numVertices) {
  xrmath::Vec3 hand[2];
  const bool haveHands = body::LastHandBones(hand);
  // PLAYTEST-5r: his buffers are never rewritten (no Lock between frames), so they hold a fixed shape posed by the
  // draw's matrices (c96-c98 and c99-c101, two 3x4 blocks). Log where each block puts its origin, against the hands,
  // and read the static buffer directly (D3DLOCK_READONLY) for the vertex test.
  auto dist = [&](int row, int k) {
    const double dx = g_vsc[row][3] - hand[k].x, dy = g_vsc[row + 1][3] - hand[k].y, dz = g_vsc[row + 2][3] - hand[k].z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
  };
  LOG_I("draw", "scan section %d: c96 origin (%.0f %.0f %.0f) c99 origin (%.0f %.0f %.0f)%s", section, g_vsc[96][3], g_vsc[97][3],
        g_vsc[98][3], g_vsc[99][3], g_vsc[100][3], g_vsc[101][3], haveHands ? "" : " (no hand bones)");
  if (haveHands)
    LOG_I("draw", "scan section %d: c96 origin %.0f from L hand, %.0f from R | c99 origin %.0f from L, %.0f from R", section, dist(96, 0),
          dist(96, 1), dist(99, 0), dist(99, 1));
  const std::vector<uint8_t>* s = SamShadow(g_curVB);
  std::vector<uint8_t> direct;
  if (!s && g_curVB) {
    void* p = nullptr;
    D3DVERTEXBUFFER_DESC d{};
    IDirect3DVertexBuffer9* vb = static_cast<IDirect3DVertexBuffer9*>(g_curVB);
    if (SUCCEEDED(vb->GetDesc(&d)) && SUCCEEDED(VBLockRaw(vb, 0, 0, &p, D3DLOCK_READONLY)) && p) {
      direct.assign(static_cast<uint8_t*>(p), static_cast<uint8_t*>(p) + d.Size);
      VBUnlockRaw(vb);
      s = &direct;
      LOG_I("draw", "scan section %d: read the buffer directly (%u bytes, usage 0x%lX, pool %d)", section, d.Size, d.Usage, d.Pool);
    }
  }
  if (!s || !haveHands) {
    LOG_I("draw", "scan section %d: %s", section, !s ? "no vertex data" : "no hand bones");
    return;
  }
  int atHand[2] = {0, 0};
  double nearest[2] = {1e9, 1e9};
  float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
  for (UINT i = 0; i < numVertices; ++i) {
    const size_t at = static_cast<size_t>(baseVertex + minIndex + i) * g_curStride;
    if (at + 12 > s->size()) break;
    float v[3];
    memcpy(v, s->data() + at, 12);
    float w[3];
    for (int r = 0; r < 3; ++r) w[r] = g_vsc[96 + r][0] * v[0] + g_vsc[96 + r][1] * v[1] + g_vsc[96 + r][2] * v[2] + g_vsc[96 + r][3];
    for (int a = 0; a < 3; ++a) lo[a] = std::min(lo[a], w[a]), hi[a] = std::max(hi[a], w[a]);
    for (int k = 0; k < 2; ++k) {
      const double d = std::sqrt((w[0] - hand[k].x) * (w[0] - hand[k].x) + (w[1] - hand[k].y) * (w[1] - hand[k].y) +
                                 (w[2] - hand[k].z) * (w[2] - hand[k].z));
      nearest[k] = std::min(nearest[k], d);
      if (d < 12) ++atHand[k];
    }
  }
  LOG_I("draw", "scan section %d (%u verts): at L hand %d (nearest %.0f), at R hand %d (nearest %.0f) | box (%.0f %.0f %.0f)-(%.0f %.0f %.0f)",
        section, numVertices, atHand[0], nearest[0], atHand[1], nearest[1], lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]);
}

// 6d recon: everything about one pass of one of his sections, for offline work (c96-c98 held no translation, so the
// scan's guess at his world matrix was wrong): the vertex shader, the constants c0-c31 and c90-c110 that are set, and
// the first vertices of the section from the copy of its buffer.
void DumpSamPass(int section, int pass, INT baseVertex, UINT minIndex, UINT numVertices) {
  xrmath::Vec3 hand[2];
  const bool haveHands = body::LastHandBones(hand);
  LOG_I("draw", "dump section %d pass %d: VS %p, %u verts (base %d, min %u), stride %u, tex0 %p | hands L (%.1f %.1f %.1f) R (%.1f %.1f %.1f)%s",
        section, pass, g_curVS, numVertices, baseVertex, minIndex, g_curStride, g_curTex0, hand[0].x, hand[0].y, hand[0].z, hand[1].x,
        hand[1].y, hand[1].z, haveHands ? "" : " (no bones)");
  if (g_curStride == 36) {  // 6l: the camera of this pass, and the shader's own code (how it uses the palette), once per shader.
    double loc[3];
    int32_t rot[3];
    if (camera::EyeCamera(xr::Pass(), loc, rot))
      LOG_I("draw", "  eye pass %d camera (%.2f %.2f %.2f) rot (%d %d %d)", xr::Pass(), loc[0], loc[1], loc[2], rot[0], rot[1], rot[2]);
    static std::vector<void*> disassembled;
    if (g_curVS && std::find(disassembled.begin(), disassembled.end(), g_curVS) == disassembled.end()) {
      disassembled.push_back(g_curVS);
      IDirect3DVertexShader9* vs = static_cast<IDirect3DVertexShader9*>(g_curVS);
      UINT size = 0;
      std::vector<uint8_t> code;
      if (SUCCEEDED(vs->GetFunction(nullptr, &size)) && size) code.resize(size), vs->GetFunction(code.data(), &size);
      using DisFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, UINT, LPCSTR, ID3DBlob**);
      static HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
      auto dis = dc ? reinterpret_cast<DisFn>(GetProcAddress(dc, "D3DDisassemble")) : nullptr;
      ID3DBlob* text = nullptr;
      if (!code.empty() && dis && SUCCEEDED(dis(code.data(), code.size(), 0, nullptr, &text)) && text) {
        std::string s(static_cast<const char*>(text->GetBufferPointer()), text->GetBufferSize());
        text->Release();
        size_t at = 0;
        while (at < s.size()) {
          const size_t end = std::min(s.find('\n', at), s.size());
          if (end > at) LOG_I("draw", "  vs| %s", s.substr(at, end - at).c_str());
          at = end + 1;
        }
      } else {
        LOG_I("draw", "  vs %p: %u bytes, not disassembled", g_curVS, size);
      }
    }
  }
  // 6e: every register that is set, as ranges (his skinned body, if it's GPU skinned, carries its bone matrices here),
  // with the values of c8-c11 (the WVP) and of the first 12 registers past c20.
  std::string ranges;
  for (int r = 0; r < 256;) {
    const float* c = g_vsc[r];
    if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 0) {
      ++r;
      continue;
    }
    int e = r;
    while (e + 1 < 256 && (g_vsc[e + 1][0] != 0 || g_vsc[e + 1][1] != 0 || g_vsc[e + 1][2] != 0 || g_vsc[e + 1][3] != 0)) ++e;
    char buf[24];
    snprintf(buf, sizeof buf, " c%d-c%d", r, e);
    ranges += buf;
    r = e + 1;
  }
  LOG_I("draw", "  set:%s", ranges.c_str());
  {
    D3DVERTEXBUFFER_DESC d{};
    if (g_curVB && SUCCEEDED(static_cast<IDirect3DVertexBuffer9*>(g_curVB)->GetDesc(&d)))
      LOG_I("draw", "  buffer %p: %u bytes, usage 0x%lX, pool %d, fvf 0x%lX, stream offset %u", g_curVB, d.Size, d.Usage, d.Pool, d.FVF, g_curOffset);
  }
  for (int r : {8, 9, 10, 11, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31}) {
    const float* c = g_vsc[r];
    LOG_I("draw", "  c%d = %.4f %.4f %.4f %.4f", r, c[0], c[1], c[2], c[3]);
  }
  if (g_curStride == 36)  // 6f: his skinned body: the bone palette (GPU skinning; the buffer is static, written once).
    for (int r = 32; r < 96; ++r) {
      const float* c = g_vsc[r];
      LOG_I("draw", "  c%d = %.4f %.4f %.4f %.4f", r, c[0], c[1], c[2], c[3]);
    }
  const std::vector<uint8_t>* s = SamShadow(g_curVB);
  std::vector<uint8_t> direct;
  if (!s && g_curVB) {  // 6f: managed pool: a read-only lock returns its system copy.
    void* p = nullptr;
    D3DVERTEXBUFFER_DESC d{};
    IDirect3DVertexBuffer9* vb = static_cast<IDirect3DVertexBuffer9*>(g_curVB);
    if (SUCCEEDED(vb->GetDesc(&d)) && SUCCEEDED(VBLockRaw(vb, 0, 0, &p, D3DLOCK_READONLY)) && p) {
      direct.assign(static_cast<uint8_t*>(p), static_cast<uint8_t*>(p) + d.Size);
      VBUnlockRaw(vb);
      s = &direct;
    }
  }
  if (!s) {
    LOG_I("draw", "  no copy of its buffer");
    return;
  }
  for (UINT i = 0; i < (g_curStride == 36 ? 12u : 4u) && i < numVertices; ++i) {
    const size_t at = static_cast<size_t>(baseVertex + minIndex + i) * g_curStride;
    if (at + g_curStride > s->size()) break;
    std::string line;
    for (UINT o = 0; o + 4 <= g_curStride; o += 4) {
      float f;
      uint32_t u;
      memcpy(&f, s->data() + at + o, 4), memcpy(&u, s->data() + at + o, 4);
      char buf[40];
      snprintf(buf, sizeof buf, std::fabs(f) > 1e-4 && std::fabs(f) < 1e6 ? " %.3f" : " %08X", std::fabs(f) > 1e-4 && std::fabs(f) < 1e6 ? f : 0.f);
      if (!(std::fabs(f) > 1e-4 && std::fabs(f) < 1e6)) snprintf(buf, sizeof buf, " %08X", u);
      line += buf;
    }
    LOG_I("draw", "  v%u =%s", i, line.c_str());
  }
}

// --- 7f: one frame of stride-36 (GPU-skinned) draws saved for offline study (diagnostics/mesh_capture.h).
// File: "SAMCAP1\0", then per draw: "DRAW", i32 baseVertex, u32 minIndex, numVertices, startIndex, primCount, type,
// i32 pass, u32 tex0, u32 nDecl + D3DVERTEXELEMENT9[nDecl], float c8[16], float c36[57*4], u32 vbBytes + vertices
// [baseVertex+minIndex, +numVertices) x 36, u32 indexSize, u32 nIndices + indices (relative to baseVertex).
std::atomic<int> g_capState{0};  // 0 idle, 1 showing Sam (frames counted), 2 recording this frame.
int g_capFrames = 0;
std::vector<uint8_t> g_capData;
std::vector<uint64_t> g_capSeen;
int g_capDraws = 0, g_capMissed = 0;

template <typename T>
void CapPut(const T& v) {
  const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
  g_capData.insert(g_capData.end(), p, p + sizeof(T));
}

void CaptureDraw(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex, UINT numVertices, UINT startIndex,
                 UINT primCount) {
  if (g_capState != 2 || g_curStride != 36 || !g_curVB || g_capDraws >= 600) return;  // 7h: any primitive type (strips too).
  const uint64_t key = (uint64_t(reinterpret_cast<uintptr_t>(g_curVB)) << 32) ^ (uint64_t(startIndex) << 8) ^ uint64_t(xr::Pass() + 1);
  if (std::find(g_capSeen.begin(), g_capSeen.end(), key) != g_capSeen.end()) return;
  g_capSeen.push_back(key);
  IDirect3DVertexBuffer9* vb = static_cast<IDirect3DVertexBuffer9*>(g_curVB);
  IDirect3DIndexBuffer9* ib = nullptr;
  if (FAILED(dev->GetIndices(&ib)) || !ib) return;
  D3DINDEXBUFFER_DESC id{};
  ib->GetDesc(&id);
  const UINT isz = id.Format == D3DFMT_INDEX32 ? 4 : 2, nIdx = primCount * 3;
  std::vector<uint8_t> idx(size_t(nIdx) * isz), verts;
  void* p = nullptr;
  // 7i: the GPU buffers first; if they can't be read, the copies made at level load (diag.sam_shadow).
  const char* idxFrom = "buffer";
  bool ok = SUCCEEDED(IBLockRaw(ib, startIndex * isz, nIdx * isz, &p, D3DLOCK_READONLY)) && p;
  if (ok) memcpy(idx.data(), p, idx.size()), IBUnlockRaw(ib);
  if (!ok) {
    const std::vector<uint8_t>* s = IBShadow(ib);
    ok = s && s->size() >= size_t(startIndex + nIdx) * isz;
    if (ok) memcpy(idx.data(), s->data() + size_t(startIndex) * isz, idx.size()), idxFrom = "copy";
  }
  ib->Release();
  p = nullptr;
  const UINT first = UINT(baseVertex) + minIndex;
  const char* vertFrom = "buffer";
  if (SUCCEEDED(VBLockRaw(vb, first * 36, numVertices * 36, &p, D3DLOCK_READONLY)) && p) {
    verts.assign(static_cast<uint8_t*>(p), static_cast<uint8_t*>(p) + size_t(numVertices) * 36);
    VBUnlockRaw(vb);
  } else if (const std::vector<uint8_t>* s = SamShadow(vb); s && s->size() >= size_t(first + numVertices) * 36) {
    verts.assign(s->begin() + size_t(first) * 36, s->begin() + size_t(first + numVertices) * 36), vertFrom = "copy";
  }
  if (!ok || verts.empty()) {
    ++g_capMissed;
    LOG_W("draw", "mesh capture: draw %u verts / %u prims: indices %s, vertices %s", numVertices, primCount, ok ? idxFrom : "unreadable",
          verts.empty() ? "unreadable" : vertFrom);
    return;
  }
  D3DVERTEXELEMENT9 decl[MAXD3DDECLLENGTH + 1] = {};
  UINT nDecl = 0;
  IDirect3DVertexDeclaration9* vd = nullptr;
  if (SUCCEEDED(dev->GetVertexDeclaration(&vd)) && vd) vd->GetDeclaration(decl, &nDecl), vd->Release();
  g_capData.insert(g_capData.end(), {'D', 'R', 'A', 'W'});
  CapPut(int32_t(baseVertex)), CapPut(minIndex), CapPut(numVertices), CapPut(startIndex), CapPut(primCount), CapPut(uint32_t(type));
  CapPut(int32_t(xr::Pass())), CapPut(uint32_t(reinterpret_cast<uintptr_t>(g_curTex0)));
  CapPut(nDecl);
  for (UINT i = 0; i < nDecl; ++i) CapPut(decl[i]);
  for (int r = 8; r < 12; ++r) CapPut(g_vsc[r]);
  for (int r = 36; r < 36 + 57; ++r) CapPut(g_vsc[r]);
  CapPut(uint32_t(verts.size()));
  g_capData.insert(g_capData.end(), verts.begin(), verts.end());
  CapPut(isz), CapPut(nIdx);
  // Indices relative to the first captured vertex.
  for (UINT i = 0; i < nIdx; ++i) {
    const uint32_t v = isz == 4 ? reinterpret_cast<const uint32_t*>(idx.data())[i] : reinterpret_cast<const uint16_t*>(idx.data())[i];
    CapPut(uint32_t(v - minIndex));
  }
  ++g_capDraws;
}


// 8h: one draw's vertices and triangles for the hand editor's model capture (as CaptureDraw: the GPU buffers, else the
// copies made at level load).
bool ReadDraw(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex, UINT numVertices, UINT startIndex,
              UINT primCount, modelcap::RawDraw& out) {
  // 8k: why a draw couldn't be read goes to the log (a few times a capture), as the capture said only "not found".
  auto fail = [&](const char* why) {
    static int logs = 0;
    if (logs++ < 12) LOG_W("modelcap", "a draw of the item couldn't be read: %s (type %d, %u vertices, stride %u, %u primitives)", why, type, numVertices, g_curStride, primCount);
    return false;
  };
  if (!g_curVB || !g_curStride) return fail("no vertex buffer bound");
  if (numVertices == 0 || numVertices > 200000 || primCount > 400000) return fail("too big");
  if (type != D3DPT_TRIANGLELIST && type != D3DPT_TRIANGLESTRIP) return fail("not triangles");
  IDirect3DIndexBuffer9* ib = nullptr;
  if (FAILED(dev->GetIndices(&ib)) || !ib) return fail("no index buffer bound");
  D3DINDEXBUFFER_DESC id{};
  ib->GetDesc(&id);
  const UINT isz = id.Format == D3DFMT_INDEX32 ? 4 : 2, nIdx = type == D3DPT_TRIANGLELIST ? primCount * 3 : primCount + 2;
  std::vector<uint8_t> idx(size_t(nIdx) * isz);
  void* p = nullptr;
  // 8k: in order - a stood-in managed buffer's CPU copy, what the game wrote during this capture, the GPU buffer itself
  // (only a SYSTEMMEM or MANAGED one reads back), the copies made at level load.
  bool ok = managed::ReadBuffer(ib, startIndex * isz, nIdx * isz, idx.data()) || CapRead(g_capIB, ib, size_t(startIndex) * isz, idx.size(), idx.data());
  if (!ok && id.Pool != D3DPOOL_DEFAULT && SUCCEEDED(IBLockRaw(ib, startIndex * isz, nIdx * isz, &p, D3DLOCK_READONLY)) && p) {
    memcpy(idx.data(), p, idx.size());
    IBUnlockRaw(ib);
    ok = true;
  }
  if (!ok) {
    const std::vector<uint8_t>* s = IBShadow(ib);
    ok = s && s->size() >= size_t(startIndex + nIdx) * isz;
    if (ok) memcpy(idx.data(), s->data() + size_t(startIndex) * isz, idx.size());
  }
  ib->Release();
  if (!ok) {
    char why[96];
    snprintf(why, sizeof why, "its indices (pool %d, usage 0x%lX, %u bytes)", id.Pool, id.Usage, id.Size);
    return fail(why);
  }
  const UINT stride = g_curStride, first = UINT(baseVertex) + minIndex;
  IDirect3DVertexBuffer9* vb = static_cast<IDirect3DVertexBuffer9*>(g_curVB);
  D3DVERTEXBUFFER_DESC vd0{};
  vb->GetDesc(&vd0);
  const size_t vat = g_curOffset + size_t(first) * stride, bytes = size_t(numVertices) * stride;
  p = nullptr;
  out.verts.assign(bytes, 0);
  if (managed::ReadBuffer(vb, static_cast<UINT>(vat), static_cast<UINT>(bytes), out.verts.data()) || CapRead(g_capVB, vb, vat, bytes, out.verts.data())) {
  } else if (vd0.Pool != D3DPOOL_DEFAULT && SUCCEEDED(VBLockRaw(vb, static_cast<UINT>(vat), static_cast<UINT>(bytes), &p, D3DLOCK_READONLY)) && p) {
    memcpy(out.verts.data(), p, bytes);
    VBUnlockRaw(vb);
  } else if (const std::vector<uint8_t>* s = SamShadow(vb); s && s->size() >= vat + bytes) {
    memcpy(out.verts.data(), s->data() + vat, bytes);
  } else {
    out.verts.clear();
    char why[96];
    snprintf(why, sizeof why, "its vertices (pool %d, usage 0x%lX, %u bytes)", vd0.Pool, vd0.Usage, vd0.Size);
    return fail(why);
  }
  out.stride = stride;
  D3DVERTEXELEMENT9 decl[MAXD3DDECLLENGTH + 1] = {};
  UINT nDecl = 0;
  IDirect3DVertexDeclaration9* vd = nullptr;
  if (SUCCEEDED(dev->GetVertexDeclaration(&vd)) && vd) vd->GetDeclaration(decl, &nDecl), vd->Release();
  out.posOffset = 0, out.posType = D3DDECLTYPE_FLOAT3;
  for (UINT i = 0; i < nDecl && decl[i].Stream != 0xFF; ++i) {
    if (decl[i].Stream != 0) continue;
    if (decl[i].Usage == D3DDECLUSAGE_POSITION && decl[i].UsageIndex == 0) out.posOffset = decl[i].Offset, out.posType = decl[i].Type;
    if (decl[i].Usage == D3DDECLUSAGE_BLENDINDICES) out.idxOffset = decl[i].Offset, out.idxType = decl[i].Type;
    if (decl[i].Usage == D3DDECLUSAGE_BLENDWEIGHT) out.wOffset = decl[i].Offset, out.wType = decl[i].Type;
  }
  auto at = [&](UINT i) {
    const uint32_t v = isz == 4 ? reinterpret_cast<const uint32_t*>(idx.data())[i] : reinterpret_cast<const uint16_t*>(idx.data())[i];
    return v - minIndex;
  };
  out.tris.clear();
  if (type == D3DPT_TRIANGLELIST) {
    for (UINT i = 0; i + 2 < nIdx; i += 3) out.tris.insert(out.tris.end(), {at(i), at(i + 1), at(i + 2)});
  } else {
    for (UINT i = 2; i < nIdx; ++i) {
      uint32_t a = at(i - 2), b = at(i - 1), c = at(i);
      if (a == b || b == c || a == c) continue;
      if (i % 2) std::swap(a, b);
      out.tris.insert(out.tris.end(), {a, b, c});
    }
  }
  for (uint32_t& t : out.tris)
    if (t >= numVertices) return false;
  return true;
}
void MeshCaptureOnPresent() {
  // 7h: the first capture was taken with the menu up (clicked from it), where Sam isn't drawn: "0 skinned draws". The
  // frames only count in the game's own view (a stereo pass), so it's taken once the menu is closed.
  if (g_capState == 1 && xr::Pass() < 0) {
    if (g_capFrames != -1) LOG_I("draw", "mesh capture: waiting for the game view (close the menu)");
    g_capFrames = -1;
    return;
  }
  if (g_capState == 1 && g_capFrames < 0) g_capFrames = 0;
  if (g_capState == 1 && ++g_capFrames >= 5) {
    g_captureRequested = true;  // 7h: the first two captures had no stride-36 draws at all: every draw of the frame is logged too.
    g_capState = 2, g_capData.assign({'S', 'A', 'M', 'C', 'A', 'P', '1', 0}), g_capSeen.clear(), g_capDraws = 0, g_capMissed = 0;
  } else if (g_capState == 2) {
    const std::wstring path = mod::DataDir() + L"\\sam_capture.bin";
    FILE* f = nullptr;
    if (!_wfopen_s(&f, path.c_str(), L"wb") && f) fwrite(g_capData.data(), 1, g_capData.size(), f), fclose(f);
    LOG_I("draw", "mesh capture: %d skinned draws, %zu KB saved to sam_capture.bin (%d unreadable)", g_capDraws, g_capData.size() / 1024,
          g_capMissed);
    // 7i: the copies are only made while a level loads; once a capture has his draws they stop (they cost frame rate).
    if (g_capMissed && !g_capDraws)
      LOG_I("draw", "mesh capture: Sam's buffers weren't copied - load a level (debug menu), then capture again");
    else if (g_capDraws && mod::Cfg()->GetBool("diag.sam_shadow", false))
      debugmenu::SetUserSetting("diag.sam_shadow", "false");
    g_capData.clear(), g_capData.shrink_to_fit();
    g_capState = 0;
  }
}

// 8l (user: "fix Sam's model spawning in other levels ... make it like the first level", "make him load faster"): Sam
// known by his model itself. A skinned draw's fingerprint is a hash of its sizes and its first vertices (bind pose, the
// same on every level for the same outfit), read from the stood-in buffer's CPU copy. Once his draws are known for sure
// (newness and his skeleton agree), their prints are saved (sam_prints.txt); on any later level he's shown straight away
// and his draws are the ones whose prints match - no baseline, no hiding him, no skeleton test.
std::unordered_set<uint64_t> g_samPrints;
bool g_printsLoaded = false;
std::unordered_map<uint64_t, uint64_t> g_keyPrint;  // Draw key -> its print (0: unreadable), per device.
std::vector<uint64_t> g_frameKeysPrinted, g_printKeys;  // This frame's draws with a known print; those gathered.
std::atomic<bool> g_printMode{false}, g_foundByPrint{false};
std::wstring PrintsPath() { return mod::DataDir() + L"\\sam_prints.txt"; }
void LoadPrints() {
  if (g_printsLoaded) return;
  g_printsLoaded = true;
  FILE* f = nullptr;
  if (_wfopen_s(&f, PrintsPath().c_str(), L"r") || !f) return;
  char line[64];
  while (fgets(line, sizeof line, f))
    if (const uint64_t v = _strtoui64(line, nullptr, 16)) g_samPrints.insert(v);
  fclose(f);
  LOG_I("draw", "Sam's prints: %zu known (sam_prints.txt)", g_samPrints.size());
}
uint64_t PrintOf(void* vb, size_t offset, UINT numVertices, UINT primCount, UINT stride) {
  uint8_t bytes[32 * 36];
  const UINT n = std::min<UINT>(numVertices, 32) * stride;
  if (!n || n > sizeof bytes || !managed::ReadBuffer(static_cast<IDirect3DResource9*>(static_cast<IDirect3DVertexBuffer9*>(vb)),
                                                     static_cast<UINT>(offset), n, bytes))
    return 0;
  uint64_t h = 1469598103934665603ull;  // FNV-1a
  auto mix = [&](const void* p, size_t len) {
    for (size_t i = 0; i < len; ++i) h = (h ^ static_cast<const uint8_t*>(p)[i]) * 1099511628211ull;
  };
  mix(&numVertices, 4), mix(&primCount, 4), mix(&stride, 4), mix(bytes, n);
  return h ? h : 1;
}
void SavePrints(const std::vector<uint64_t>& keys) {
  LoadPrints();
  size_t added = 0;
  std::string out;
  for (uint64_t k : keys) {
    auto it = g_keyPrint.find(k);
    if (it == g_keyPrint.end() || !it->second || !g_samPrints.insert(it->second).second) continue;
    char b[24];
    snprintf(b, sizeof b, "%016llX\n", static_cast<unsigned long long>(it->second));
    out += b, ++added;
  }
  if (!added) return;
  FILE* f = nullptr;
  if (!_wfopen_s(&f, PrintsPath().c_str(), L"a") && f) fputs(out.c_str(), f), fclose(f);
  LOG_I("draw", "Sam's prints: %zu learned (%zu known) - later levels know him by them", added, g_samPrints.size());
}

// 8j (user: levels 2 and 3, and level 1 the second time, "the camera was pulled behind Sam" - his whole body shown, as none
// of his draws were found, or a wrong one was): "new when he appears" fails when the draws seen without him already hold
// his. Now he is told by his skeleton instead: his root bone at half scale for a few frames, and the skinned draws whose
// bone palette shrinks to half are his (no one else's bones change). Each draw's palette scale is averaged over a few
// frames at normal scale (phase 1) and at half (phase 2).
std::atomic<int> g_idPhase{0};
struct IdAcc {
  uint64_t key = 0;
  double ref = 0, probe = 0;
  int nr = 0, np = 0;
  int slots = 0;  // 8k: bone slots the draw wrote (logged with its ratio).
};
std::vector<IdAcc> g_id;
double PaletteScale() {  // The mean column length of the draw's bone slots' 3x3 parts (c36-c92), skipping empty slots.
  double sum = 0;
  int n = 0;
  const uint32_t used = g_slotsOfDraw ? g_slotsOfDraw : 0x7FFFFu;  // 8k: only the slots this draw wrote.
  for (int s = 0; s < 19; ++s) {
    if (!(used & (1u << s))) continue;
    for (int c = 0; c < 3; ++c) {
      const double l = std::sqrt(double(g_vsc[36 + 3 * s][c]) * g_vsc[36 + 3 * s][c] + double(g_vsc[37 + 3 * s][c]) * g_vsc[37 + 3 * s][c] +
                                 double(g_vsc[38 + 3 * s][c]) * g_vsc[38 + 3 * s][c]);
      if (l > 1e-4) sum += l, ++n;
    }
  }
  return n ? sum / n : 0;
}
void NoteIdDraw(uint64_t key) {
  const int phase = g_idPhase.load();
  const double s = PaletteScale();
  if (s <= 0) return;
  auto it = std::find_if(g_id.begin(), g_id.end(), [&](const IdAcc& a) { return a.key == key; });
  if (it == g_id.end()) g_id.push_back({key}), it = g_id.end() - 1;
  it->slots = __popcnt(g_slotsOfDraw);
  if (phase == 1) it->ref += s, ++it->nr;
  else it->probe += s, ++it->np;
}
// 8p (user: level 2 "still broken"; the log: after his prints missed he was hidden and "0 draws of his (of 34 seen without
// him)" - the frames drawn just after hiding him still had him, and went into what the level draws without him): the first
// few frames after he's hidden (or forgotten) aren't gathered.
int g_baselineSkip = 0;
void ForgetSamDraws() { g_baselineSkip = 12, g_keyPrint.clear(), g_printKeys.clear(), g_frameKeysPrinted.clear(), g_foundByPrint = false;
  g_hiddenVBs.clear(), g_hiddenKeys.clear(), g_hiddenShadowKeys.clear(), g_samVBs.clear(), g_samKeys.clear(), g_samScanFrames = -1, g_hiddenFrames = 0, g_samFound = -1; }

void SamSectionsOnPresent() {
  if (g_forgetPending.exchange(false)) ForgetSamDraws();
  MeshCaptureOnPresent();
  modelcap::OnPresent();  // 8h.
  managed::LogStats();     // 8k.
  if (!modelcap::Busy() && (!g_capVB.empty() || !g_capIB.empty())) g_capVB.clear(), g_capIB.clear();  // 8k: a capture's copies.
  g_samActive = body::ShowingSam();
  g_samWanted = g_samActive || mod::Cfg()->GetBool("body.sam_hands", false);
  g_shadowOn = mod::Cfg()->GetBool("diag.sam_shadow", false);
  g_sectionMask = static_cast<int>(mod::Cfg()->GetFloat("diag.sam_sections", -1));
  static double lastScan = -1;  // diag.sam_scan changed: scan each of his sections at its next draw.
  const double scanKey = mod::Cfg()->GetFloat("diag.sam_scan", 0);
  if (lastScan < 0) lastScan = scanKey;
  if (scanKey != lastScan) std::fill(std::begin(g_passes), std::end(g_passes), 0);
  if (scanKey != lastScan) lastScan = scanKey, g_scanPending = true, g_scanned = 0, LOG_I("draw", "scanning Sam's sections");
  else if (g_scanPending && g_scanned) g_scanPending = false;  // One frame of draws dumped.
  const bool shown = body::ShowingSam();
  if (shown && !g_samWasShown) g_samScanFrames = 0, g_samVBs.clear(), g_samKeys.clear(), g_samFound = -1, g_printKeys.clear(), g_foundByPrint = false;
  if (!shown) {
    // What the game view draws without Sam. 7n (user: turned his hands "off and back on and ... the guard model became
    // invisible"): this was the last frame only, and switched on from the debug menu that was a menu frame - so every
    // character in the level was "new" when he appeared, taken for his, and folded away. Now it's every buffer drawn in
    // the game view (stereo passes) while he's wanted and hidden, gathered from the switch on.
    if (!g_samWanted) {
      g_hiddenVBs.clear(), g_hiddenKeys.clear(), g_hiddenShadowKeys.clear(), g_hiddenFrames = 0;
    } else if (g_samWasShown || g_baselineSkip > 0) {
      if (g_samWasShown) g_baselineSkip = 12;  // Just hidden: the next frames may still have him.
      --g_baselineSkip;
    } else if (xr::Pass() >= 0 && !camera::ScreenContext()) {
      // 8h (user: "After going to a different mission sams model breaks and requires a full game restart"; the log: "0 draws
      // of his (of 38 seen without him)"): a mission's opening cinematic shows Sam - those frames were gathered as "without
      // him", so none of his draws were ever new. Only first-person gameplay frames (his body hidden) count now.
      ++g_hiddenFrames;
      for (void* vb : g_frameVBs)
        if (std::find(g_hiddenVBs.begin(), g_hiddenVBs.end(), vb) == g_hiddenVBs.end()) g_hiddenVBs.push_back(vb);
      for (uint64_t k : g_frameKeys)
        if (std::find(g_hiddenKeys.begin(), g_hiddenKeys.end(), k) == g_hiddenKeys.end()) g_hiddenKeys.push_back(k);
      for (uint64_t k : g_frameShadowKeys)
        if (std::find(g_hiddenShadowKeys.begin(), g_hiddenShadowKeys.end(), k) == g_hiddenShadowKeys.end()) g_hiddenShadowKeys.push_back(k);
    }
    g_samScanFrames = -1;
    if (g_samWasShown) g_samVBs.clear(), g_samKeys.clear();  // 6d: the copies stay (filled once, at level load).
  } else if (g_printMode && g_samScanFrames >= 0 && xr::Pass() >= 0) {
    // 8l: shown without a baseline - his draws are the ones whose prints are known (two frames of them gathered). None by
    // 12 frames (a new outfit; 8p: was 60 - his body showed whole for half a second, and a match comes in 3): none found, and
    // the body module looks for him the old way.
    for (uint64_t k : g_frameKeysPrinted)
      if (std::find(g_printKeys.begin(), g_printKeys.end(), k) == g_printKeys.end()) g_printKeys.push_back(k);
    ++g_samScanFrames;
    if (g_samScanFrames >= 3 && !g_printKeys.empty()) {
      g_samKeys = g_printKeys, g_samVBs.clear();
      for (uint64_t k : g_samKeys) {
        void* vb = reinterpret_cast<void*>(static_cast<uintptr_t>(k >> 32));
        if (std::find(g_samVBs.begin(), g_samVBs.end(), vb) == g_samVBs.end()) g_samVBs.push_back(vb);
      }
      g_foundByPrint = true, g_samFound = static_cast<int>(g_samKeys.size()), g_samScanFrames = -1;
      LOG_I("draw", "Sam known by his prints: %zu draws of his, %d frames after he was shown", g_samKeys.size(), 3);
    } else if (g_samScanFrames >= 12) {
      LOG_W("draw", "Sam's prints: none of his draws matched in 12 frames (a new outfit?) - looked for the old way");
      g_samFound = 0, g_samScanFrames = -1;
    }
  } else if (g_samScanFrames >= 0 && xr::Pass() >= 0 && ++g_samScanFrames >= 4) {  // A few frames in: his buffers are the new ones.
    // 8i (user: level 1 -> 2, "model broke entirely and I couldn't see Sam's hands"; the log: "0 draws of his" again and
    // again, each retry hiding him again): on level 2 his body wasn't drawn yet 4 frames after being shown. Until up to 90
    // frames in, a frame with nothing new is passed over (only the first frame with new draws is taken, so a guard
    // walking into view later isn't taken for him).
    bool any = false;
    for (uint64_t k : g_frameKeys)
      if (std::find(g_hiddenKeys.begin(), g_hiddenKeys.end(), k) == g_hiddenKeys.end()) { any = true; break; }
    if (!any && g_samScanFrames < 90) {
      g_samWasShown = shown;
      g_frameVBs.clear(), g_frameVBSet.clear(), g_frameKeys.clear(), g_frameShadowKeys.clear();
      return;
    }
    if (g_samScanFrames > 4) LOG_I("draw", "Sam's draws first seen %d frames after he was shown", g_samScanFrames);
    for (void* vb : g_frameVBs)
      if (std::find(g_hiddenVBs.begin(), g_hiddenVBs.end(), vb) == g_hiddenVBs.end() &&
          std::find(g_samVBs.begin(), g_samVBs.end(), vb) == g_samVBs.end())
        g_samVBs.push_back(vb);
    for (uint64_t k : g_frameKeys)  // 7r: and the draws within them that are new.
      if (std::find(g_hiddenKeys.begin(), g_hiddenKeys.end(), k) == g_hiddenKeys.end() && std::find(g_samKeys.begin(), g_samKeys.end(), k) == g_samKeys.end())
        g_samKeys.push_back(k);
    size_t inShadow = 0;  // 8j: of his, how many the shadow map drew while he was hidden.
    for (uint64_t k : g_samKeys)
      if (std::find(g_hiddenShadowKeys.begin(), g_hiddenShadowKeys.end(), k) != g_hiddenShadowKeys.end()) ++inShadow;
    LOG_I("draw", "Sam's sections: %zu vertex buffers, %zu draws of his (of %zu skinned draws seen without him, over %d frames; %zu of his "
          "were drawn into the shadow map while he was hidden, of %zu skinned shadow draws)", g_samVBs.size(), g_samKeys.size(),
          g_hiddenKeys.size(), g_hiddenFrames.load(), inShadow, g_hiddenShadowKeys.size());
    g_samFound = static_cast<int>(g_samKeys.size());
    g_samScanFrames = -1;
  }
  g_samWasShown = shown;
  g_frameVBs.clear(), g_frameVBSet.clear(), g_frameKeys.clear(), g_frameShadowKeys.clear(), g_frameKeysPrinted.clear();
  // 9b (user: "optimize the game ... having a hard time hitting the current 80 fps cap"): the next frame's buffers and
  // skinned draws are gathered only while they're used - him hidden (what's drawn without him) or just shown and being
  // found; with his hands shown and known (all of play) every draw paid for a search through the frame's buffers.
  g_samGather = g_samWanted && (!shown || g_samScanFrames >= 0);
}

// 8b (user: "on the wrist take the HUD sliders for light and sound and put that on the wrist like a watch and when you
// click right stick in it pulls up the menu where you can select weapons and alternate fire options like if you held
// the ctrl key"): the game's HUD draws, skipped in the headset view (7i), are drawn in the left eye pass into a hidden
// back-buffer-sized texture instead; xr_session copies its meters' corner onto the watch and the quick inventory onto
// the wrist menu. Cleared once a frame.
IDirect3DTexture9* g_hudTex = nullptr;
IDirect3DSurface9* g_hudSurf = nullptr;
IDirect3DSurface9* g_curRT0 = nullptr;  // Render target 0 as last set (not held).
D3DVIEWPORT9 g_lastVP{};
RECT g_lastScissor{};
bool g_haveVP = false, g_haveScissor = false;
unsigned g_hudSerial = 0;
std::atomic<bool> g_hudDrawn{false};
// 2026-12-08 (user: "when I click exit it doesn't go back to the VR screen"): the objectives screen (OPSAT) is drawn
// with the HUD - its draws a frame rise while it's up and fall back when the game closes it, whatever closed it.
unsigned g_hudDrawsThisFrame = 0;
std::atomic<unsigned> g_hudDrawsLastFrame{0};
void ReleaseHud() {
  if (g_hudSurf) g_hudSurf->Release(), g_hudSurf = nullptr;
  if (g_hudTex) g_hudTex->Release(), g_hudTex = nullptr;
}
bool DrawHudToTexture(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex, UINT numVertices, UINT startIndex, UINT primCount);
void ShadowDrawNote();  // 7z, below: the shadow-pass recon.
bool InShadowMap();     // 8f, below: render target 0 is the game's shadow map.
HRESULT HookDIPInner(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex, UINT numVertices,
                                  UINT startIndex, UINT primCount) {
  if (g_slotsWritten) g_slotsOfDraw = g_slotsWritten, g_slotsWritten = 0;  // 8k: else the palette is the last draw's, unchanged.
  ShadowDrawNote();
  if (g_capState == 2) CaptureDraw(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount);  // 7f.
  if (modelcap::Recording() && xr::Pass() == 0 && g_curVB && !InShadowMap()) {  // 8h: the hand editor's model capture.
    // 8k: a draw from a dynamic buffer (refilled each frame) moves about in it - known by its sizes, not its place.
    D3DVERTEXBUFFER_DESC vdk{};
    static_cast<IDirect3DVertexBuffer9*>(g_curVB)->GetDesc(&vdk);
    const uint64_t key = (vdk.Usage & D3DUSAGE_DYNAMIC) ? modelcap::DrawKeyOf(g_curVB, -static_cast<int>(numVertices), 0xFFFFFFFFu, primCount)
                                                         : modelcap::DrawKeyOf(g_curVB, baseVertex, startIndex, primCount);
    modelcap::NoteDraw(key);
    modelcap::RawDraw d;
    if (modelcap::WantsDraw(key) && ReadDraw(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount, d)) {
      if (g_curStride == 36) {  // A skinned character (a guard): his palette as drawn, and where palette space is.
        float mvp[4][4];
        memcpy(mvp, g_vsc[8], sizeof mvp);
        memcpy(d.palette, g_vsc[36], sizeof d.palette);
        d.skinned = handpal::PaletteToWorld(mvp, xr::Pass(), d.worldFromPalette);
      }
      d.key = key, modelcap::AddItemDraw(std::move(d));
    }
  }
  const bool quads = g_c24Quads;
  g_c24Quads = false;
  if (g_curStride == 4 && g_curVS && g_curVS == g_hudVS && xr::Pass() <= 0) ++g_hudDrawsThisFrame;
  if (g_hideHud && g_curStride == 4 && xr::Pass() >= 0) {  // 7i: the game's HUD isn't drawn into the headset view.
    if (!g_hudVS && quads && g_curVS) g_hudVS = g_curVS, LOG_I("draw", "the game's HUD: vertex shader %p (its draws skipped in the headset view)", g_curVS);
    if (g_curVS && g_curVS == g_hudVS) {
      if (xr::Pass() == 0 && mod::Cfg()->GetBool("hud.capture", true)) DrawHudToTexture(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount);
      return D3D_OK;
    }
  }
  // 6z: the buffer bookkeeping only while his body is shown or about to be (Sam's hands); otherwise every draw paid
  // for a search through the frame's buffers.
  // 8j (user: Sam's body never showed on levels 2, 4 and 6; the log: "0 draws of his (of 23-49 skinned draws seen without
  // him)", over and over): the game still draws him into its shadow map while he's hidden, so his draws were among those
  // "seen without him" and never new. Only the view's own draws count; the shadow map's are kept apart (logged).
  const bool shadow = InShadowMap();
  if (g_samGather && g_curVB && !shadow && g_frameVBSet.insert(g_curVB).second)  // 9b: only while needed; a set, not a search
    g_frameVBs.push_back(g_curVB);
  if (g_samWanted && g_curVB && g_curStride == 36 && (g_samGather || g_idPhase.load())) {  // 7r: each skinned draw too (9b: while needed).
    const uint64_t k = DrawKey(g_curVB, minIndex);
    auto& keys = shadow ? g_frameShadowKeys : g_frameKeys;
    if (std::find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(k);
    if (!shadow && g_idPhase.load() && xr::Pass() >= 0) NoteIdDraw(k);  // 8j.
    if (!shadow && g_samActive && xr::Pass() == 0) {  // 8l: its print (once per draw key), and whether it's one of his.
      auto it = g_keyPrint.find(k);
      if (it == g_keyPrint.end())
        it = g_keyPrint.emplace(k, PrintOf(g_curVB, g_curOffset + size_t(UINT(baseVertex) + minIndex) * g_curStride, numVertices, primCount, g_curStride)).first;
      if (g_printMode && it->second && g_samPrints.count(it->second) &&
          std::find(g_frameKeysPrinted.begin(), g_frameKeysPrinted.end(), k) == g_frameKeysPrinted.end())
        g_frameKeysPrinted.push_back(k);
    }
  }
  if (g_samActive && !g_samVBs.empty()) {
    const int section = SamSection(g_curVB);
    const int mask = g_sectionMask;
    if (section >= 0) {
      static DWORD lastLog[32] = {};
      if (section < 32 && GetTickCount() - lastLog[section] > 5000)
        lastLog[section] = GetTickCount(), LOG_D("draw", "Sam section %d: %u verts, tex0 %p", section, numVertices, g_curTex0);
      // 6d: one whole frame, every pass of every section dumped (DumpSamPass).
      if (g_scanPending && section < 32 && g_passes[section] < 8) {
        DumpSamPass(section, g_passes[section]++, baseVertex, minIndex, numVertices);
        g_scanned |= 1u << section;
      }
      if (mask >= 0 && !(mask & (1 << section))) return D3D_OK;  // Not one of the sections being shown.
      // 8f (user: "the light source was showing a massive shadow of my hands when it shouldn't have"): into the shadow
      // map his whole body went in the game's pose (the hands-only edit is for the eyes' view), so a near lamp threw a
      // huge body-and-arms shadow. His skinned draws are left out of the shadow map (body.cast_shadow to keep them).
      if (g_curStride == 36 && InShadowMap() && IsSamDraw(g_curVB, minIndex) && !mod::Cfg()->GetBool("body.cast_shadow", false)) return D3D_OK;
      // 6h: his skinned body (the stride-36 buffer): its bone palette (c36, 19 slots) edited for this draw, so only his
      // hands show, at the controllers (body/hand_palette). The game's values go back after the draw.
      if (g_curStride == 36 && g_origSetVSConstF && IsSamDraw(g_curVB, minIndex)) {  // 7r: his draws only, not the guards'.
        float regs[57][4], original[57][4];
        memcpy(original, g_vsc[36], sizeof original);
        memcpy(regs, original, sizeof regs);
        float mvp[4][4];
        memcpy(mvp, g_vsc[8], sizeof mvp);  // c8-c11: palette space -> clip (6n).
        if (handpal::EditPalette(minIndex, xr::Pass(), regs, mvp, g_presentSerial)) {
          if (modelcap::WantsHands() && xr::Pass() == 0) {  // 8h: his hands as drawn, for the hand editor.
            modelcap::RawDraw d;
            if (handpal::LastExport(d.hand) && ReadDraw(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount, d))
              d.key = minIndex, modelcap::AddHandDraw(std::move(d));
          }
          g_origSetVSConstF(dev, 36, &regs[0][0], 57);
          // 9b (user: "Any level that loads different hands I want these hands on it"): the saved gloves, where this
          // level's differ (gloveswap: looked at once per draw, saved when asked).
          const int pass = xr::Pass();
          if (gloveswap::WantsDraw(minIndex, pass)) {
            modelcap::RawDraw gd;
            if (ReadDraw(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount, gd)) gloveswap::TakeDraw(dev, minIndex, pass, gd);
          }
          const HRESULT hr = gloveswap::Draw(dev, minIndex, pass, g_origDIP) ? D3D_OK : g_origDIP(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount);
          g_origSetVSConstF(dev, 36, &original[0][0], 57);
          return hr;
        }
      }
    }
  }
  if (g_captureFrames > 0) {
    LOG_I("draw", "#%u type %d prims %u verts %u base %d min %u start %u | VS %p VB %p stride %u tex0 %p | consts%s", g_captureDraw++,
          type, primCount, numVertices, baseVertex, minIndex, startIndex, g_curVS, g_curVB, g_curStride, g_curTex0,
          g_constsSinceDraw.empty() ? " -" : g_constsSinceDraw.c_str());
    g_constsSinceDraw.clear();
  }
  return g_origDIP(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount);
}
// 9b (user: "something in level 3 is causing the framerate to tank"; the log: the game's frame 7 -> 10-13 ms looking at a
// lit building, the mod's own logic 0.3 ms): what the game draws, counted per Present - each eye's draws, the shadow map's,
// texture binds, render target switches - with the time spent in the draw calls (the game's Direct3D work, the mod's on
// top), logged every 10 s so a slow spot shows what grew there. (The processor's cycle counter: a few ns a draw.)
struct DrawStats {
  uint32_t draws[3] = {}, shadow = 0;
  uint64_t cycles = 0;
} g_ds;
HRESULT STDMETHODCALLTYPE HookDIP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex, UINT numVertices,
                                  UINT startIndex, UINT primCount) {
  const uint64_t c0 = __rdtsc();
  const int p = xr::Pass();
  ++g_ds.draws[p == 0 ? 0 : p == 1 ? 1 : 2];
  if (InShadowMap()) ++g_ds.shadow;
  const HRESULT hr = HookDIPInner(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount);
  g_ds.cycles += __rdtsc() - c0;
  return hr;
}

// 7h (user: "When the player pulls out a gun the default game aim reticle comes up, get rid of that"): the reticle is
// drawn by the game's own HUD code (no script switch for it), so the draws are logged once with a gun raised to find
// it. The HUD may use non-indexed or user-pointer draws, logged here too (with the first vertex: screen position for
// pre-transformed 2D) - only while a capture runs; otherwise straight through.
constexpr int kSlotDrawPrimitive = 81, kSlotDrawPrimitiveUP = 83;
using DrawPrimitive_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
using DrawPrimitiveUP_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
DrawPrimitive_t g_origDP = nullptr;
DrawPrimitiveUP_t g_origDPUP = nullptr;

std::string Fvf(IDirect3DDevice9* dev) {
  DWORD fvf = 0;
  dev->GetFVF(&fvf);
  char b[24];
  snprintf(b, sizeof b, "fvf %lX", fvf);
  return b;
}
const void* RhwScaled(D3DPRIMITIVETYPE type, UINT primCount, const void* data, UINT stride);  // 7x, below.
void NoteBufferRhw();                                                                     // 7x, below.
HRESULT STDMETHODCALLTYPE HookDP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT start, UINT primCount) {
  NoteBufferRhw();
  if (g_captureFrames > 0)
    LOG_I("draw", "#%u DrawPrimitive type %d prims %u start %u | VS %p VB %p stride %u tex0 %p %s", g_captureDraw++, type, primCount, start,
          g_curVS, g_curVB, g_curStride, g_curTex0, Fvf(dev).c_str());
  return g_origDP(dev, type, start, primCount);
}
HRESULT STDMETHODCALLTYPE HookDPUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT primCount, const void* data, UINT stride) {
  if (g_captureFrames > 0) {
    const float* f = static_cast<const float*>(data);
    LOG_I("draw", "#%u DrawPrimitiveUP type %d prims %u stride %u | VS %p tex0 %p %s | v0 (%.1f, %.1f, %.3f, %.3f)", g_captureDraw++, type,
          primCount, stride, g_curVS, g_curTex0, Fvf(dev).c_str(), f && stride >= 16 ? f[0] : 0.f, f && stride >= 16 ? f[1] : 0.f,
          f && stride >= 16 ? f[2] : 0.f, f && stride >= 16 ? f[3] : 0.f);
  }
  return g_origDPUP(dev, type, primCount, RhwScaled(type, primCount, data, stride), stride);
}

void DrawCaptureOnPresent() {
  static double lastKey = -1;
  const double key = mod::Cfg()->GetFloat("diag.draw_capture", 0);
  if (lastKey < 0) lastKey = key;  // First Present: remember the value, don't capture.
  if (key != lastKey || g_captureRequested) {
    lastKey = key;
    g_captureFrames = 3;  // This Present ends the current frame; the next two are logged.
    g_captureDraw = 0;
    LOG_I("draw", "draw capture %s: the next two frames", g_captureRequested ? "(asked for by the mod)" : "(diag.draw_capture)");
    g_captureRequested = false;
  } else if (g_captureFrames > 0) {
    --g_captureFrames;
    if (g_captureFrames > 0) LOG_I("draw", "--- frame end (%u draws)", g_captureDraw), g_captureDraw = 0;
  }
}

// 8k (user: after an alt-tab Sam's body showed and the pause menu was stuck under "Caching SM 3.0 shaders"): a 9Ex device
// answers Present and TestCooperativeLevel with S_PRESENT_OCCLUDED while the window is covered (alt-tab) - success codes
// the game never saw from plain D3D9, and it took them for a lost device: made its device again (Sam found afresh, shaders
// cached again). They're D3D_OK to the game.
HRESULT Ex9Status(HRESULT hr, const char* what) {
  if (managed::Active() && (hr == S_PRESENT_OCCLUDED || hr == S_PRESENT_MODE_CHANGED)) {
    static int logs = 0;
    if (logs++ < 4) LOG_I("d3d9", "%s: 9Ex status 0x%08lX (window covered) passed on as D3D_OK", what, hr);
    return D3D_OK;
  }
  return hr;
}
using TestCoop_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*);
constexpr int kSlotTestCooperativeLevel = 3;
TestCoop_t g_origTestCoop = nullptr;
HRESULT STDMETHODCALLTYPE HookTestCoop(IDirect3DDevice9* dev) { return Ex9Status(g_origTestCoop(dev), "TestCooperativeLevel"); }

HRESULT STDMETHODCALLTYPE HookPresent(IDirect3DDevice9* dev, const RECT* src, const RECT* dst, HWND wnd,
                                      const RGNDATA* dirty) {
  g_device = dev;
  ++g_presentSerial;
  g_hudDrawsLastFrame = g_hudDrawsThisFrame, g_hudDrawsThisFrame = 0;
  unsigned frame = ++g_frames;
  if (g_logPresentStack.exchange(false)) stack::LogCallers("Present", stack::CurrentEsp());
  if (frame == 1) {
    LOG_I("d3d9", "first Present");
    mod::ReportFirstPresent(g_width, g_height);
  }
  DWORD now = GetTickCount();
  ++g_fpsFrames;
  if (now - g_fpsTick >= 10000) {
    LOG_D("perf", "%.1f fps over the last %.1f s", g_fpsFrames * 1000.0 / (now - g_fpsTick), (now - g_fpsTick) / 1000.0);
    LOG_D("proj", "SetTransform calls so far: view %u, projection %u", g_transformCalls[D3DTS_VIEW].load(),
          g_transformCalls[D3DTS_PROJECTION].load());
    {  // 9b: DrawStats - per Present, over these 10 s (the cycle counter's rate measured against the clock each time).
      static uint64_t lastTsc = 0;
      static LARGE_INTEGER lastQpc{}, freq{};
      if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
      LARGE_INTEGER q;
      QueryPerformanceCounter(&q);
      const uint64_t tsc = __rdtsc();
      const double ms = lastQpc.QuadPart ? (q.QuadPart - lastQpc.QuadPart) * 1000.0 / freq.QuadPart : 0;
      const double tscPerMs = ms > 0 ? double(tsc - lastTsc) / ms : 0;
      const double n = g_fpsFrames ? double(g_fpsFrames) : 1.0;
      if (tscPerMs > 0)
        LOG_I("perf", "per Present: %.0f draws (left eye %.0f, right eye %.0f, other %.0f), %.0f into the shadow map, %.0f texture binds, "
              "%.0f render target switches; the draw calls took %.2f ms, Present (to the headset, waiting on the GPU) %.2f ms",
              (g_ds.draws[0] + g_ds.draws[1] + g_ds.draws[2]) / n, g_ds.draws[0] / n, g_ds.draws[1] / n, g_ds.draws[2] / n, g_ds.shadow / n,
              g_drawStatTex / n, g_drawStatRT / n, g_ds.cycles / tscPerMs / n, g_presentCycles / tscPerMs / n);
      lastTsc = tsc, lastQpc = q, g_ds = {}, g_drawStatTex = g_drawStatRT = 0, g_presentCycles = 0;
    }
    {  // 9b (the out-of-memory crash): how much of the game's 32-bit address space is in use, so a leak shows long before it's fatal.
      MEMORYSTATUSEX ms{sizeof ms};
      if (GlobalMemoryStatusEx(&ms))
        LOG_I("perf", "memory: %.0f of %.0f MB of the game's address space in use (%u graphics devices made)",
              (ms.ullTotalVirtual - ms.ullAvailVirtual) / 1048576.0, ms.ullTotalVirtual / 1048576.0, g_deviceGen.load());
    }
    g_fpsTick = now;
    g_fpsFrames = 0;
  }
  // Hands the finished frame to the headset, then paces to the headset's clock. In stereo, the
  // left-eye pass is headset-only: its Present is swallowed so the monitor shows the right eye.
  DrawCaptureOnPresent();
  // 8i (user: the EEV "with the HUD being available too"): the EEV's screen is the game's HUD - drawn in the headset view
  // while it's up.
  g_hideHud = mod::Cfg()->GetBool("ui.hide_game_hud", true) && !camera::HudInView();
  SamSectionsOnPresent();
  // 9b (user: "games having a hard time reaching the 90hz refresh rate"): the time spent here - handing the frame to the
  // headset and the game's own Present - is mostly waiting for the graphics card when it's the slower part (logged with
  // DrawStats): a large share says the GPU limits the rate, a small one the processor.
  const uint64_t c0 = __rdtsc();
  if (xr::OnPresent(dev)) return g_presentCycles += __rdtsc() - c0, D3D_OK;
  const HRESULT hr = Ex9Status(g_origPresent(dev, src, dst, wnd, dirty), "Present");
  g_presentCycles += __rdtsc() - c0;
  return hr;

}

// --- 7s (user: "stop the in game resolution being tied to monitor resolution and only go off of Steam VR
// resolution"). The game renders at its window's size, which the widescreen fix ties to the desktop (patching its ini
// never stuck). So with vr.render_resolution "headset" the device's back buffer is made the headset's width
// (OpenXR's recommended size, remembered in vr.headset_width/height for the next launch's first device), in the
// window's shape, whatever the window is; and every viewport and scissor the game sets on the back buffer (in its
// window's pixels) is scaled up to it. Render targets of the game's own (shadows, effects) keep their sizes. Present
// scales the bigger image down into the window on the monitor.
using SetViewport_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*);
using SetScissorRect_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*);
using SetRenderTarget_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
constexpr int kSlotSetRenderTarget = 37, kSlotSetViewport = 47, kSlotSetScissorRect = 75;
SetViewport_t g_origSetViewport = nullptr;
SetScissorRect_t g_origSetScissor = nullptr;
SetRenderTarget_t g_origSetRT = nullptr;
double g_scaleX = 1, g_scaleY = 1;  // Back buffer / window, while the headset's size is in use.
void* g_backBuffer = nullptr;       // The back buffer surface (compared, never used).
bool g_rtIsBack = true;             // Render target 0 is the back buffer.
bool g_rtShadow = false;            // 7z: render target 0 is the game's (enlarged) shadow map.
bool g_rtShadowAny = false;         // 9c: render target 0 is a shadow map of any size (the widescreen fix's too).
bool InShadowMap() { return g_rtShadowAny; }
UINT g_rtW = 0, g_rtH = 0;           // 7z: render target 0's size.

// 7z shadow recon (user: "notice how the shadows aren't consistent when I move my head around"): each shadow-map
// render's vertex shader constants c0-c31 at its first draw (the light's projection is among them), compared frame to
// frame per eye and per render, split by whether that eye's camera moved. Constants that change only while the camera
// moves mean the game fits the shadow to the camera (and the fix is to steady that fit); none changing means the maps
// are steady and the shimmer is in how they're applied. Logged every 10 s.
struct ShadowPassRec {
  unsigned serial = 0;
  int idx = -1;
  bool want = false;
  float cur[16][32][4], prev[16][32][4];
  int curN = 0, prevN = 0;
  double loc[3] = {0, 0, 0};
  int32_t rot[3] = {0, 0, 0};
  bool haveCam = false;
};
ShadowPassRec g_sp[2];
struct ShadowStats {
  unsigned frames = 0, still = 0, moving = 0, rendersSum = 0;
  unsigned changedStill[32] = {}, changedMoving[32] = {};
} g_shs;
void ShadowFinishFrame(ShadowPassRec& r, int pass) {
  double loc[3];
  int32_t rot[3];
  const bool cam = camera::EyeCamera(pass, loc, rot);
  if (r.haveCam && cam && r.prevN > 0 && r.curN > 0) {
    const double moved = std::sqrt((loc[0] - r.loc[0]) * (loc[0] - r.loc[0]) + (loc[1] - r.loc[1]) * (loc[1] - r.loc[1]) + (loc[2] - r.loc[2]) * (loc[2] - r.loc[2]));
    const int turned = std::abs(rot[0] - r.rot[0]) + std::abs(rot[1] - r.rot[1]);
    const bool moving = moved > 0.05 || turned > 4;
    ++g_shs.frames, ++(moving ? g_shs.moving : g_shs.still), g_shs.rendersSum += r.curN;
    for (int i = 0; i < std::min(r.curN, r.prevN); ++i)
      for (int c = 0; c < 32; ++c) {
        bool changed = false;
        for (int e = 0; e < 4 && !changed; ++e) changed = std::fabs(r.cur[i][c][e] - r.prev[i][c][e]) > 1e-4f * (1.f + std::fabs(r.cur[i][c][e]));
        if (changed) ++(moving ? g_shs.changedMoving[c] : g_shs.changedStill[c]);
      }
  }
  memcpy(r.prev, r.cur, sizeof r.prev);
  r.prevN = r.curN, r.curN = 0;
  if (cam) memcpy(r.loc, loc, sizeof loc), memcpy(r.rot, rot, sizeof rot), r.haveCam = true;
  static DWORD lastLog = 0;
  if (GetTickCount() - lastLog > 10000 && g_shs.frames > 0) {
    lastLog = GetTickCount();
    std::string regs;
    for (int c = 0; c < 32; ++c)
      if (g_shs.changedStill[c] || g_shs.changedMoving[c]) regs += " c" + std::to_string(c) + " " + std::to_string(g_shs.changedStill[c]) + "/" + std::to_string(g_shs.changedMoving[c]);
    LOG_I("shadow", "shadow maps: %u frames (camera still %u, moving %u), %.1f renders a frame; constants changing (still/moving):%s", g_shs.frames, g_shs.still,
          g_shs.moving, double(g_shs.rendersSum) / g_shs.frames, regs.empty() ? " none" : regs.c_str());
    if (r.prevN > 0) {
      const float(*m)[4] = r.prev[0];
      LOG_I("shadow", "  render 0 now: c8 (%.4f %.4f %.4f %.4f) c9 (%.4f %.4f %.4f %.4f) c10 (%.4f %.4f %.4f %.4f) c11 (%.4f %.4f %.4f %.4f)", m[8][0], m[8][1],
            m[8][2], m[8][3], m[9][0], m[9][1], m[9][2], m[9][3], m[10][0], m[10][1], m[10][2], m[10][3], m[11][0], m[11][1], m[11][2], m[11][3]);
    }
    g_shs = {};
  }
}
void ShadowRTBound() {
  const int pass = xr::Pass();
  if (pass < 0 || pass > 1) return;
  ShadowPassRec& r = g_sp[pass];
  const unsigned serial = g_presentSerial;
  if (serial != r.serial) ShadowFinishFrame(r, pass), r.serial = serial;
  if (r.curN < 16) r.idx = r.curN++, r.want = true;
}
void ShadowDrawNote() {
  const int pass = xr::Pass();
  if (!g_rtShadow || pass < 0 || pass > 1) return;
  ShadowPassRec& r = g_sp[pass];
  if (!r.want || r.idx < 0) return;
  memcpy(r.cur[r.idx], g_vsc, sizeof r.cur[r.idx]);
  r.want = false;
}
int g_shadowScale = 1;              // 7z: its size over the game's 512 (render.shadow_map_scale).
constexpr UINT kShadowSize = 512;
unsigned g_gameW = 0, g_gameH = 0;  // 7x: the size the game asked for (the window's), while the headset's is in use.

// The headset's size for a back buffer meant to be winW x winH (0 = its window's client size): changes pp in place.
void HeadsetSize(D3DPRESENT_PARAMETERS* pp, HWND wnd, const char* what) {
  g_scaleX = g_scaleY = 1;
  auto cfg = mod::Cfg();
  if (!pp || !pp->Windowed || cfg->GetEnum("vr.render_resolution", "game") != "headset") return;
  const int hw = static_cast<int>(cfg->GetFloat("vr.headset_width", 0));
  // 8k (user: on level 2 "the game seemed to keep alt tabbing until it crashed"; the log: after a device made again it asked
  // for a 2644x1486 device - the headset size the mod gave the last one, read back by the game - and crashed in its own
  // code straight after): the size of the last device the mod enlarged is taken as the game's own size again.
  if (g_gameW && pp->BackBufferWidth == g_width && pp->BackBufferHeight == g_height && (g_width != g_gameW || g_height != g_gameH)) {
    LOG_W("d3d9", "%s: the game asked for %ux%u, the last headset-sized device - its own %ux%u used", what, pp->BackBufferWidth, pp->BackBufferHeight,
          g_gameW, g_gameH);
    pp->BackBufferWidth = g_gameW, pp->BackBufferHeight = g_gameH;
  }
  // 2026-12-08 (the log: after the game was in the background during a load, it made its device again at 2560x1440 - its
  // window's size - instead of the 1920x1440 it started at; the picture went 16:9: a wider view, the "lost depth", and
  // the HUD laid out for another shape). KeepWindowSize holds the window, not the device: the game's device keeps the
  // size of its first in-game one (vr.keep_window_size), as the widescreen fix set it up.
  static UINT firstW = 0, firstH = 0;
  if (pp->BackBufferWidth >= 320 && pp->BackBufferHeight >= 240) {
    if (!firstW) {
      firstW = pp->BackBufferWidth, firstH = pp->BackBufferHeight;
    } else if ((pp->BackBufferWidth != firstW || pp->BackBufferHeight != firstH) && cfg->GetBool("vr.keep_window_size", true)) {
      LOG_W("d3d9", "%s: the game asked for %ux%u - held at %ux%u, the size it started at", what, pp->BackBufferWidth, pp->BackBufferHeight, firstW, firstH);
      pp->BackBufferWidth = firstW, pp->BackBufferHeight = firstH;
    }
  }
  const UINT winW = pp->BackBufferWidth, winH = pp->BackBufferHeight;  // 0 x 0: the start-up probe device, left alone.
  (void)wnd;
  if (hw <= 0 || winW < 320 || winH < 240) return;  // Not known yet (the first launch), or the start-up dummy device.
  // 8g (user: the light haze went only with the game's anti-aliasing off - "any potential work arounds?"): supersampling
  // instead - the game draws vr.supersample times the headset's width (and height), and the copy to the headset scales
  // it down, which smooths the edges the way anti-aliasing did, without the game's multisampling (the haze).
  const double ss = std::clamp(cfg->GetFloat("vr.supersample", 1.0), 1.0, 2.0);
  // 9b (the squarer picture, vr.square_picture): the height is what a 16:9 picture of the headset's width had, whatever the
  // game's shape - the same detail per degree over the same height - and the width follows the game's shape (a 4:3 game:
  // 1982 x 1486 instead of 2644 x 1486, a quarter fewer pixels and a narrower view to fill).
  const UINT h = static_cast<UINT>(std::lround(hw * ss * 9.0 / 16.0)) & ~1u, w = static_cast<UINT>(std::lround(double(h) * winW / winH)) & ~1u;
  pp->BackBufferWidth = w, pp->BackBufferHeight = h;
  g_scaleX = double(w) / winW, g_scaleY = double(h) / winH;
  g_gameW = winW, g_gameH = winH;  // 7x.
  LOG_I("d3d9", "%s: the headset's resolution - back buffer %ux%u for a %ux%u window (x%.3f)", what, w, h, winW, winH, g_scaleX);
}

// 9d (user's clip: "the HUD breaking from alt tabbing"; the log: the game started at 1920x1440 - the widescreen fix's ResX/
// ResY, its borderless window - and after an alt-tab made its device again at 2560x1440, the monitor's size, so its HUD came
// out laid out for another shape and the wrist's pieces were cut wrong). The game window keeps the size it had when the
// game first made its in-game device: a later resize (WM_WINDOWPOSCHANGING) is held to it (vr.keep_window_size).
WNDPROC g_keepPrevProc = nullptr;
HWND g_keepWnd = nullptr;
int g_keepW = 0, g_keepH = 0;
LRESULT CALLBACK KeepSizeProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_WINDOWPOSCHANGING && lp && g_keepW > 0 && mod::Cfg()->GetBool("vr.keep_window_size", true)) {
    auto* p = reinterpret_cast<WINDOWPOS*>(lp);
    if (!(p->flags & SWP_NOSIZE) && (p->cx != g_keepW || p->cy != g_keepH) && p->cx > 0 && p->cy > 0) {
      static int told = 0;
      if (told++ < 5) LOG_I("d3d9", "game window resize to %dx%d held at %dx%d (the size it started the game at)", p->cx, p->cy, g_keepW, g_keepH);
      p->cx = g_keepW, p->cy = g_keepH;
    }
  }
  return g_keepPrevProc ? CallWindowProcW(g_keepPrevProc, wnd, msg, wp, lp) : DefWindowProcW(wnd, msg, wp, lp);
}
void KeepWindowSize(HWND wnd, UINT gameW, UINT gameH) {
  if (!wnd || gameW < 320 || gameH < 240 || !mod::Cfg()->GetBool("vr.keep_window_size", true)) return;
  if (g_keepWnd == wnd) return;  // Kept already (its first in-game size).
  RECT r{};
  if (!GetWindowRect(wnd, &r) || r.right - r.left < 320) return;
  g_keepW = r.right - r.left, g_keepH = r.bottom - r.top;
  g_keepPrevProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(wnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&KeepSizeProc)));
  g_keepWnd = g_keepPrevProc ? wnd : nullptr;
  LOG_I("d3d9", "game window kept at %dx%d from now on (device %ux%u)%s", g_keepW, g_keepH, gameW, gameH, g_keepWnd ? "" : " - FAILED to watch it");
}

void RememberBackBuffer(IDirect3DDevice9* dev) {
  IDirect3DSurface9* bb = nullptr;
  g_backBuffer = nullptr, g_rtIsBack = true;
  if (dev && SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) g_backBuffer = bb, bb->Release();
  g_rtW = g_width, g_rtH = g_height;  // 7z.
}

// 8b: viewports and scissors as last given to the device (restored after a HUD draw into the hidden texture).
HRESULT SetVPTracked(IDirect3DDevice9* dev, const D3DVIEWPORT9* vp) {
  if (vp) g_lastVP = *vp, g_haveVP = true;
  return g_origSetViewport(dev, vp);
}
HRESULT SetScTracked(IDirect3DDevice9* dev, const RECT* r) {
  if (r) g_lastScissor = *r, g_haveScissor = true;
  return g_origSetScissor(dev, r);
}
bool DrawHudToTexture(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex, UINT numVertices, UINT startIndex, UINT primCount) {
  if (!g_origSetRT || !g_curRT0) return false;
  if (!g_hudTex) {
    if (FAILED(dev->CreateTexture(g_width, g_height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_hudTex, nullptr)) ||
        FAILED(g_hudTex->GetSurfaceLevel(0, &g_hudSurf))) {
      static bool warned = false;
      if (!warned) warned = true, LOG_W("d3d9", "HUD texture %ux%u: couldn't be made", g_width, g_height);
      ReleaseHud();
      return false;
    }
    LOG_I("d3d9", "HUD drawn into a %ux%u texture for the wrist", g_width, g_height);
  }
  IDirect3DSurface9* prev = g_curRT0;
  const HRESULT rtHr = g_origSetRT(dev, 0, g_hudSurf);
  if (FAILED(rtHr)) {
    static int logs = 0;
    if (logs++ < 5) LOG_W("d3d9", "HUD texture: SetRenderTarget refused (0x%08lX)", rtHr);
    return false;
  }
  // 8c (user: "There are now grey boxes on the wrists but neither show either HUDs"; the saved picture was all zero):
  // the HUD is drawn over the whole screen, so its texture gets the whole texture as viewport and scissor - the last ones
  // set could be a small post-effect target's (night vision...), which put the HUD in a corner, or nowhere.
  const D3DVIEWPORT9 full{0, 0, g_width, g_height, 0.f, 1.f};
  const RECT fullRect{0, 0, static_cast<LONG>(g_width), static_cast<LONG>(g_height)};
  g_origSetViewport(dev, &full);
  g_origSetScissor(dev, &fullRect);
  // 8c (the texture stayed empty with thousands of HUD draws a second): no depth buffer for these draws - the one bound
  // may not match the texture's size (the draw is refused) or hold the scene's depths (the HUD fails the test).
  IDirect3DSurface9* depth = nullptr;
  dev->GetDepthStencilSurface(&depth);
  dev->SetDepthStencilSurface(nullptr);
  if (g_hudSerial != g_presentSerial) g_hudSerial = g_presentSerial, dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0x00000000, 1.f, 0);
  const HRESULT hr = g_origDIP(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount);
  dev->SetDepthStencilSurface(depth);
  static unsigned draws = 0, failed = 0;
  static HRESULT lastFail = S_OK;
  static DWORD lastLog = 0;
  ++draws;
  if (FAILED(hr)) ++failed, lastFail = hr;
  if (GetTickCount() - lastLog > 10000) {
    D3DSURFACE_DESC dd{};
    if (depth) depth->GetDesc(&dd);
    lastLog = GetTickCount(), LOG_I("d3d9", "HUD into its texture: %u draws in 10 s, %u refused (0x%08lX); the game's depth buffer %ux%u", draws, failed, lastFail,
                                    dd.Width, dd.Height);
    draws = failed = 0;
  }
  if (depth) depth->Release();
  g_origSetRT(dev, 0, prev);
  if (g_haveVP) g_origSetViewport(dev, &g_lastVP);
  if (g_haveScissor) g_origSetScissor(dev, &g_lastScissor);
  g_hudDrawn = true;
  return true;
}
bool BackSized(IDirect3DSurface9* s);  // 7x, below.
HRESULT STDMETHODCALLTYPE HookSetRT(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* rt) {
  if (index == 0) g_curRT0 = rt;  // 8b.
  ++g_drawStatRT;  // 9b
  if (index == 0) g_rtIsBack = rt == g_backBuffer || ((g_scaleX != 1 || g_scaleY != 1) && BackSized(rt));  // 7x: the game's screen-sized targets too.
  if (index == 0) {  // 7z: the enlarged shadow map.
    D3DSURFACE_DESC d{};
    g_rtW = g_rtH = 0;
    const bool got = rt && SUCCEEDED(rt->GetDesc(&d));
    if (got) g_rtW = d.Width, g_rtH = d.Height;
    g_rtShadow = !g_rtIsBack && g_shadowScale > 1 && got && d.Format == D3DFMT_R5G6B5 && d.Width == kShadowSize * g_shadowScale &&
                 d.Height == kShadowSize * g_shadowScale;
    // 9c (user's clip: Sam's whole body threw its shadow again - long arm shapes on the floor; the log: "0 into the shadow
    // map" in every perf line): with the widescreen fix's ShadowMapResolution the game's shadows go into the fix's own
    // map (7168 / 8192 square, R5G6B5), not the 512 one the mod enlarges, so his draws were never told apart there. Any
    // square R5G6B5 render target of 512 or more is a shadow map now (for leaving his body out of it).
    g_rtShadowAny = g_rtShadow || (!g_rtIsBack && got && d.Format == D3DFMT_R5G6B5 && d.Width == d.Height && d.Width >= kShadowSize);
    {
      static UINT told = 0;
      if (g_rtShadowAny && !g_rtShadow && d.Width != told) told = d.Width, LOG_I("d3d9", "shadow map %ux%u (the widescreen fix's) in use", d.Width, d.Height);
    }
    if (g_rtShadow && mod::Cfg()->GetBool("diag.shadow_recon", false)) ShadowRTBound();  // 7z.
    static unsigned binds[3] = {0, 0, 0};
    static DWORD lastLog = 0;
    if (g_rtShadow) ++binds[std::clamp(xr::Pass() + 1, 0, 2)];
    if (GetTickCount() - lastLog > 10000) {  // 7z: is the shadow map drawn for each eye?
      if (lastLog && (binds[0] || binds[1] || binds[2])) LOG_I("d3d9", "shadow map drawn in 10 s: mono %u, left eye %u, right eye %u", binds[0], binds[1], binds[2]);
      lastLog = GetTickCount(), binds[0] = binds[1] = binds[2] = 0;
    }
  }
  return g_origSetRT(dev, index, rt);
}
HRESULT STDMETHODCALLTYPE HookSetViewport(IDirect3DDevice9* dev, const D3DVIEWPORT9* vp) {
  if (vp && g_rtShadow) {  // 7z: the game's 512 viewport on its shadow map, now bigger.
    const UINT s = static_cast<UINT>(g_shadowScale), n = kShadowSize * s;
    D3DVIEWPORT9 v = *vp;
    v.X = vp->X * s, v.Y = vp->Y * s, v.Width = std::min(vp->Width * s, n > v.X ? n - v.X : 0), v.Height = std::min(vp->Height * s, n > v.Y ? n - v.Y : 0);
    return SetVPTracked(dev, &v);
  }
  if (vp && g_rtIsBack && (g_scaleX != 1 || g_scaleY != 1)) {
    D3DVIEWPORT9 v = *vp;
    v.X = static_cast<DWORD>(std::lround(vp->X * g_scaleX)), v.Y = static_cast<DWORD>(std::lround(vp->Y * g_scaleY));
    v.Width = static_cast<DWORD>(std::lround(vp->Width * g_scaleX)), v.Height = static_cast<DWORD>(std::lround(vp->Height * g_scaleY));
    if (v.X + v.Width > g_width) v.Width = g_width > v.X ? g_width - v.X : 0;
    if (v.Y + v.Height > g_height) v.Height = g_height > v.Y ? g_height - v.Y : 0;
    return SetVPTracked(dev, &v);
  }
  return SetVPTracked(dev, vp);
}
HRESULT STDMETHODCALLTYPE HookSetScissor(IDirect3DDevice9* dev, const RECT* r) {
  // 7z (user: the shadow/light glitch - lit areas cut off by straight edges): the game limits each light to the
  // screen rectangle it works out for its own flat camera, but each eye is drawn wider (the headset's frustum), so lights
  // were cut short. In the eye passes the rectangle is the whole target (render.stereo_scissor_full).
  if (r && xr::Pass() >= 0 && g_rtW && g_rtH && mod::Cfg()->GetBool("render.stereo_scissor_full", true)) {
    const RECT full{0, 0, static_cast<LONG>(g_rtW), static_cast<LONG>(g_rtH)};
    static unsigned widened = 0;
    if (++widened == 1 || widened % 20000 == 0) LOG_I("d3d9", "light rectangles widened to the whole eye image (%u so far; the game asked for (%ld,%ld)-(%ld,%ld))", widened, r->left, r->top, r->right, r->bottom);
    return SetScTracked(dev, &full);
  }
  if (r && g_rtShadow) {
    const LONG s = g_shadowScale;
    const RECT sr{r->left * s, r->top * s, r->right * s, r->bottom * s};
    return SetScTracked(dev, &sr);
  }
  if (r && g_rtIsBack && (g_scaleX != 1 || g_scaleY != 1)) {
    const RECT s{std::lround(r->left * g_scaleX), std::lround(r->top * g_scaleY), std::lround(r->right * g_scaleX), std::lround(r->bottom * g_scaleY)};
    return SetScTracked(dev, &s);
  }
  return SetScTracked(dev, r);
}

// 7x (user: "really bad double vision now along with fish eye", night vision on: the clip showed every object twice
// and a strip down the right edge): the game's screen effects copy the picture into its own screen-sized textures and
// draw it back with pre-transformed (pixel position) quads, all sized for the window (2560x1440) while the back buffer
// was the headset's (2644x1486), so the copy came back smaller over the original. Now the game's window-sized render
// textures, render targets and depth surfaces are made at the back buffer's size, viewports and scissors on any of
// them are scaled, rectangles of copies between them (StretchRect) are scaled, and pre-transformed vertices drawn from
// memory onto them are moved to the bigger size. Pre-transformed draws from vertex buffers can't be moved here:
// they're counted in the log.
// g_gameW / g_gameH (above): the size the game asked for (the window's), while the headset's is in use.
bool Scaling() { return g_scaleX != 1 || g_scaleY != 1; }
bool GameSized(UINT w, UINT h) { return Scaling() && w == g_gameW && h == g_gameH; }
bool BackSized(IDirect3DSurface9* s) {
  D3DSURFACE_DESC d;
  return s && SUCCEEDED(s->GetDesc(&d)) && d.Width == g_width && d.Height == g_height;
}
int g_resLogs = 0;

using CreateTexture_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*);
using CreateRT_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL, IDirect3DSurface9**, HANDLE*);
using StretchRect_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*, const RECT*, D3DTEXTUREFILTERTYPE);
using SetFVF_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD);
using SetDecl_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*);
constexpr int kSlotCreateTexture = 23, kSlotCreateRenderTarget = 28, kSlotCreateDepthStencil = 29, kSlotStretchRect = 34,
              kSlotSetVertexDeclaration = 87, kSlotSetFVF = 89;
CreateTexture_t g_origCreateTexture = nullptr;
CreateRT_t g_origCreateRT = nullptr, g_origCreateDS = nullptr;
StretchRect_t g_origStretchRect = nullptr;
SetFVF_t g_origSetFVF = nullptr;
SetDecl_t g_origSetDecl = nullptr;
bool g_rhw = false;  // The vertices being drawn are pre-transformed (screen pixels, position first).

HRESULT STDMETHODCALLTYPE HookCreateTexture(IDirect3DDevice9* dev, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
                                            IDirect3DTexture9** out, HANDLE* shared) {
  if (usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) {
    const bool scale = GameSized(w, h);
    // 7z: the shadow map (512x512 R5G6B5 render texture), made bigger.
    const bool shadow = g_shadowScale > 1 && (usage & D3DUSAGE_RENDERTARGET) && fmt == D3DFMT_R5G6B5 && w == kShadowSize && h == kShadowSize;
    if (shadow) LOG_I("d3d9", "shadow map %ux%u -> %ux%u", w, h, kShadowSize * g_shadowScale, kShadowSize * g_shadowScale), w = h = kShadowSize * g_shadowScale;
    if (g_resLogs < 60) ++g_resLogs, LOG_I("d3d9", "render texture %ux%u fmt %d usage 0x%lX%s", w, h, fmt, usage, scale ? " -> the back buffer's size" : "");
    if (scale) w = g_width, h = g_height;
  }
  if (pool == D3DPOOL_MANAGED && managed::Active()) return managed::CreateTexture(g_origCreateTexture, dev, w, h, levels, usage, fmt, out);  // 8k.
  return g_origCreateTexture(dev, w, h, levels, usage, fmt, pool, out, shared);
}
HRESULT STDMETHODCALLTYPE HookCreateRT(IDirect3DDevice9* dev, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD q, BOOL lockable,
                                       IDirect3DSurface9** out, HANDLE* shared) {
  const bool scale = GameSized(w, h);
  if (g_resLogs < 60) ++g_resLogs, LOG_I("d3d9", "render target %ux%u fmt %d msaa %d%s", w, h, fmt, ms, scale ? " -> the back buffer's size" : "");
  if (scale) w = g_width, h = g_height;
  return g_origCreateRT(dev, w, h, fmt, ms, q, lockable, out, shared);
}
HRESULT STDMETHODCALLTYPE HookCreateDS(IDirect3DDevice9* dev, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD q, BOOL discard,
                                       IDirect3DSurface9** out, HANDLE* shared) {
  if (g_shadowScale > 1 && fmt == D3DFMT_D16 && w == kShadowSize && h == kShadowSize) {  // 7z: the shadow map's depth, as big.
    LOG_I("d3d9", "shadow depth %ux%u -> %ux%u", w, h, kShadowSize * g_shadowScale, kShadowSize * g_shadowScale);
    w = h = kShadowSize * g_shadowScale;
  }
  const bool scale = GameSized(w, h);
  if (g_resLogs < 60) ++g_resLogs, LOG_I("d3d9", "depth surface %ux%u fmt %d msaa %d%s", w, h, fmt, ms, scale ? " -> the back buffer's size" : "");
  if (scale) w = g_width, h = g_height;
  return g_origCreateDS(dev, w, h, fmt, ms, q, discard, out, shared);
}
RECT ScaledRect(const RECT& r) {
  return {std::lround(r.left * g_scaleX), std::lround(r.top * g_scaleY), std::lround(r.right * g_scaleX), std::lround(r.bottom * g_scaleY)};
}
HRESULT STDMETHODCALLTYPE HookStretchRect(IDirect3DDevice9* dev, IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst, const RECT* dr,
                                          D3DTEXTUREFILTERTYPE filter) {
  // 8c: the mod's own copies out of the hidden HUD texture are already in its size (scaling them overran it: no watch).
  if (Scaling() && (sr || dr) && src != g_hudSurf && dst != g_hudSurf) {
    RECT s2{}, d2{};
    const bool ss = sr && BackSized(src), ds = dr && BackSized(dst);
    static int logs = 0;
    if (logs < 12)
      ++logs, LOG_I("d3d9", "StretchRect with rectangles: source (%ld,%ld)-(%ld,%ld)%s, target (%ld,%ld)-(%ld,%ld)%s", sr ? sr->left : -1, sr ? sr->top : -1,
                    sr ? sr->right : -1, sr ? sr->bottom : -1, ss ? " scaled" : "", dr ? dr->left : -1, dr ? dr->top : -1, dr ? dr->right : -1,
                    dr ? dr->bottom : -1, ds ? " scaled" : "");
    if (ss) s2 = ScaledRect(*sr), sr = &s2;
    if (ds) d2 = ScaledRect(*dr), dr = &d2;
  }
  return g_origStretchRect(dev, src, sr, dst, dr, filter);
}
HRESULT STDMETHODCALLTYPE HookSetFVF(IDirect3DDevice9* dev, DWORD fvf) {
  g_rhw = (fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW;
  return g_origSetFVF(dev, fvf);
}
HRESULT STDMETHODCALLTYPE HookSetDecl(IDirect3DDevice9* dev, IDirect3DVertexDeclaration9* decl) {
  static std::vector<std::pair<IDirect3DVertexDeclaration9*, bool>> known;  // Declarations live as long as the game keeps them.
  bool rhw = false, found = false;
  for (const auto& k : known)
    if (k.first == decl) rhw = k.second, found = true;
  if (!found && decl) {
    D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1];
    UINT n = MAXD3DDECLLENGTH + 1;
    if (SUCCEEDED(decl->GetDeclaration(el, &n)))
      for (UINT i = 0; i < n && el[i].Stream != 0xFF; ++i)
        if (el[i].Usage == D3DDECLUSAGE_POSITIONT && el[i].Stream == 0 && el[i].Offset == 0) rhw = true;
    if (known.size() < 4096) known.push_back({decl, rhw});
  }
  g_rhw = rhw;
  return g_origSetDecl(dev, decl);
}
UINT VertexCount(D3DPRIMITIVETYPE type, UINT prims) {
  switch (type) {
    case D3DPT_POINTLIST: return prims;
    case D3DPT_LINELIST: return prims * 2;
    case D3DPT_LINESTRIP: return prims + 1;
    case D3DPT_TRIANGLELIST: return prims * 3;
    case D3DPT_TRIANGLESTRIP:
    case D3DPT_TRIANGLEFAN: return prims + 2;
    default: return 0;
  }
}
const void* RhwScaled(D3DPRIMITIVETYPE type, UINT primCount, const void* data, UINT stride) {
  if (!data || !g_rhw || !Scaling() || !g_rtIsBack || stride < 16) return data;
  const UINT n = VertexCount(type, primCount);
  static std::vector<uint8_t> copy;
  copy.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size_t(n) * stride);
  for (UINT i = 0; i < n; ++i) {
    float* p = reinterpret_cast<float*>(copy.data() + size_t(i) * stride);
    p[0] = static_cast<float>((p[0] + 0.5) * g_scaleX - 0.5), p[1] = static_cast<float>((p[1] + 0.5) * g_scaleY - 0.5);
  }
  static int logs = 0;
  if (logs < 3) ++logs, LOG_I("d3d9", "pre-transformed draw from memory moved to the back buffer's size (%u vertices)", n);
  return copy.data();
}
void NoteBufferRhw() {
  static unsigned count = 0;
  if (g_rhw && Scaling() && g_rtIsBack && (++count == 1 || count % 5000 == 0))
    LOG_W("d3d9", "pre-transformed draw from a vertex buffer on a screen-sized target (%u so far): not resized", count);
}


// 7z (user: "the shadow is kinda flickering in and out" on the crate): the targets the mod made bigger (the shadow
// map, 4x; the screen-sized ones, the headset's size) were cleared by the game with rectangles in its own sizes, so only
// a corner of each was cleared and the rest kept old depth and colour - shadows came and went with whatever was left.
// Clear rectangles on those targets are scaled like their viewports.
using Clear_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD);
constexpr int kSlotClear = 43;
Clear_t g_origClear = nullptr;
HRESULT STDMETHODCALLTYPE HookClear(IDirect3DDevice9* dev, DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil) {
  double sx = 1, sy = 1;
  if (g_rtShadow) sx = sy = g_shadowScale;
  else if (g_rtIsBack) sx = g_scaleX, sy = g_scaleY;
  if (count && rects && (sx != 1 || sy != 1) && count <= 64) {
    D3DRECT r[64];
    for (DWORD i = 0; i < count; ++i)
      r[i] = {std::lround(rects[i].x1 * sx), std::lround(rects[i].y1 * sy), std::lround(rects[i].x2 * sx), std::lround(rects[i].y2 * sy)};
    static int logs = 0;
    if (logs < 6)
      ++logs, LOG_I("d3d9", "clear rectangle on a %s target scaled: (%ld,%ld)-(%ld,%ld) -> (%ld,%ld)-(%ld,%ld)", g_rtShadow ? "shadow map" : "screen", rects[0].x1,
                    rects[0].y1, rects[0].x2, rects[0].y2, r[0].x1, r[0].y1, r[0].x2, r[0].y2);
    return g_origClear(dev, count, r, flags, color, z, stencil);
  }
  return g_origClear(dev, count, rects, flags, color, z, stencil);
}
HRESULT STDMETHODCALLTYPE HookReset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp) {
  LogParams("Reset", pp);
  const D3DPRESENT_PARAMETERS asked = pp ? *pp : D3DPRESENT_PARAMETERS{};
  HeadsetSize(pp, g_gameWindow, "Reset");  // 7s.
  ReleaseHud();  // 8b: a D3DPOOL_DEFAULT texture, released before Reset.
  xr::OnDeviceLost();  // Our D3DPOOL_DEFAULT copy target must be released before Reset.
  vrmenu::OnDeviceLost();  // 9a: its texture and state block too.
  gloveswap::OnDeviceLost();  // 9b: the saved gloves' GPU copies.
  HRESULT hr = g_origReset(dev, pp);
  if (FAILED(hr) && pp && g_scaleX != 1) {  // 7s: refused - the game's own size.
    LOG_W("d3d9", "Reset at the headset's resolution failed (0x%08lX): the game's own size", hr);
    *pp = asked, g_scaleX = g_scaleY = 1;
    hr = g_origReset(dev, pp);
  }
  if (SUCCEEDED(hr) && pp) {
    g_width = pp->BackBufferWidth;
    g_height = pp->BackBufferHeight;
    RememberBackBuffer(dev);
  }
  LOG_I("d3d9", "Reset -> 0x%08lX", hr);
  return hr;
}

// 8k: the managed pool on a 9Ex device (render/managed_pool): cube and volume textures stood in for like 2D ones, index
// buffers made in DEFAULT.
constexpr int kSlotCreateVolumeTexture = 24, kSlotCreateCubeTexture = 25, kSlotCreateIndexBuffer = 27;
using CreateIB_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9**, HANDLE*);
managed::CreateVolume_t g_origCreateVolume = nullptr;
managed::CreateCube_t g_origCreateCube = nullptr;
CreateIB_t g_origCreateIB = nullptr;
HRESULT STDMETHODCALLTYPE HookCreateVolume(IDirect3DDevice9* dev, UINT w, UINT h, UINT d, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
                                           IDirect3DVolumeTexture9** out, HANDLE* shared) {
  if (pool == D3DPOOL_MANAGED && managed::Active()) return managed::CreateVolume(g_origCreateVolume, dev, w, h, d, levels, usage, fmt, out);
  return g_origCreateVolume(dev, w, h, d, levels, usage, fmt, pool, out, shared);
}
HRESULT STDMETHODCALLTYPE HookCreateCube(IDirect3DDevice9* dev, UINT edge, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
                                         IDirect3DCubeTexture9** out, HANDLE* shared) {
  if (pool == D3DPOOL_MANAGED && managed::Active()) return managed::CreateCube(g_origCreateCube, dev, edge, levels, usage, fmt, out);
  return g_origCreateCube(dev, edge, levels, usage, fmt, pool, out, shared);
}
HRESULT STDMETHODCALLTYPE HookCreateIB(IDirect3DDevice9* dev, UINT length, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DIndexBuffer9** out,
                                       HANDLE* shared) {
  const bool standIn = pool == D3DPOOL_MANAGED && managed::Active();
  if (standIn) pool = D3DPOOL_DEFAULT;
  const HRESULT hr = g_origCreateIB(dev, length, usage, fmt, pool, out, shared);
  if (SUCCEEDED(hr) && out && *out) {
    HookIBClass(*out);
    if (standIn) managed::MarkBuffer(*out, length);  // Its CPU copy, for the model capture.
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateDevice(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
                                           D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out) {
  LogParams("CreateDevice", pp);
  LOG_I("d3d9", "CreateDevice: adapter=%u type=%u behavior=0x%08lX hwnd=%p", adapter, type, flags, focus);
  {  // 8k: a 9Ex factory (vr.gpu_eye_copy, d3d9_proxy) makes a 9Ex device: the managed pool is stood in for.
    IDirect3D9Ex* ex = nullptr;
    const bool isEx = SUCCEEDED(d3d->QueryInterface(__uuidof(IDirect3D9Ex), reinterpret_cast<void**>(&ex))) && ex;
    if (ex) ex->Release();
    managed::SetActive(isEx);
    if (isEx) LOG_I("d3d9", "CreateDevice on a 9Ex factory: managed textures and buffers stood in for");
  }
  g_gameWindow = focus ? focus : (pp ? pp->hDeviceWindow : nullptr);
  xr::OnDeviceLost();  // Copy surfaces belong to the old device.
  vrmenu::OnDeviceLost();  // 9a.
  gloveswap::OnDeviceLost();  // 9b.
  g_device = nullptr;  // The old device is going away; never capture from it again.
  // 8b: the old device's. 9b (the game crashed out of memory, "writing address 0x00000004", after ~20 level loads in 34 min):
  // the wrist's HUD texture was only forgotten here, not released - and a texture holds its device, so every load kept the
  // whole old device (its back buffer, depth buffer, driver memory) alive in the 32-bit game. Released now.
  g_hudDrawn = false;
  ReleaseHud();
  g_curRT0 = nullptr;
  const D3DPRESENT_PARAMETERS asked = pp ? *pp : D3DPRESENT_PARAMETERS{};
  HeadsetSize(pp, g_gameWindow, "CreateDevice");  // 7s.
  // 7z (user: the shadows' jagged edges): the game's Shader Model 1.1 path draws its shadows into a 512x512 map; it's
  // made render.shadow_map_scale times bigger (viewports on it scaled the same), so the edges are that much finer.
  g_shadowScale = std::clamp(static_cast<int>(mod::Cfg()->GetFloat("render.shadow_map_scale", 4)), 1, 8);
  HRESULT hr = g_origCreateDevice(d3d, adapter, type, focus, flags, pp, out);
  if (FAILED(hr) && pp && g_scaleX != 1) {  // 7s: refused - the game's own size.
    LOG_W("d3d9", "CreateDevice at the headset's resolution failed (0x%08lX): the game's own size", hr);
    *pp = asked, g_scaleX = g_scaleY = 1;
    hr = g_origCreateDevice(d3d, adapter, type, focus, flags, pp, out);
  }
  LOG_I("d3d9", "CreateDevice -> 0x%08lX device=%p", hr, out ? *out : nullptr);
  if (SUCCEEDED(hr) && asked.Windowed) KeepWindowSize(g_gameWindow, asked.BackBufferWidth, asked.BackBufferHeight);  // 9d.
  g_hudVS = nullptr;  // 7i: shaders are made again with the device.
  // 8g (user: "When going mission to mission the models seem to break and sams full model becomes visible"): the game
  // makes its device again for each mission; the draws seen without Sam were kept from the last one (buffers reused at
  // the same addresses), so none of the new mission's draws were found to be his and his whole body showed. Forgotten
  // here; Sam's hands (DeviceGeneration) wait to be shown again so they're found afresh.
  ForgetSamDraws();
  ++g_deviceGen;
  if (SUCCEEDED(hr) && out && *out) {
    if (pp) {
      g_width = pp->BackBufferWidth;
      g_height = pp->BackBufferHeight;
    }
    g_fpsTick = GetTickCount();
    if (auto orig = PatchSlot<Present_t>(*out, kSlotPresent, HookPresent)) g_origPresent = orig;
    if (auto orig = PatchSlot<Reset_t>(*out, kSlotReset, HookReset)) g_origReset = orig;
    // 7s: viewports and scissors on the back buffer follow its size (the headset's, when set).
    if (auto o = PatchSlot<SetRenderTarget_t>(*out, kSlotSetRenderTarget, HookSetRT)) g_origSetRT = o;
    if (auto o = PatchSlot<SetViewport_t>(*out, kSlotSetViewport, HookSetViewport)) g_origSetViewport = o;
    if (auto o = PatchSlot<SetScissorRect_t>(*out, kSlotSetScissorRect, HookSetScissor)) g_origSetScissor = o;
    // 7x: the game's screen-sized surfaces, copies and pre-transformed draws follow the back buffer's size.
    if (auto o = PatchSlot<CreateTexture_t>(*out, kSlotCreateTexture, HookCreateTexture)) g_origCreateTexture = o;
    if (managed::Active()) {  // 8k: the managed pool stood in for (and bound textures pushed), whatever else is on.
      if (auto o = PatchSlot<managed::CreateVolume_t>(*out, kSlotCreateVolumeTexture, HookCreateVolume)) g_origCreateVolume = o;
      if (auto o = PatchSlot<managed::CreateCube_t>(*out, kSlotCreateCubeTexture, HookCreateCube)) g_origCreateCube = o;
      if (auto o = PatchSlot<CreateIB_t>(*out, kSlotCreateIndexBuffer, HookCreateIB)) g_origCreateIB = o;
      if (auto o = PatchSlot<CreateVB_t>(*out, kSlotCreateVertexBuffer, HookCreateVB)) g_origCreateVB = o;
      if (auto o = PatchSlot<TestCoop_t>(*out, kSlotTestCooperativeLevel, HookTestCoop)) g_origTestCoop = o;
      if (auto o = PatchSlot<SetTexture_t>(*out, kSlotSetTexture, HookSetTex)) g_origSetTex = o;
    }
    if (auto o = PatchSlot<CreateRT_t>(*out, kSlotCreateRenderTarget, HookCreateRT)) g_origCreateRT = o;
    if (auto o = PatchSlot<CreateRT_t>(*out, kSlotCreateDepthStencil, HookCreateDS)) g_origCreateDS = o;
    if (auto o = PatchSlot<StretchRect_t>(*out, kSlotStretchRect, HookStretchRect)) g_origStretchRect = o;
    if (auto o = PatchSlot<Clear_t>(*out, kSlotClear, HookClear)) g_origClear = o;  // 7z.
    if (auto o = PatchSlot<SetFVF_t>(*out, kSlotSetFVF, HookSetFVF)) g_origSetFVF = o;
    if (auto o = PatchSlot<SetDecl_t>(*out, kSlotSetVertexDeclaration, HookSetDecl)) g_origSetDecl = o;
    if (auto o = PatchSlot<DrawPrimitiveUP_t>(*out, kSlotDrawPrimitiveUP, HookDPUP)) g_origDPUP = o;
    RememberBackBuffer(*out);
    if (mod::Cfg()->Feature("stage2.recon")) {
      if (auto orig = PatchSlot<SetTransform_t>(*out, kSlotSetTransform, HookSetTransform)) g_origSetTransform = orig;
      if (auto orig = PatchSlot<SetVSConstF_t>(*out, kSlotSetVSConstF, HookSetVSConstF)) g_origSetVSConstF = orig;
      LOG_I("proj", "projection probes installed (SetTransform, SetVertexShaderConstantF)");
      if (auto o = PatchSlot<DrawIndexedPrimitive_t>(*out, kSlotDrawIndexedPrimitive, HookDIP)) g_origDIP = o;
      if (auto o = PatchSlot<DrawPrimitive_t>(*out, kSlotDrawPrimitive, HookDP)) g_origDP = o;
      if (auto o = PatchSlot<DrawPrimitiveUP_t>(*out, kSlotDrawPrimitiveUP, HookDPUP)) g_origDPUP = o;
      if (auto o = PatchSlot<SetVertexShader_t>(*out, kSlotSetVertexShader, HookSetVS)) g_origSetVS = o;
      if (auto o = PatchSlot<SetStreamSource_t>(*out, kSlotSetStreamSource, HookSetSS)) g_origSetSS = o;
      if (auto o = PatchSlot<SetTexture_t>(*out, kSlotSetTexture, HookSetTex)) g_origSetTex = o;
      InstallIBHooks(*out);  // 7i: index buffer copies for the Sam capture.
      if (auto o = PatchSlot<CreateVB_t>(*out, kSlotCreateVertexBuffer, HookCreateVB)) g_origCreateVB = o;  // 7k.
    }
    if (auto orig = PatchSlot<SetCursorProperties_t>(*out, kSlotSetCursorProperties, HookSetCursorProperties))
      g_origSetCursorProperties = orig;
    if (auto orig = PatchSlot<SetCursorPosition_t>(*out, kSlotSetCursorPosition, HookSetCursorPosition))
      g_origSetCursorPosition = orig;
    if (auto orig = PatchSlot<ShowCursor_t>(*out, kSlotShowCursor, HookShowCursor)) g_origShowCursor = orig;
  }
  return hr;
}

}  // namespace

void RequestPresentStackLog() { g_logPresentStack = true; }
bool HardwareCursor(int& x, int& y) {
  x = g_hwCursorX;
  y = g_hwCursorY;
  return g_hwCursorShown && x >= 0 && y >= 0;
}
IDirect3DDevice9* CurrentDevice() { return g_device; }
HWND GameWindow() { return g_gameWindow; }
void BackBufferSize(unsigned& w, unsigned& h) { w = g_width, h = g_height; }  // 7k: the debug menu's resolution switch.
// 9c: the size the game itself draws at (its ask, before the headset-sized back buffer) - the menu cursor's space. 0 x 0 unknown.
void GameDrawSize(unsigned& w, unsigned& h) { w = Scaling() && g_gameW ? g_gameW : g_width, h = Scaling() && g_gameH ? g_gameH : g_height; }
unsigned PresentSerial() { return g_presentSerial; }
unsigned DeviceGeneration() { return g_deviceGen; }  // 8g.
int SamBaselineFrames() { return g_hiddenFrames; }  // 8h.
int SamDrawsFound() { return g_samFound; }           // 8h.
bool HaveSamPrints() { return LoadPrints(), !g_samPrints.empty(); }  // 8l.
void SetSamPrintMode(bool on) { g_printMode = on; }                 // 8l: shown without a baseline, known by prints.
bool SamFoundByPrint() { return g_foundByPrint; }                   // 8l.
void ForgetSam() { g_forgetPending = true; }         // 8h: on the render thread, at the next Present.
// 9a: the device's own calls, past the mod's hooks (whose viewport and pre-transformed vertex scaling are for the
// game's draws), for the mod's VR SETTINGS drawn on the back buffer.
HRESULT RawSetFVF(IDirect3DDevice9* dev, DWORD fvf) { return g_origSetFVF ? g_origSetFVF(dev, fvf) : dev->SetFVF(fvf); }
HRESULT RawSetTexture(IDirect3DDevice9* dev, DWORD stage, IDirect3DBaseTexture9* tex) {
  return g_origSetTex ? g_origSetTex(dev, stage, tex) : dev->SetTexture(stage, tex);
}
HRESULT RawSetVertexShader(IDirect3DDevice9* dev, IDirect3DVertexShader9* vs) {
  return g_origSetVS ? g_origSetVS(dev, vs) : dev->SetVertexShader(vs);
}
HRESULT RawSetRenderTarget(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* rt) {
  return g_origSetRT ? g_origSetRT(dev, index, rt) : dev->SetRenderTarget(index, rt);
}
// 9b: the VR menu's copy of the game's button column, in back-buffer pixels (not scaled like the game's own).
HRESULT RawStretchRect(IDirect3DDevice9* dev, IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst, const RECT* dr, D3DTEXTUREFILTERTYPE f) {
  return g_origStretchRect ? g_origStretchRect(dev, src, sr, dst, dr, f) : dev->StretchRect(src, sr, dst, dr, f);
}
HRESULT RawDrawPrimitiveUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT prims, const void* data, UINT stride) {
  return g_origDPUP ? g_origDPUP(dev, type, prims, data, stride) : dev->DrawPrimitiveUP(type, prims, data, stride);
}
void SetSamIdPhase(int phase) {  // 8j.
  if (phase == 1 && g_idPhase.load() != 1) g_id.clear();
  g_idPhase = phase;
}
int SamIdentify() {  // 8j: his draws are those whose palette halved; they replace the ones found by newness.
  g_idPhase = 0;
  std::vector<uint64_t> keys;
  std::string ratios;
  for (const IdAcc& a : g_id) {
    if (!a.nr || !a.np || a.ref <= 0) continue;
    const double r = (a.probe / a.np) / (a.ref / a.nr);
    if (ratios.size() < 600) {
      char b[24];
      snprintf(b, sizeof b, " %.2f/%d", r, a.slots);
      ratios += b;
    }
    // 8j: his draws' palettes change by x1.4-2.4 or x0.6-0.8 (other slots in a palette hold stale values), everyone
    // else's by under 20% (0.89-1.23 seen) - so a change past x1.3 or under x0.84 is his.
    // 8k: only the slots each draw wrote count now (g_slotsOfDraw): the stale ones were why guards' draws read x1.15-1.32
    // and one of his x1.05. A clear change either way is his (not near 0: a draw that stopped).
    // 8k: with only its own slots counted, every draw not his read exactly 1.00 (Cargo Ship, Lighthouse); one of his read
    // 0.96 - so any change past 3% is his.
    if (r > 1.03 || (r < 0.97 && r > 0.2)) keys.push_back(a.key);
  }
  LOG_I("draw", "Sam told by his skeleton: %zu of %zu skinned draws changed with his root bone (palette scale ratios:%s)", keys.size(), g_id.size(), ratios.c_str());
  g_id.clear();
  if (keys.empty()) return 0;
  bool agreed = false;  // 8l: both ways agree - his prints are learned from these.
  // The draws found by newness are kept too when they hold most of these (newness was right, and may hold a draw of his
  // whose palette changed less); otherwise newness was wrong and only these are his.
  size_t both = 0;
  for (uint64_t k : keys) both += std::find(g_samKeys.begin(), g_samKeys.end(), k) != g_samKeys.end();
  if (!g_samKeys.empty() && both * 5 >= keys.size() * 4) {
    for (uint64_t k : g_samKeys)
      if (std::find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(k);
    LOG_I("draw", "Sam told by his skeleton: %zu of the %zu found by newness agree - all kept (%zu)", both, g_samKeys.size(), keys.size());
    agreed = true;
  } else if (!g_samKeys.empty()) {
    LOG_I("draw", "Sam told by his skeleton: only %zu of the %zu found by newness agree - newness dropped", both, g_samKeys.size());
  }
  g_samKeys = keys;
  g_samVBs.clear();
  for (uint64_t k : keys) {
    void* vb = reinterpret_cast<void*>(static_cast<uintptr_t>(k >> 32));
    if (std::find(g_samVBs.begin(), g_samVBs.end(), vb) == g_samVBs.end()) g_samVBs.push_back(vb);
  }
  if (agreed) SavePrints(keys);
  g_samScanFrames = -1;
  g_samFound = static_cast<int>(keys.size());
  return g_samFound;
}
// 8b: the hidden HUD texture's surface (the game's HUD of the last left-eye pass), or null.
IDirect3DSurface9* HudSurface() { return g_hudDrawn ? g_hudSurf : nullptr; }
// How many draws the game's HUD made in the last frame (left eye, or the one picture on the virtual screen).
unsigned HudDrawsLastFrame() { return g_hudDrawsLastFrame.load(); }

void InstallD3D9Hooks(IDirect3D9* d3d) {
  if (auto orig = PatchSlot<CreateDevice_t>(d3d, kSlotCreateDevice, HookCreateDevice)) {
    g_origCreateDevice = orig;
    LOG_I("d3d9", "IDirect3D9::CreateDevice hooked");
  }
}

}  // namespace scctvr::render

namespace scctvr::meshcap {

void Request() {
  if (render::g_capState != 0) return;
  render::g_capFrames = 0;
  render::g_capState = 1;
  LOG_I("draw", "mesh capture requested: Sam shown for a few frames, then one frame saved");
}
bool KeepSamShown() { return render::g_capState != 0; }
bool Busy() { return render::g_capState != 0; }
void RequestDrawLog() { render::g_captureRequested = true; }

}  // namespace scctvr::meshcap
