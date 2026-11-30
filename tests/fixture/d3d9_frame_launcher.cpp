// Host-side launcher for the Direct3D 9 runtime fixture: runs the lifted
// guest, which draws one frame and presents it, then checks the screenshot
// PresentFrame saved (through <ID>_SHOT_EVERY) pixel by pixel.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "runtime/runtime.h"

namespace {

bool ReadBmp(const std::filesystem::path& path, int* w, int* h,
             std::vector<uint8_t>* bgr) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
  if (d.size() < 54 || d[0] != 'B' || d[1] != 'M') return false;
  uint32_t offset = 0, width = 0, height = 0;
  uint16_t bpp = 0, compression = 0;
  std::memcpy(&offset, &d[0x0A], 4);
  std::memcpy(&width, &d[0x12], 4);
  std::memcpy(&height, &d[0x16], 4);
  std::memcpy(&bpp, &d[0x1C], 2);
  std::memcpy(&compression, &d[0x1E], 2);
  if ((bpp != 24 && bpp != 32) || compression != 0 || !width || !height)
    return false;
  const int32_t ih = int32_t(height);
  const size_t bytes = bpp / 8;
  const size_t stride = (size_t(width) * bytes + 3) & ~size_t(3);
  if (offset + stride * size_t(ih < 0 ? -ih : ih) > d.size()) return false;
  *w = int(width);
  *h = ih < 0 ? -int(ih) : int(ih);
  bgr->assign(size_t(*w) * size_t(*h) * 4, 0xFF);
  for (int y = 0; y < *h; y++) {
    const int row = ih < 0 ? y : *h - 1 - y;  // positive height: bottom-up
    for (int x = 0; x < *w; x++) {
      const uint8_t* src = &d[offset + size_t(row) * stride + size_t(x) * bytes];
      uint8_t* dst = &(*bgr)[(size_t(y) * size_t(*w) + size_t(x)) * 4];
      dst[0] = src[0];
      dst[1] = src[1];
      dst[2] = src[2];
    }
  }
  return true;
}

bool Pixel(const std::vector<uint8_t>& bgr, int w, int x, int y, uint8_t r,
           uint8_t g, uint8_t b) {
  const uint8_t* p = &bgr[(size_t(y) * size_t(w) + size_t(x)) * 4];
  return p[0] == b && p[1] == g && p[2] == r;
}

void Report(const std::vector<uint8_t>& bgr, int w, int x, int y,
            const char* what) {
  const uint8_t* p = &bgr[(size_t(y) * size_t(w) + size_t(x)) * 4];
  std::fprintf(stderr, "  %s at (%d, %d): b=%02X g=%02X r=%02X\n", what, x, y,
               p[0], p[1], p[2]);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: d3d9_frame_launcher <fixture.exe>\n");
    return 2;
  }
  const std::filesystem::path exe = argv[1];
  const std::filesystem::path shots = exe.string() + ".shots";
  std::error_code ec;
  std::filesystem::create_directories(shots, ec);
  const std::string every = "1", dir = shots.string();
#ifdef _WIN32
  _putenv_s("FIXTURE_SHOT_EVERY", every.c_str());
  _putenv_s("FIXTURE_SHOT_DIR", dir.c_str());
#else
  setenv("FIXTURE_SHOT_EVERY", every.c_str(), 1);
  setenv("FIXTURE_SHOT_DIR", dir.c_str(), 1);
#endif

  recomp::GameConfig game;
  game.id = "fixture";
  game.guest_dir = "C:\\fixture";
  game.exe_name = "d3d9_frame.exe";
  const int code = recomp::RunProcess(game, argv[1], ".", "");
  std::printf("fixture exit code: %d\n", code);
  if (code != 42) return 1;

  const auto bmp = shots / "frame_00001.bmp";
  int w = 0, h = 0;
  std::vector<uint8_t> px;
  if (!ReadBmp(bmp, &w, &h, &px)) {
    std::fprintf(stderr, "d3d9_frame: cannot read %s\n", bmp.string().c_str());
    return 1;
  }
  if (w != 64 || h != 64 || !Pixel(px, w, 32, 32, 0xFF, 0xFF, 0xFF) ||
      !Pixel(px, w, 48, 18, 0xFF, 0x00, 0x00) ||
      !Pixel(px, w, 10, 45, 0x00, 0xFF, 0x00) ||
      !Pixel(px, w, 48, 48, 0xFF, 0x00, 0xFF) ||
      !Pixel(px, w, 2, 2, 0x20, 0x30, 0x40)) {
    std::fprintf(stderr,
                 "d3d9_frame: %dx%d, fixed-function, shader, buffer, texture and clear "
                 "pixels are wrong\n",
                 w, h);
    Report(px, w, 32, 32, "fixed-function");
    Report(px, w, 48, 18, "shader");
    Report(px, w, 10, 45, "indexed shader");
    Report(px, w, 48, 48, "textured shader");
    Report(px, w, 2, 2, "clear");
    return 1;
  }
  std::printf("d3d9_frame: %dx%d frame matches the guest draws\n", w, h);
  return 0;
}
