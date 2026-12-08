#include "audio/menu_sounds.h"

#include <windows.h>
#include <mmsystem.h>
#include <dsound.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "MinHook.h"
#include "core/mod.h"
#include "diagnostics/log.h"

namespace scctvr::render {
HWND GameWindow();
}

namespace scctvr::menusound {
namespace {

using Play_t = HRESULT(STDMETHODCALLTYPE*)(IDirectSoundBuffer*, DWORD, DWORD, DWORD);
constexpr int kSlotPlay = 12;  // IDirectSoundBuffer: QI, AddRef, Release, GetCaps, GetCurrentPosition, GetFormat,
                               // GetVolume, GetPan, GetFrequency, GetStatus, Initialize, Lock, Play, ...
Play_t g_origPlay = nullptr;
std::atomic<bool> g_listening{false};
std::atomic<DWORD> g_lastClick{0};
std::atomic<unsigned> g_plays{0}, g_loops{0};  // The game's Play calls while listening: one-shots, looping (for the log).

struct Sound {
  uint32_t hash = 0;
  WAVEFORMATEX fmt{};
  std::vector<uint8_t> data;
  int afterClick = 0, other = 0;
};
std::mutex g_mutex;
std::vector<Sound> g_seen;    // Distinct one-shot sounds heard on the main menu this session.
Sound g_learnt[kKinds];        // What VR SETTINGS plays (data empty: none yet).
bool g_saved[kKinds] = {};
std::vector<uint8_t> g_wav[kKinds];  // The WAV PlaySound plays from (kept alive while it plays).
double g_wavVolume[kKinds] = {-1, -1};

const wchar_t* FileName(Kind k) { return k == kHover ? L"hover.wav" : L"select.wav"; }
std::wstring Dir() { return mod::DataDir() + L"\\menu_sounds"; }

uint32_t Fnv(const std::vector<uint8_t>& d) {
  uint32_t h = 2166136261u;
  for (uint8_t b : d) h = (h ^ b) * 16777619u;
  return h ^ static_cast<uint32_t>(d.size());
}

// A RIFF WAVE of `s` with its samples times `volume` (8- or 16-bit PCM).
std::vector<uint8_t> Wav(const Sound& s, double volume) {
  std::vector<uint8_t> data = s.data;
  if (volume < 0.999) {
    if (s.fmt.wBitsPerSample == 16)
      for (size_t i = 0; i + 1 < data.size(); i += 2) {
        int16_t v;
        memcpy(&v, &data[i], 2);
        v = static_cast<int16_t>(v * volume);
        memcpy(&data[i], &v, 2);
      }
    else
      for (uint8_t& b : data) b = static_cast<uint8_t>(128 + (int(b) - 128) * volume);
  }
  std::vector<uint8_t> w(44 + data.size());
  auto u32 = [&](size_t o, uint32_t v) { memcpy(&w[o], &v, 4); };
  auto u16 = [&](size_t o, uint16_t v) { memcpy(&w[o], &v, 2); };
  memcpy(&w[0], "RIFF", 4), u32(4, static_cast<uint32_t>(36 + data.size())), memcpy(&w[8], "WAVEfmt ", 8);
  u32(16, 16), u16(20, WAVE_FORMAT_PCM), u16(22, s.fmt.nChannels), u32(24, s.fmt.nSamplesPerSec), u32(28, s.fmt.nAvgBytesPerSec);
  u16(32, s.fmt.nBlockAlign), u16(34, s.fmt.wBitsPerSample), memcpy(&w[36], "data", 4), u32(40, static_cast<uint32_t>(data.size()));
  if (!data.empty()) memcpy(&w[44], data.data(), data.size());
  return w;
}

void Save(Kind k) {
  CreateDirectoryW(Dir().c_str(), nullptr);
  const std::vector<uint8_t> w = Wav(g_learnt[k], 1.0);
  FILE* f = nullptr;
  if (!_wfopen_s(&f, (Dir() + L"\\" + FileName(k)).c_str(), L"wb") && f) {
    fwrite(w.data(), 1, w.size(), f);
    fclose(f);
    g_saved[k] = true;
  }
}

bool Load(Kind k) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, (Dir() + L"\\" + FileName(k)).c_str(), L"rb") || !f) return false;
  std::vector<uint8_t> d;
  uint8_t buf[4096];
  for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) d.insert(d.end(), buf, buf + n);
  fclose(f);
  if (d.size() < 44 || memcmp(&d[0], "RIFF", 4) || memcmp(&d[8], "WAVE", 4)) return false;
  Sound s;
  bool fmt = false;
  for (size_t o = 12; o + 8 <= d.size();) {
    uint32_t len;
    memcpy(&len, &d[o + 4], 4);
    if (o + 8 + len > d.size()) break;
    if (!memcmp(&d[o], "fmt ", 4) && len >= 16) memcpy(&s.fmt, &d[o + 8], 16), fmt = true;
    if (!memcmp(&d[o], "data", 4)) s.data.assign(d.begin() + o + 8, d.begin() + o + 8 + len);
    o += 8 + len + (len & 1);
  }
  if (!fmt || s.data.empty() || s.fmt.wFormatTag != WAVE_FORMAT_PCM) return false;
  s.hash = Fnv(s.data);
  g_learnt[k] = std::move(s);
  g_saved[k] = true;
  return true;
}

