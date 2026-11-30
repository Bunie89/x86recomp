// A frame through the SDL_GPU backend (Vulkan on Windows and Linux, Metal on
// macOS): fixed-function state, a textured quad, a 2D blit, present and
// readback. Unlike the recording-device tests, this exercises the real
// device, its pipelines, upload path and swap chain.
//
// A host without a usable GPU device skips (exit 77) rather than failing:
// headless CI machines are expected, but a device that starts must render
// correctly.

#include <SDL3/SDL.h>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

#include "runtime/gfx/device.h"
#include "runtime/hlsl/hlsl.h"

namespace {

// D3D7 render states and texture stage states.
constexpr uint32_t D3DRS_ZENABLE = 7, D3DRS_CULLMODE = 22,
                   D3DRS_ALPHABLENDENABLE = 27, D3DRS_LIGHTING = 137;
constexpr uint32_t D3DCULL_NONE = 1;
constexpr uint32_t D3DTSS_COLOROP = 1, D3DTSS_COLORARG1 = 2,
                   D3DTSS_ALPHAOP = 4, D3DTSS_ALPHAARG1 = 5;
constexpr uint32_t D3DTOP_MODULATE = 4;
constexpr uint32_t D3DTA_TEXTURE = 2;
constexpr uint32_t D3DPT_TRIANGLELIST = 4;
constexpr uint32_t D3DFVF_XYZRHW = 0x004, D3DFVF_DIFFUSE = 0x040,
                   D3DFVF_TEX1 = 0x100;
constexpr uint32_t D3DCLEAR_TARGET = 1;
constexpr uint32_t kWidth = 64, kHeight = 64;

struct Vertex {
  float x, y, z, w;
  uint32_t color;
  float u, v;
};

int Skip(const char* why) {
  std::fprintf(stderr, "gpu_frame: skipped: %s (%s)\n", why, SDL_GetError());
  return 77;
}

int Fail(const char* what) {
  std::fprintf(stderr, "gpu_frame: %s\n", what);
  return 1;
}

struct SdlQuit {
  ~SdlQuit() { SDL_Quit(); }
};

struct WindowDestroy {
  SDL_Window* w;
  ~WindowDestroy() { SDL_DestroyWindow(w); }
};

}  // namespace

