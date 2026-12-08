#include "render/hud_font.h"

#include <windows.h>

#include <algorithm>
#include <fstream>
#include <iterator>

#include "diagnostics/log.h"

namespace scctvr::hudfont {
namespace {

struct Cell {
  int x = 0, y = 0, w = 0, h = 0;
};

struct Sheet {
  bool tried = false, ok = false;
  int w = 0, h = 0, border = 0;
  std::vector<uint8_t> pix;  // Palette indices, one per pixel.
  std::vector<Cell> cells;   // By character, from 32.
  uint8_t lum[256] = {};     // 9a: each palette entry's brightness (the menu fonts are anti-aliased greys on black).
  int Px(int x, int y) const { return x >= 0 && y >= 0 && x < w && y < h ? pix[y * w + x] : -1; }
} g_sheet;

// An 8-bit, 1-plane, RLE PCX (what the game's font sheets are).
bool ReadPcx(const std::wstring& path, Sheet& s) {
  std::ifstream f(path, std::ios::binary);
  const std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  if (d.size() < 128 + 769 || d[0] != 0x0A || d[3] != 8 || d[65] != 1) return false;
  auto u16 = [&](size_t o) { return d[o] | (d[o + 1] << 8); };
  s.w = u16(8) - u16(4) + 1, s.h = u16(10) - u16(6) + 1;
  const int bpl = u16(66);
  if (s.w <= 0 || s.h <= 0 || bpl < s.w) return false;
  std::vector<uint8_t> rows(size_t(bpl) * s.h);
  size_t p = 128, o = 0;
  while (o < rows.size() && p < d.size() - 769) {
    const uint8_t b = d[p++];
    if ((b & 0xC0) == 0xC0) {
      const uint8_t v = d[p++];
      for (int i = 0; i < (b & 0x3F) && o < rows.size(); ++i) rows[o++] = v;
    } else {
      rows[o++] = b;
    }
  }
  const size_t pal = d.size() - 768;
  for (int i = 0; i < 256; ++i) s.lum[i] = std::max({d[pal + 3 * i], d[pal + 3 * i + 1], d[pal + 3 * i + 2]});
  s.pix.resize(size_t(s.w) * s.h);
  for (int y = 0; y < s.h; ++y) std::copy_n(&rows[size_t(y) * bpl], s.w, &s.pix[size_t(y) * s.w]);
  return true;
}

// The cells: bands between full-width rules, each band split by its upright rules, numbered left to right, top to
// bottom from the space character.
void FindCells(Sheet& s) {
  s.border = s.Px(0, 0);
  for (int y0 = 0; y0 < s.h - 1;) {
    int y1 = y0 + 1;
    while (y1 < s.h && !(s.Px(0, y1) == s.border && s.Px(1, y1) == s.border)) ++y1;
    if (y1 >= s.h) break;
    for (int x0 = 0, x = 1; x < s.w; ++x)
      if (s.Px(x, y0 + 1) == s.border) {
        if (x - x0 > 1) s.cells.push_back({x0 + 1, y0 + 1, x - x0 - 1, y1 - y0 - 1});
        x0 = x;
      }
    y0 = y1;
  }
}

std::wstring FontDir() {
  wchar_t exe[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, exe, MAX_PATH);  // ...\System\splintercell3.exe
  std::wstring dir(exe);
  for (int up = 0; up < 2 && dir.find_last_of(L"\\/") != std::wstring::npos; ++up) dir.resize(dir.find_last_of(L"\\/"));
  return dir + L"\\Data\\Textures\\Font\\";
}

// 9a: the main menu's own lettering (the "PAUSE MENU" title and the item list in the clips): titre_*_integration.pcx,
// 512x256 sheets ruled into cells like the HUD's, white glyphs with grey edges on black.
Sheet g_menuSheet[2];  // Regular, bold.
const Sheet* LoadMenu(bool bold) {
  Sheet& s = g_menuSheet[bold ? 1 : 0];
  if (!s.tried) {
    s.tried = true;
    const wchar_t* name = bold ? L"titre_bold_integration.pcx" : L"titre_regular_integration.pcx";
    if (ReadPcx(FontDir() + name, s)) {
      FindCells(s);
      s.ok = s.cells.size() > 'Z' - 32;
    }
    if (s.ok)
      LOG_I("hudfont", "menu font %s: %dx%d sheet, %zu glyph cells", bold ? "bold" : "regular", s.w, s.h, s.cells.size());
    else
      LOG_W("hudfont", "the game's menu font sheet couldn't be read (Data\\Textures\\Font\\%ls)", name);
  }
  return s.ok ? &s : nullptr;
}

bool Load() {
  if (g_sheet.tried) return g_sheet.ok;
  g_sheet.tried = true;
  const std::wstring path = FontDir() + L"txt_hud.pcx";
  if (!ReadPcx(path, g_sheet)) {
    LOG_W("hudfont", "the game's HUD font sheet couldn't be read (Data\\Textures\\Font\\txt_hud.pcx)");
    return false;
  }
  FindCells(g_sheet);
  g_sheet.ok = g_sheet.cells.size() > '9' - 32;
  LOG_I("hudfont", "HUD font: %dx%d sheet, %zu glyph cells", g_sheet.w, g_sheet.h, g_sheet.cells.size());
  return g_sheet.ok;
}

}  // namespace

bool Render(const std::string& text, uint32_t w, uint32_t h, std::vector<uint8_t>& bgra) {
  bgra.assign(size_t(w) * h * 4, 0);
  if (!Load()) return false;
  const Sheet& s = g_sheet;
  // The line at 1:1 (a lit mask), one pixel of room round it for the outline.
  std::vector<const Cell*> glyphs;
  int lw = 2, lh = 0;
  for (unsigned char c : text) {
    const size_t i = c >= 32 ? c - 32u : 0;
    const Cell* cell = i < s.cells.size() ? &s.cells[i] : &s.cells[0];
    glyphs.push_back(cell), lw += cell->w, lh = std::max(lh, cell->h);
  }
  lh += 2;
  std::vector<uint8_t> lit(size_t(lw) * lh, 0);
  for (int x0 = 1; const Cell* g : glyphs) {
    for (int y = 0; y < g->h; ++y)
      for (int x = 0; x < g->w; ++x) {
        const int v = s.Px(g->x + x, g->y + y);
        if (v != s.border && v != 0) lit[size_t(y + 1) * lw + x0 + x] = 1;
      }
    x0 += g->w;
  }
  const int scale = std::max(1, std::min(int(w) / lw, int(h) / lh));
  const int ox = (int(w) - lw * scale) / 2, oy = (int(h) - lh * scale) / 2;
  for (int y = 0; y < lh; ++y)
    for (int x = 0; x < lw; ++x) {
      bool on = lit[size_t(y) * lw + x], edge = false;
      for (int dy = -1; dy <= 1 && !on; ++dy)
        for (int dx = -1; dx <= 1; ++dx) {
          const int nx = x + dx, ny = y + dy;
          if (nx >= 0 && ny >= 0 && nx < lw && ny < lh && lit[size_t(ny) * lw + nx]) edge = true;
        }
      if (!on && !edge) continue;
      for (int sy = 0; sy < scale; ++sy)
        for (int sx = 0; sx < scale; ++sx) {
          const int px = ox + x * scale + sx, py = oy + y * scale + sy;
          if (px < 0 || py < 0 || px >= int(w) || py >= int(h)) continue;
          uint8_t* p = &bgra[(size_t(py) * w + px) * 4];
          if (on) p[0] = 225, p[1] = 240, p[2] = 230, p[3] = 255;  // B G R A: the HUD's pale white.
          else p[0] = 8, p[1] = 10, p[2] = 8, p[3] = 190;
        }
    }
  return true;
}

bool MenuLine(const std::string& text, bool bold, std::vector<uint8_t>& coverage, int& w, int& h) {
  coverage.clear(), w = h = 0;
  const Sheet* s = LoadMenu(bold);
  if (!s) return false;
  std::vector<const Cell*> glyphs;
  for (unsigned char c : text) {
    if (c >= 'a' && c <= 'z') c = static_cast<unsigned char>(c - 'a' + 'A');  // The sheet's lower case is small capitals.
    const size_t i = c >= 32 ? c - 32u : 0;
    const Cell* cell = i < s->cells.size() ? &s->cells[i] : &s->cells[0];
    glyphs.push_back(cell), w += cell->w, h = std::max(h, cell->h);
  }
  if (w <= 0 || h <= 0) return false;
  coverage.assign(size_t(w) * h, 0);
  for (int x0 = 0; const Cell* g : glyphs) {
    for (int y = 0; y < g->h; ++y)
      for (int x = 0; x < g->w; ++x) {
        const int v = s->Px(g->x + x, g->y + y);
        if (v >= 0 && v != s->border) coverage[size_t(y) * w + x0 + x] = s->lum[v];
      }
    x0 += g->w;
  }
  return true;
}

}  // namespace scctvr::hudfont
