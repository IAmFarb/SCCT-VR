// Frames out of a recorded clip (the user's framecorder MP4s), as PNGs, with Windows' own decoder (Media Foundation),
// so playtest clips can be looked at without a video player. Each frame is also scaled into a contact sheet.
// Usage: clipframes.exe <clip.mp4> <out dir> <seconds> [seconds...]   (or "every:<step>" for frames every step seconds)
#define NOMINMAX
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wincodec.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace {

bool SavePng(const std::wstring& path, UINT w, UINT h, const std::vector<uint8_t>& bgra) {
  IWICImagingFactory* f = nullptr;
  IWICBitmapEncoder* enc = nullptr;
  IWICBitmapFrameEncode* frame = nullptr;
  IWICStream* s = nullptr;
  bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
            SUCCEEDED(f->CreateStream(&s)) && SUCCEEDED(s->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
            SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && SUCCEEDED(enc->Initialize(s, WICBitmapEncoderNoCache)) &&
            SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) && SUCCEEDED(frame->SetSize(w, h));
  WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
  ok = ok && SUCCEEDED(frame->SetPixelFormat(&fmt)) &&
       SUCCEEDED(frame->WritePixels(h, w * 4, static_cast<UINT>(bgra.size()), const_cast<BYTE*>(bgra.data()))) && SUCCEEDED(frame->Commit()) &&
       SUCCEEDED(enc->Commit());
  if (frame) frame->Release();
  if (enc) enc->Release();
  if (s) s->Release();
  if (f) f->Release();
  return ok;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc < 4) return printf("usage: clipframes <clip.mp4> <out dir> <seconds...> | every:<step>\n"), 1;
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (FAILED(MFStartup(MF_VERSION))) return printf("Media Foundation didn't start\n"), 1;
  IMFAttributes* attr = nullptr;
  MFCreateAttributes(&attr, 1);
  attr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);  // Converts to RGB32 for us.
  IMFSourceReader* reader = nullptr;
  if (FAILED(MFCreateSourceReaderFromURL(argv[1], attr, &reader))) return printf("can't open the clip\n"), 1;
  IMFMediaType* type = nullptr;
  MFCreateMediaType(&type);
  type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
  if (FAILED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, type))) return printf("no RGB32 output\n"), 1;
  IMFMediaType* actual = nullptr;
  reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &actual);
  UINT32 w = 0, h = 0;
  MFGetAttributeSize(actual, MF_MT_FRAME_SIZE, &w, &h);
  PROPVARIANT dur;
  PropVariantInit(&dur);
  reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &dur);
  const double length = dur.uhVal.QuadPart / 1e7;
  printf("%ux%u, %.1f s\n", w, h, length);
  std::vector<double> times;
  for (int i = 3; i < argc; ++i) {
    const std::wstring a = argv[i];
    if (a.rfind(L"every:", 0) == 0) {
      const double step = std::max(0.1, _wtof(a.c_str() + 6));
      for (double t = 0; t < length; t += step) times.push_back(t);
    } else {
      times.push_back(_wtof(a.c_str()));
    }
  }
  const std::wstring out = argv[2];
  CreateDirectoryW(out.c_str(), nullptr);
  // A contact sheet: every frame at 480 px wide, 4 across.
  const UINT tw = 480, th = h * tw / std::max(1u, w), cols = 4, rows = static_cast<UINT>((times.size() + cols - 1) / cols);
  std::vector<uint8_t> sheet(size_t(tw) * cols * th * rows * 4, 0);
  for (size_t n = 0; n < times.size(); ++n) {
    PROPVARIANT pos;
    PropVariantInit(&pos);
    pos.vt = VT_I8, pos.hVal.QuadPart = static_cast<LONGLONG>(times[n] * 1e7);
    reader->SetCurrentPosition(GUID_NULL, pos);
    IMFSample* sample = nullptr;
    LONGLONG at = 0;
    DWORD flags = 0;
    // The seek lands on a key frame before the time: read on to the frame at it.
    for (int guard = 0; guard < 600; ++guard) {
      if (sample) sample->Release(), sample = nullptr;
      if (FAILED(reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &at, &sample)) || !sample ||
          (flags & MF_SOURCE_READERF_ENDOFSTREAM))
        break;
      if (at >= pos.hVal.QuadPart - 200000) break;
    }
    if (!sample) continue;
    IMFMediaBuffer* buf = nullptr;
    sample->ConvertToContiguousBuffer(&buf);
    BYTE* data = nullptr;
    DWORD len = 0;
    buf->Lock(&data, nullptr, &len);
    std::vector<uint8_t> img(size_t(w) * h * 4);
    const size_t stride = len / h;
    for (UINT y = 0; y < h; ++y) {
      const uint8_t* srcRow = data + y * stride;
      uint8_t* dst = img.data() + size_t(y) * w * 4;
      for (UINT x = 0; x < w; ++x) dst[x * 4] = srcRow[x * 4], dst[x * 4 + 1] = srcRow[x * 4 + 1], dst[x * 4 + 2] = srcRow[x * 4 + 2], dst[x * 4 + 3] = 255;
    }
    buf->Unlock();
    buf->Release();
    sample->Release();
    wchar_t name[64];
    swprintf_s(name, L"\\frame_%06.2f.png", at / 1e7);
    SavePng(out + name, w, h, img);
    const UINT cx = static_cast<UINT>(n % cols) * tw, cy = static_cast<UINT>(n / cols) * th;
    for (UINT y = 0; y < th; ++y)
      for (UINT x = 0; x < tw; ++x) {
        const uint8_t* s = &img[(size_t(y * h / th) * w + x * w / tw) * 4];
        uint8_t* d = &sheet[(size_t(cy + y) * tw * cols + cx + x) * 4];
        d[0] = s[0], d[1] = s[1], d[2] = s[2], d[3] = 255;
      }
    printf("frame at %.2f s\n", at / 1e7);
  }
  SavePng(out + L"\\sheet.png", tw * cols, th * rows, sheet);
  reader->Release();
  MFShutdown();
  return 0;
}