int main() {
  if (!SDL_Init(SDL_INIT_VIDEO)) return Skip("SDL_Init");
  SdlQuit quit;
  SDL_Window* window = SDL_CreateWindow("gpu_frame", kWidth, kHeight, SDL_WINDOW_HIDDEN);
  if (!window) return Skip("SDL_CreateWindow");
  WindowDestroy destroy{window};

  std::unique_ptr<recomp::gfx::Device> dev =
      recomp::gfx::CreateDevice(recomp::gfx::Backend::Gpu, window);
  if (!dev) return Skip("no SDL_GPU device");
  dev->ResetSwapChain(kWidth, kHeight, false);

  // A white 2x2 texture: MODULATE with white vertices must leave white, so
  // the clear colour must survive only outside the quad.
  const uint32_t white[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
  const recomp::gfx::TextureId tex = dev->CreateTexture(
      2, 2, 1, recomp::gfx::Format::A8R8G8B8, false);
  if (!tex) return Fail("CreateTexture");
  dev->UpdateTexture(tex, 0, {0, 0, 2, 2}, white, 8);

  dev->SetRenderState(D3DRS_ZENABLE, 0);
  dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
  dev->SetRenderState(D3DRS_LIGHTING, 0);
  dev->SetRenderState(D3DRS_ALPHABLENDENABLE, 0);
  dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
  dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
  dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
  dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
  dev->SetTexture(0, tex);
  dev->SetViewport({0, 0, kWidth, kHeight, 0.0f, 1.0f});

  // Two triangles covering the whole target; vertices outside the viewport
  // exercise clipping. Screen-fixed pixels: the quad spans (-1, -1) to
  // (kWidth, kHeight).
  const uint32_t white_argb = 0xFFFFFFFFu;
  const Vertex quad[6] = {
      {-1.0f, -1.0f, 0.5f, 1.0f, white_argb, 0.5f, 0.5f},
      {65.0f, -1.0f, 0.5f, 1.0f, white_argb, 0.5f, 0.5f},
      {-1.0f, 65.0f, 0.5f, 1.0f, white_argb, 0.5f, 0.5f},
      {65.0f, -1.0f, 0.5f, 1.0f, white_argb, 0.5f, 0.5f},
      {65.0f, 65.0f, 0.5f, 1.0f, white_argb, 0.5f, 0.5f},
      {-1.0f, 65.0f, 0.5f, 1.0f, white_argb, 0.5f, 0.5f},
  };
  constexpr uint32_t kFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;
  constexpr uint32_t kClear = 0xFF203040u;
  constexpr uint32_t kBlit = 0xFFFF0000u;

  dev->BeginScene();
  dev->Clear(0, nullptr, D3DCLEAR_TARGET, kClear, 1.0f, 0);
  dev->Draw(D3DPT_TRIANGLELIST, kFvf, quad, 6, sizeof(Vertex), nullptr, 0);

  // Direct3D 9's programmable path: a translated vertex/pixel shader pair
  // reads a float3 position from a stream and a sampler register, drawing
  // a blue triangle over the white quad.
  recomp::hlsl::Program vs, ps;
  std::string err;
  const char* kVs =
      "struct VOut { float4 pos : POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };\n"
      "VOut main(float3 p : POSITION) {\n"
      "  VOut o;\n"
      "  o.pos = float4(p, 1.0);\n"
      "  o.color = float4(0, 0, 1, 1);\n"
      "  o.uv = float2(0.5, 0.5);\n"
      "  return o;\n"
      "}\n";
  const char* kPs =
      "sampler2D s0;\n"
      "float4 main(float4 color : COLOR0, float2 uv : TEXCOORD0) : COLOR {\n"
      "  return float4(0, 0, tex2D(s0, uv).a, 1);\n"
      "}\n";
  if (!recomp::hlsl::Compile(kVs, {}, "main", "vs_3_0", 0, &vs, &err) ||
      !recomp::hlsl::Compile(kPs, {}, "main", "ps_3_0", 0, &ps, &err)) {
    std::fprintf(stderr, "gpu_frame: HLSL: %s\n", err.c_str());
    return Fail("cannot translate the test shaders");
  }
  const recomp::gfx::ShaderId vs_id = dev->CreateShader(vs);
  const recomp::gfx::ShaderId ps_id = dev->CreateShader(ps);
  const float tri[9] = {0.4f, -0.4f, 0.5f, 1.0f, -0.4f, 0.5f,
                        0.4f, -1.0f, 0.5f};
  const recomp::gfx::VertexInput input{0, 0, 2};  // stream 0, FLOAT3
  recomp::gfx::ShaderDraw sd;
  sd.vs = vs_id;
  sd.ps = ps_id;
  sd.prim = D3DPT_TRIANGLELIST;
  sd.primitives = 1;
  sd.inputs = &input;
  sd.input_count = 1;
  sd.streams[0].data = reinterpret_cast<const uint8_t*>(tri);
  sd.streams[0].size = sizeof tri;
  sd.streams[0].stride = 12;
  sd.vertex_count = 3;
  sd.textures[0] = tex;
  dev->DrawShader(sd);

  // The 2D path draws over the quad, so one frame checks all three
  // pipelines.
  const uint32_t red[4] = {kBlit, kBlit, kBlit, kBlit};
  dev->Blit(red, 8, recomp::gfx::Format::A8R8G8B8, {0, 0, 2, 2}, {0, 0, 8, 8},
            false, 0);
  dev->EndScene();

  std::vector<uint32_t> back(kWidth * kHeight), front(kWidth * kHeight);
  dev->ReadBack({0, 0, kWidth, kHeight}, back.data(), kWidth * 4,
                recomp::gfx::Format::A8R8G8B8);
  dev->Present();
  dev->ReadBackFront({0, 0, kWidth, kHeight}, front.data(), kWidth * 4,
                     recomp::gfx::Format::A8R8G8B8);

  auto check = [&](const std::vector<uint32_t>& px, const char* which) {
    const uint32_t center = px[(kHeight / 2) * kWidth + kWidth / 2];
    if (center != white_argb) {
      std::fprintf(stderr, "gpu_frame: %s center is %08X, expected %08X\n",
                   which, center, white_argb);
      return false;
    }
    const uint32_t blit = px[2 * kWidth + 2];
    if (blit != kBlit) {
      std::fprintf(stderr, "gpu_frame: %s blit is %08X, expected %08X\n",
                   which, blit, kBlit);
      return false;
    }
    const uint32_t shader = px[48 * kWidth + 48];
    if (shader != 0xFF0000FFu) {
      std::fprintf(stderr, "gpu_frame: %s shader pixel is %08X, expected FF0000FF\n",
                   which, shader);
      return false;
    }
    return true;
  };
  if (!check(back, "back buffer")) return Fail("the drawn frame is wrong");
  if (!check(front, "front buffer")) return Fail("the presented frame is wrong");
  // With the quad covering every pixel, the clear colour is checked in a
  // frame of its own: clear and nothing else.
  dev->BeginScene();
  dev->Clear(0, nullptr, D3DCLEAR_TARGET, kClear, 1.0f, 0);
  dev->EndScene();
  dev->ReadBack({0, 0, kWidth, kHeight}, back.data(), kWidth * 4,
                recomp::gfx::Format::A8R8G8B8);
  if (back[(kHeight - 1) * kWidth + kWidth - 1] != kClear) {
    std::fprintf(stderr, "gpu_frame: clear corner is %08X, expected %08X\n",
                 back[(kHeight - 1) * kWidth + kWidth - 1], kClear);
    return Fail("a clear did not reach the target");
  }

  dev->DestroyTexture(tex);
  std::printf("gpu_frame: rendered and presented %ux%u frames\n", kWidth, kHeight);
  return 0;
}