// Which heard sound is which: the select sound mostly follows a click (twice at least), the hover sound mostly comes
// without one (three times at least). Called under g_mutex.
void Classify() {
  const Sound* best[kKinds] = {};
  for (const Sound& s : g_seen) {
    if (s.afterClick >= 2 && s.afterClick > s.other && (!best[kSelect] || s.afterClick > best[kSelect]->afterClick)) best[kSelect] = &s;
    if (s.other >= 3 && s.other > 2 * s.afterClick && (!best[kHover] || s.other > best[kHover]->other)) best[kHover] = &s;
  }
  for (int k = 0; k < kKinds; ++k) {
    if (!best[k] || !g_learnt[k].data.empty()) continue;
    g_learnt[k] = *best[k];
    Save(static_cast<Kind>(k));
    LOG_I("menusound", "learnt the game's %s sound: %.2f s, %lu Hz, %u channel(s), %u-bit (heard %d times after a click, %d without)%s",
          k == kHover ? "hover" : "select", double(best[k]->data.size()) / std::max<DWORD>(1, best[k]->fmt.nAvgBytesPerSec),
          best[k]->fmt.nSamplesPerSec, best[k]->fmt.nChannels, best[k]->fmt.wBitsPerSample, best[k]->afterClick, best[k]->other,
          g_saved[k] ? " - saved" : " - NOT saved");
  }
}

// A one-shot sound the game is starting on the main menu: copied out of its buffer (before it plays, so it's all there).
void Capture(IDirectSoundBuffer* b) {
  union {
    WAVEFORMATEX fx;
    uint8_t raw[64];
  } f{};
  DSBCAPS caps{sizeof caps};
  if (FAILED(b->GetFormat(&f.fx, sizeof f, nullptr)) || FAILED(b->GetCaps(&caps))) return;
  const WAVEFORMATEX& fx = f.fx;
  if (fx.wFormatTag != WAVE_FORMAT_PCM || (fx.wBitsPerSample != 8 && fx.wBitsPerSample != 16) || fx.nChannels < 1 || fx.nChannels > 2 ||
      !fx.nAvgBytesPerSec || caps.dwBufferBytes == 0 || caps.dwBufferBytes > 2 * fx.nAvgBytesPerSec)
    return;  // Not a short PCM one-shot (music and voices stream through longer buffers).
  void *p1 = nullptr, *p2 = nullptr;
  DWORD n1 = 0, n2 = 0;
  if (FAILED(b->Lock(0, 0, &p1, &n1, &p2, &n2, DSBLOCK_ENTIREBUFFER)) || !p1) return;
  Sound s;
  s.fmt = fx;
  s.fmt.cbSize = 0;
  s.data.assign(static_cast<uint8_t*>(p1), static_cast<uint8_t*>(p1) + n1);
  if (p2 && n2) s.data.insert(s.data.end(), static_cast<uint8_t*>(p2), static_cast<uint8_t*>(p2) + n2);
  b->Unlock(p1, n1, p2, n2);
  s.hash = Fnv(s.data);
  const bool clicked = GetTickCount() - g_lastClick.load() < 400;
  std::lock_guard lock(g_mutex);
  auto it = std::find_if(g_seen.begin(), g_seen.end(), [&](const Sound& o) { return o.hash == s.hash; });
  if (it == g_seen.end()) {
    if (g_seen.size() >= 32) return;
    LOG_I("menusound", "main menu sound #%zu heard: %.2f s, %lu Hz, %u ch, %u-bit%s", g_seen.size(),
          double(s.data.size()) / fx.nAvgBytesPerSec, fx.nSamplesPerSec, fx.nChannels, fx.wBitsPerSample, clicked ? " (after a click)" : "");
    g_seen.push_back(std::move(s));
    it = g_seen.end() - 1;
  }
  (clicked ? it->afterClick : it->other)++;
  Classify();
}

HRESULT STDMETHODCALLTYPE HookPlay(IDirectSoundBuffer* self, DWORD reserved, DWORD priority, DWORD flags) {
  if (g_listening.load() && (flags & DSBPLAY_LOOPING)) ++g_loops;
  if (g_listening.load() && !(flags & DSBPLAY_LOOPING)) {
    ++g_plays;
    bool need;
    {
      std::lock_guard lock(g_mutex);
      need = g_learnt[kHover].data.empty() || g_learnt[kSelect].data.empty();
    }
    if (need) Capture(self);
  }
  return g_origPlay(self, reserved, priority, flags);
}

