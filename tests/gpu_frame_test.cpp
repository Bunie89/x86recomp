// A frame through the SDL_GPU backend (Vulkan on Windows and Linux, Metal on
// macOS): fixed-function state, a textured quad, a 2D blit, present and
// readback. Unlike the recording-device tests, this exercises the real
// device, its pipelines, upload path and swap chain.
//
// A host without a usable GPU device skips (exit 77) rather than failing:
// headless CI machines are expected, but a device that starts must render
// correctly.

#include <SDL3/SDL.h>

#include <algorithm>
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

  // The R16G16B16A16 UNORM upload must retain all 16 bits of each
  // channel, not take the 8-bit BGRA conversion path.
  using recomp::gfx::Format;
  const auto wide = dev->CreateTexture(2, 2, 1, Format::A16B16G16R16, true);
  if (!wide) return Fail("RGBA16 render target");
  const uint16_t rgba[16] = {0x1234, 0x5678, 0x9abc, 0xdef0,
                            0x0123, 0x4567, 0x89ab, 0xcdef,
                            0x1357, 0x2468, 0xaaaa, 0x5555,
                            0x0000, 0xffff, 0x8001, 0x0001};
  uint16_t actual[16] = {};
  dev->UpdateTexture(wide, 0, {0, 0, 2, 2}, rgba, 16);
  dev->ReadBackTexture(wide, 0, {0, 0, 2, 2}, actual, 16, Format::A16B16G16R16);
  for (int i = 0; i < 16; ++i)
    if (actual[i] != rgba[i]) return Fail("RGBA16 upload/readback lost precision");
  dev->FillTexture(wide, {0, 0, 2, 2}, 0x40718293u);
  dev->ReadBackTexture(wide, 0, {0, 0, 2, 2}, actual, 16, Format::A16B16G16R16);
  const uint16_t fill[4] = {0x7171, 0x8282, 0x9393, 0x4040};
  for (int i = 0; i < 16; ++i)
    if (actual[i] != fill[i % 4]) return Fail("RGBA16 fill lost channels");
  dev->DestroyTexture(wide);

  const auto rg_caps = recomp::gfx::QueryRG16Support(recomp::gfx::Backend::Gpu);
  if (!rg_caps.texture || !rg_caps.cube) return Fail("RG16 sampling support");
  const auto rg = dev->CreateTexture(4, 4, 2, Format::G16R16, rg_caps.render_target);
  const auto cube = dev->CreateCubeTexture(4, 2, Format::G16R16);
  if (!rg || !cube) return Fail("RG16 texture creation");
  // Two 8-byte rows with different padding; both 16-bit channels must survive.
  const uint16_t rg_data[2][6] = {{0x12ff, 0x5680, 0x0123, 0x4567, 0, 0},
                                  {0x1357, 0x2468, 0xffff, 0x8001, 0, 0}};
  const recomp::gfx::Rect mip{0, 0, 2, 2};
  dev->UpdateTexture(rg, 1, mip, rg_data, sizeof rg_data[0]);
  uint16_t rg_actual[2][6] = {};
  dev->ReadBackTexture(rg, 1, mip, rg_actual, sizeof rg_actual[0], Format::G16R16);
  if (!std::equal(&rg_data[0][0], &rg_data[0][0] + 6, rg_actual[0]) ||
      !std::equal(&rg_data[1][0], &rg_data[1][0] + 6, rg_actual[1]))
    return Fail("RG16 mip upload/readback lost precision or overwrote padding");
  uint32_t argb = 0;
  dev->ReadBackTexture(rg, 1, {0, 0, 1, 1}, &argb, 4, Format::A8R8G8B8);
  if (argb != 0xff1356ffu) return Fail("RG16 to ARGB defaults and rounding");
  for (int face = 0; face < 6; ++face) {
    const uint16_t pair[2] = {uint16_t(0x1234 + face), uint16_t(0xabcd - face)};
    dev->UpdateCubeTexture(cube, face, 0, {0, 0, 1, 1}, pair, sizeof pair);
    dev->UpdateCubeTexture(cube, face, 1, {0, 0, 1, 1},
                           rg_data[0] + 2 * (face % 2), 4);
  }
  for (int face = 0; face < 6; ++face) {
    uint16_t pair[2] = {};
    dev->ReadBackTexture(cube, 0, {0, 0, 1, 1}, pair, sizeof pair, Format::G16R16, face);
    if (pair[0] != 0x1234 + face || pair[1] != 0xabcd - face)
      return Fail("RG16 cube face isolation");
    dev->ReadBackTexture(cube, 1, {0, 0, 1, 1}, pair, sizeof pair, Format::G16R16, face);
    if (pair[0] != rg_data[0][2 * (face % 2)] || pair[1] != rg_data[0][2 * (face % 2) + 1])
      return Fail("RG16 cube mip isolation");
  }
  if (rg_caps.render_target) {
    dev->FillTexture(rg, {0, 0, 1, 1}, 0xff718293u);
    uint16_t pair[2] = {};
    dev->ReadBackTexture(rg, 0, {0, 0, 1, 1}, pair, sizeof pair, Format::G16R16);
    if (pair[0] != 0x7171 || pair[1] != 0x8282) return Fail("RG16 fill lost channels");
    dev->SetRenderTarget(rg, 0);
    dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff274963u, 1.0f, 0);
    dev->ReadBack({0, 0, 1, 1}, pair, sizeof pair, Format::G16R16);
    if (pair[0] != 0x2727 || pair[1] != 0x4949) return Fail("RG16 render-target clear");
    dev->SetRenderTarget(0, 0);
  }
  const uint16_t sample[2] = {0x34ff, 0xb180};
  const auto rg_sample = dev->CreateTexture(1, 1, 1, Format::G16R16, false);
  if (!rg_sample) return Fail("RG16 sampling texture");
  dev->UpdateTexture(rg_sample, 0, {0, 0, 1, 1}, sample, sizeof sample);
  dev->SetTexture(0, rg_sample);
  dev->SetViewport({0, 0, kWidth, kHeight, 0.0f, 1.0f});
  dev->Draw(D3DPT_TRIANGLELIST, kFvf, quad, 6, sizeof(Vertex), nullptr, 0);
  dev->ReadBack({32, 32, 33, 33}, &argb, 4, Format::A8R8G8B8);
  if (argb != 0xff35b1ffu) return Fail("fixed-function RG16 sampled channels");
  if (rg_caps.render_target) {
    dev->SetRenderTarget(rg, 0);
    dev->SetViewport({0, 0, 4, 4, 0.0f, 1.0f});
    dev->Draw(D3DPT_TRIANGLELIST, kFvf, quad, 6, sizeof(Vertex), nullptr, 0);
    uint16_t pair[2] = {};
    dev->ReadBack({2, 2, 3, 3}, pair, sizeof pair, Format::G16R16);
    if (!std::equal(sample, sample + 2, pair))
      return Fail("RG16 render target lost precision on draw");
    dev->SetRenderTarget(0, 0);
    dev->SetViewport({0, 0, kWidth, kHeight, 0.0f, 1.0f});
  }

  const char* kRgPs =
      "sampler2D t : register(s3);\n"
      "float4 fetch(sampler2D s, float2 uv) { return tex2D(s, uv); }\n"
      "float4 main(float2 uv : TEXCOORD0) : COLOR { return fetch(t, uv).grba; }\n";
  recomp::hlsl::Program rg_ps;
  if (!recomp::hlsl::Compile(kRgPs, {}, "main", "ps_3_0", 0, &rg_ps, &err)) {
    std::fprintf(stderr, "gpu_frame: RG16 HLSL: %s\n", err.c_str());
    return Fail("RG16 sampling shader");
  }
  const auto rg_shader = dev->CreateShader(rg_ps);
  auto rg_draw = sd;
  rg_draw.ps = rg_shader;
  rg_draw.textures[3] = rg_sample;
  dev->DrawShader(rg_draw);
  dev->ReadBack({48, 48, 49, 49}, &argb, 4, Format::A8R8G8B8);
  if (argb != 0xffb135ffu) return Fail("programmable RG16 sampled channels");
  dev->DestroyShader(rg_shader);
  dev->DestroyTexture(rg_sample);
  dev->DestroyTexture(cube);
  dev->DestroyTexture(rg);

  // Repeated upload/draw/target switches cross the staging ring's initial
  // 32 MiB capacity. No CPU readback until all draws have been recorded.
  const auto streaming = dev->CreateTexture(1024, 1024, 1, Format::A8R8G8B8, false);
  if (!streaming) return Fail("streaming texture");
  constexpr int kUploads = 10;
  recomp::gfx::TextureId targets[kUploads] = {};
  std::vector<uint32_t> pixels(1024 * 1024);
  dev->SetTexture(0, streaming);
  for (int i = 0; i < kUploads; ++i) {
    targets[i] = dev->CreateTexture(64, 64, 1, Format::A8R8G8B8, true);
    if (!targets[i]) return Fail("streaming target");
    const uint32_t value = 0xFF000000u | uint32_t(i + 1) * 0x000b0703u;
    std::fill(pixels.begin(), pixels.end(), value);
    dev->UpdateTexture(streaming, 0, {0, 0, 1024, 1024}, pixels.data(), 4096);
    dev->SetRenderTarget(targets[i], 0);
    dev->SetViewport({0, 0, 64, 64, 0.0f, 1.0f});
    dev->Draw(D3DPT_TRIANGLELIST, kFvf, quad, 6, sizeof(Vertex), nullptr, 0);
  }
  dev->SetRenderTarget(0, 0);
  for (int i = 0; i < kUploads; ++i) {
    uint32_t pixel = 0;
    dev->ReadBackTexture(targets[i], 0, {32, 32, 33, 33}, &pixel, 4, Format::A8R8G8B8);
    if (pixel != (0xFF000000u | uint32_t(i + 1) * 0x000b0703u))
      return Fail("staging ring overwrite or upload ordering");
    dev->DestroyTexture(targets[i]);
  }
  // Fixed-function depth, stencil and blend tests, isolated from the
  // preceding programmable and upload cases. Use the original white texel.
  dev->SetTexture(0, tex);
  const auto depth = dev->CreateDepth(64, 64, Format::D24S8);
  if (!depth) return Fail("D24S8 depth/stencil");
  dev->SetRenderTarget(0, depth);
  dev->SetViewport({0, 0, 64, 64, 0.0f, 1.0f});
  auto solid = [&](uint32_t color, float z) {
    Vertex v[6];
    for (int i = 0; i < 6; ++i) { v[i] = quad[i]; v[i].color = color; v[i].z = z; }
    dev->Draw(D3DPT_TRIANGLELIST, kFvf, v, 6, sizeof(Vertex), nullptr, 0);
  };
  auto center = [&]() {
    uint32_t value = 0;
    dev->ReadBack({32, 32, 33, 33}, &value, 4, Format::A8R8G8B8);
    return value;
  };
  dev->SetRenderState(7, 1);   // ZENABLE
  dev->SetRenderState(14, 1);  // ZWRITEENABLE
  dev->SetRenderState(23, 2);  // ZFUNC LESS
  dev->SetRenderState(52, 0);  // STENCILENABLE
  dev->SetRenderState(27, 0);  // ALPHABLENDENABLE
  dev->Clear(0, nullptr, 7, 0xFF000000u, 1.0f, 0);
  solid(0xFFFF0000u, 0.25f);
  solid(0xFF00FF00u, 0.75f);
  if (center() != 0xFFFF0000u) return Fail("depth rejection");
  solid(0xFF0000FFu, 0.125f);
  if (center() != 0xFF0000FFu) return Fail("depth acceptance");

  dev->SetRenderState(7, 0);
  dev->SetRenderState(52, 1);
  dev->SetRenderState(53, 1);  // STENCILFAIL KEEP
  dev->SetRenderState(54, 1);  // STENCILZFAIL KEEP
  dev->SetRenderState(55, 3);  // STENCILPASS REPLACE
  dev->SetRenderState(56, 8);  // STENCILFUNC ALWAYS
  dev->SetRenderState(57, 7);  // STENCILREF
  dev->SetRenderState(58, 0xFF);
  dev->SetRenderState(59, 0xFF);
  dev->Clear(0, nullptr, 7, 0xFF000000u, 1.0f, 0);
  solid(0xFFFF0000u, 0.5f);
  dev->SetRenderState(55, 1);  // KEEP
  dev->SetRenderState(56, 3);  // EQUAL
  dev->SetRenderState(57, 8);
  solid(0xFF00FF00u, 0.5f);
  if (center() != 0xFFFF0000u) return Fail("stencil rejection");
  dev->SetRenderState(57, 7);
  solid(0xFF0000FFu, 0.5f);
  if (center() != 0xFF0000FFu) return Fail("stencil acceptance");

  dev->SetRenderState(52, 0);
  dev->Clear(0, nullptr, 1, 0xFF0000FFu, 1.0f, 0);
  dev->SetRenderState(27, 1);
  dev->SetRenderState(19, 5);  // SRCALPHA
  dev->SetRenderState(20, 6);  // INVSRCALPHA
  dev->SetRenderState(171, 1); // ADD
  solid(0x80FF0000u, 0.5f);
  const uint32_t blended = center();
  const int r = int((blended >> 16) & 255), g = int((blended >> 8) & 255),
            blue = int(blended & 255);
  if (r < 127 || r > 129 || g != 0 || blue < 126 || blue > 128)
    return Fail("source-alpha blend");
  dev->SetRenderState(27, 0);
  dev->SetRenderTarget(0, 0);
  dev->DestroyDepth(depth);
  dev->SetTexture(0, 0);
  dev->DestroyTexture(streaming);
  dev->DestroyTexture(tex);
  std::printf("gpu_frame: rendered and presented %ux%u frames\n", kWidth, kHeight);
  return 0;
}
