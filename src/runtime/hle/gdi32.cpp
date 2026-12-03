// gdi32: device contexts, fonts and metrics. The game draws through
// DirectDraw; GDI is only queried (metrics, device caps). Drawing calls
// succeed without output. If the game turns out to render glyphs through
// GDI (TextOutW/GetDIBits suggest IME text), real rasterisation goes here.

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include "runtime/hle/ddraw_types.h"
#include "runtime/hle/hle.h"
#include "runtime/hle/input_state.h"
#include "runtime/log.h"

namespace recomp::hle {
namespace {

std::atomic<uint32_t> g_next_gdi{0x00E00010};
uint32_t NewGdi() { return g_next_gdi += 0x10; }

// Rectangular regions created by CreateRectRgn. Other GDI objects are
// opaque handles without state; a region needs its rectangles for
// GetRegionData (and, later, clipping).
std::map<uint32_t, std::vector<guest::RECT>> g_regions;
std::mutex g_regions_mu;

// Stock objects get fixed handles so repeated GetStockObject calls agree.
HLE("gdi32.dll", GetStockObject, 1) { return 0x00E00000u | (Arg(c, 0) & 0xFF); }
HLE("gdi32.dll", CreateFontA, 14) { return NewGdi(); }
HLE("gdi32.dll", CreateFontIndirectA, 1) { return NewGdi(); }
HLE("gdi32.dll", CreateHatchBrush, 2) { return NewGdi(); }
HLE("gdi32.dll", CreateSolidBrush, 1) { return NewGdi(); }
HLE("gdi32.dll", CreateCompatibleDC, 1) { return NewGdi(); }
HLE("gdi32.dll", CreateDCA, 4) { return NewGdi(); }
HLE("gdi32.dll", CreateDCW, 4) { return NewGdi(); }
HLE("gdi32.dll", CreateCompatibleBitmap, 3) { return NewGdi(); }
HLE("gdi32.dll", DeleteObject, 1) {
  {
    std::lock_guard<std::mutex> l(g_regions_mu);
    g_regions.erase(Arg(c, 0));
  }
  return 1;
}

HLE("gdi32.dll", CreateRectRgn, 4) {
  const int32_t x1 = int32_t(Arg(c, 0)), y1 = int32_t(Arg(c, 1));
  const int32_t x2 = int32_t(Arg(c, 2)), y2 = int32_t(Arg(c, 3));
  const uint32_t handle = NewGdi();
  std::lock_guard<std::mutex> l(g_regions_mu);
  g_regions[handle] = {{x1, y1, x2, y2}};
  return handle;
}

// GetRegionData(hrgn, nCount, lpRgnData): RGNDATA as for
// IDirectDrawClipper::GetClipList; returns the bytes needed, or 0 if the
// caller's buffer is too small.
HLE("gdi32.dll", GetRegionData, 3) {
  std::lock_guard<std::mutex> l(g_regions_mu);
  auto it = g_regions.find(Arg(c, 0));
  if (it == g_regions.end()) return 0;
  const uint32_t count = uint32_t(it->second.size());
  const uint32_t needed = 32 + count * 16;
  const uint32_t data = Arg(c, 2);
  if (!data) return needed;
  if (Arg(c, 1) < needed) return 0;
  Wr32(data, needed);
  Wr32(data + 4, 1);  // RDH_RECTANGLES
  Wr32(data + 8, count);
  Wr32(data + 12, count * 16);
  guest::RECT bound = it->second.empty() ? guest::RECT{} : it->second[0];
  for (const guest::RECT& r : it->second) {
    bound.left = std::min(bound.left, r.left);
    bound.top = std::min(bound.top, r.top);
    bound.right = std::max(bound.right, r.right);
    bound.bottom = std::max(bound.bottom, r.bottom);
  }
  Wr32(data + 16, uint32_t(bound.left));
  Wr32(data + 20, uint32_t(bound.top));
  Wr32(data + 24, uint32_t(bound.right));
  Wr32(data + 28, uint32_t(bound.bottom));
  for (uint32_t i = 0; i < count; i++) {
    const guest::RECT& r = it->second[i];
    const uint32_t at = data + 32 + i * 16;
    Wr32(at, uint32_t(r.left));
    Wr32(at + 4, uint32_t(r.top));
    Wr32(at + 8, uint32_t(r.right));
    Wr32(at + 12, uint32_t(r.bottom));
  }
  return needed;
}

// GetSystemPaletteEntries: the 20 static colours Windows reserves at the
// ends of the 256-entry system palette, and a deterministic 6x6x6 ramp
// for the dynamic middle. The runtime presents in 16/32-bit colour, so
// this is what a game building an 8-bit palette should see.
HLE("gdi32.dll", GetSystemPaletteEntries, 4) {
  const uint32_t start = Arg(c, 1), want = Arg(c, 2), out = Arg(c, 3);
  if (start >= 256) return 0;
  const uint32_t n = std::min<uint32_t>(want, 256 - start);
  if (!out) return n;
  static const uint8_t kStatic[20][3] = {
      {0, 0, 0},     {128, 0, 0},   {0, 128, 0},   {128, 128, 0}, {0, 0, 128},
      {128, 0, 128}, {0, 128, 128}, {192, 192, 192}, {128, 128, 128}, {255, 0, 0},
      {0, 255, 0},   {255, 255, 0}, {0, 0, 255},   {255, 0, 255}, {0, 255, 255},
      {255, 255, 255}, {0, 0, 0},  {128, 0, 0},   {0, 128, 0},   {128, 128, 0}};
  auto colour = [](uint32_t i, uint8_t* rgb) {
    if (i < 10) {
      std::memcpy(rgb, kStatic[i], 3);
    } else if (i >= 246) {
      std::memcpy(rgb, kStatic[10 + (i - 246)], 3);
    } else {
      const uint32_t v = i - 10;  // 0..235: 216 cube entries, then grey
      if (v < 216) {
        rgb[0] = uint8_t((v / 36) * 51);
        rgb[1] = uint8_t(((v / 6) % 6) * 51);
        rgb[2] = uint8_t((v % 6) * 51);
      } else {
        const uint8_t g = uint8_t((v - 216) * 8);
        rgb[0] = rgb[1] = rgb[2] = g;
      }
    }
  };
  for (uint32_t i = 0; i < n; i++) {
    uint8_t rgb[3];
    colour(start + i, rgb);
    Wr8(out + 4 * i, rgb[0]);
    Wr8(out + 4 * i + 1, rgb[1]);
    Wr8(out + 4 * i + 2, rgb[2]);
    Wr8(out + 4 * i + 3, 0);  // peFlags
  }
  return n;
}
HLE("gdi32.dll", DeleteDC, 1) { return 1; }
HLE("gdi32.dll", SelectObject, 2) { return 0x00E00000u; }

HLE("gdi32.dll", SetBkMode, 2) { return 2; }      // previous: OPAQUE
HLE("gdi32.dll", SetTextColor, 2) { return 0; }
HLE("gdi32.dll", SetBkColor, 2) { return 0xFFFFFF; }

HLE("gdi32.dll", GetDeviceCaps, 2) {
  switch (Arg(c, 1)) {
    case 8: return uint32_t(g_display_w);   // HORZRES
    case 10: return uint32_t(g_display_h);  // VERTRES
    case 12: return 32;                     // BITSPIXEL
    case 14: return 1;                      // PLANES
    case 24: return 0xFFFFFFFF;             // NUMCOLORS: > 8 bpp
    case 88: case 90: return 96;            // LOGPIXELSX/Y
    case 116: return 60;                    // VREFRESH
    case 4: return 320;                     // HORZSIZE (mm)
    case 6: return 240;                     // VERTSIZE
    case 38: return 0x7E99;                 // RASTERCAPS
    default:
      WarnF("GetDeviceCaps(%u): returning 0\n", uint32_t(Arg(c, 1)));
      return 0;
  }
}

// Metrics of a generic 16 px proportional font.
HLE("gdi32.dll", GetTextMetricsA, 2) {
  uint32_t tm = Arg(c, 1);
  std::memset(GPtr(tm), 0, 56);
  Wr32(tm + 0, 16);   // tmHeight
  Wr32(tm + 4, 13);   // tmAscent
  Wr32(tm + 8, 3);    // tmDescent
  Wr32(tm + 20, 7);   // tmAveCharWidth
  Wr32(tm + 24, 14);  // tmMaxCharWidth
  Wr32(tm + 28, 400); // tmWeight
  Wr32(tm + 36, 96);  // tmDigitizedAspectX
  Wr32(tm + 40, 96);  // tmDigitizedAspectY
  Wr8(tm + 44, 0x20); // tmFirstChar
  Wr8(tm + 45, 0xFF); // tmLastChar
  Wr8(tm + 46, '?');  // tmDefaultChar
  Wr8(tm + 47, ' ');  // tmBreakChar
  Wr8(tm + 51, 0x26); // tmPitchAndFamily: variable pitch, TrueType, swiss
  return 1;
}

HLE("gdi32.dll", GetCharWidthA, 4) {
  uint32_t first = Arg(c, 1), last = Arg(c, 2), buf = Arg(c, 3);
  for (uint32_t ch = first; ch <= last; ch++) Wr32(buf + 4 * (ch - first), 7);
  return 1;
}

HLE("gdi32.dll", TextOutW, 5) { return 1; }
HLE("gdi32.dll", ExtTextOutA, 8) { return 1; }
// Vendor-specific display escapes are not available through the D3D9
// compatibility path. Report failure and leave any output buffer zeroed.
HLE("gdi32.dll", ExtEscape, 6) {
  uint32_t size = Arg(c, 4), out = Arg(c, 5);
  if (out && size) std::memset(GPtr(out), 0, size);
  return 0;
}
HLE("gdi32.dll", GetPixel, 3) { return 0; }
HLE("gdi32.dll", DPtoLP, 3) { return 1; }

HLE("gdi32.dll", GetDIBits, 7) {
  WarnF("GetDIBits: no GDI surfaces; returning 0 lines\n");
  return 0;
}

}  // namespace
}  // namespace recomp::hle