bool g_installed = false;

}  // namespace

void Install() {
  if (g_installed) return;
  g_installed = true;
  {
    std::lock_guard lock(g_mutex);
    for (int k = 0; k < kKinds; ++k)
      if (Load(static_cast<Kind>(k))) LOG_I("menusound", "the game's %s sound loaded (learnt before)", k == kHover ? "hover" : "select");
    if (!g_learnt[kHover].data.empty() && !g_learnt[kSelect].data.empty()) return;  // Nothing left to learn.
  }
  // The game's DirectSound (its dsound.dll): a throwaway device and buffer of our own, only to find the buffers' shared
  // Play. Never played.
  HMODULE ds = GetModuleHandleW(L"dsound.dll");
  using Create_t = HRESULT(WINAPI*)(LPCGUID, LPDIRECTSOUND8*, LPUNKNOWN);
  auto create = ds ? reinterpret_cast<Create_t>(GetProcAddress(ds, "DirectSoundCreate8")) : nullptr;
  HWND wnd = render::GameWindow();
  IDirectSound8* dev = nullptr;
  if (!create || !wnd || FAILED(create(nullptr, &dev, nullptr)) || !dev) {
    LOG_W("menusound", "the game's DirectSound isn't reachable (%s): VR SETTINGS stays silent until its sounds are saved",
          !ds ? "no dsound.dll" : !create ? "no DirectSoundCreate8" : !wnd ? "no window yet" : "no device");
    return;
  }
  dev->SetCooperativeLevel(wnd, DSSCL_PRIORITY);
  WAVEFORMATEX fx{WAVE_FORMAT_PCM, 1, 22050, 44100, 2, 16, 0};
  DSBUFFERDESC desc{sizeof desc};
  desc.dwFlags = DSBCAPS_CTRLVOLUME;
  desc.dwBufferBytes = 4410;
  desc.lpwfxFormat = &fx;
  IDirectSoundBuffer* buf = nullptr;
  if (SUCCEEDED(dev->CreateSoundBuffer(&desc, &buf, nullptr)) && buf) {
    void* fn = (*reinterpret_cast<void***>(buf))[kSlotPlay];
    MH_STATUS st = MH_Initialize();
    if (st == MH_OK || st == MH_ERROR_ALREADY_INITIALIZED) st = MH_CreateHook(fn, reinterpret_cast<void*>(&HookPlay), reinterpret_cast<void**>(&g_origPlay));
    if (st == MH_OK) st = MH_EnableHook(fn);
    LOG_I("menusound", "listening for the game's menu sounds (DirectSound buffer Play hooked: %s)", MH_StatusToString(st));
    buf->Release();
  } else {
    LOG_W("menusound", "couldn't make a DirectSound buffer to find Play: the game's menu sounds won't be learnt");
  }
  dev->Release();
}

void SetListening(bool on) {
  const bool was = g_listening.exchange(on && g_origPlay);
  static DWORD since = 0;
  if (on && !was) since = GetTickCount();
  if (!on && was && GetTickCount() - since > 3000) {
    std::lock_guard lock(g_mutex);
    LOG_I("menusound", "main menu left: %u one-shot and %u looping game sounds started there, %zu distinct short ones; hover %s, select %s",
          g_plays.exchange(0), g_loops.exchange(0), g_seen.size(), g_learnt[kHover].data.empty() ? "not learnt yet" : "known", g_learnt[kSelect].data.empty() ? "not learnt yet" : "known");
  }
}

void NoteClick() { g_lastClick = GetTickCount(); }

bool Have(Kind kind) {
  std::lock_guard lock(g_mutex);
  return !g_learnt[kind].data.empty();
}

void Play(Kind kind) {
  auto cfg = mod::Cfg();
  if (!cfg->GetBool("ui.vr_menu_sounds", true)) return;
  const double volume = std::clamp(cfg->GetFloat("ui.vr_menu_volume", 0.8), 0.0, 1.0);
  std::lock_guard lock(g_mutex);
  if (g_learnt[kind].data.empty() || volume <= 0) return;
  if (g_wav[kind].empty() || g_wavVolume[kind] != volume) {
    PlaySoundW(nullptr, nullptr, 0);  // Nothing may still be playing from the buffer being replaced.
    g_wav[kind] = Wav(g_learnt[kind], volume);
    g_wavVolume[kind] = volume;
  }
  PlaySoundW(reinterpret_cast<LPCWSTR>(g_wav[kind].data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

}  // namespace scctvr::menusound
