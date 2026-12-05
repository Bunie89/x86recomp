// d3d9: Direct3DCreate9, IDirect3D9 and the core of IDirect3DDevice9
// (creation, swap chain, present, state). Resources: d3d9_resource.cpp.
//
// One adapter: the host desktop, presented through the gfx device. State
// calls are cached for the Get* methods; drawing comes with the
// programmable path of the gfx device.
//
// FPU side effect of device creation: unless the app passes
// D3DCREATE_FPU_PRESERVE, the D3D9 runtime switches the calling thread's
// x87 to single precision with all exceptions masked (as D3D7 does; see
// d3d7.cpp). We do the same to the guest FPU and log it.

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <span>
#include <type_traits>
#include <vector>

#include "runtime/display.h"
#include "runtime/hle/com.h"
#include "runtime/hle/d3d9_impl.h"
#include "runtime/hle/hle.h"
#include "runtime/hle/present.h"
#include "runtime/hle/user32_window.h"
#include "runtime/log.h"
#include "runtime/perf.h"
#include "runtime/platform.h"
#include "runtime/x87.h"

namespace recomp::d3d9 {

gfx::Format FormatFromD3D(uint32_t f) {
  using F = gfx::Format;
  switch (f) {
    case D3DFMT_X8R8G8B8: return F::X8R8G8B8;
    case D3DFMT_A8R8G8B8: return F::A8R8G8B8;
    case D3DFMT_R8G8B8: return F::R8G8B8;
    case D3DFMT_R5G6B5: return F::R5G6B5;
    case D3DFMT_X1R5G5B5: return F::X1R5G5B5;
    case D3DFMT_A1R5G5B5: return F::A1R5G5B5;
    case D3DFMT_A4R4G4B4: return F::A4R4G4B4;
    case D3DFMT_G16R16: return F::G16R16;
    case D3DFMT_A16B16G16R16: return F::A16B16G16R16;
    case D3DFMT_X4R4G4B4: return F::X4R4G4B4;
    case D3DFMT_R3G3B2: return F::R3G3B2;
    case D3DFMT_A8: return F::A8;
    case D3DFMT_L8: return F::L8;
    case D3DFMT_A8L8: return F::A8L8;
    case D3DFMT_P8: return F::P8;
    case D3DFMT_D16: case D3DFMT_D16_LOCKABLE: return F::D16;
    case D3DFMT_D24X8: return F::D24X8;
    case D3DFMT_D24S8: return F::D24S8;
    case D3DFMT_INTZ: return F::D24S8;
    case D3DFMT_D32: return F::D32;
    case D3DFMT_D15S1: return F::D15S1;
    case D3DFMT_DXT1: return F::DXT1;
    case D3DFMT_DXT2: return F::DXT2;
    case D3DFMT_DXT3: return F::DXT3;
    case D3DFMT_DXT4: return F::DXT4;
    case D3DFMT_DXT5: return F::DXT5;
    case D3DFMT_R16F: return F::R16F;
    case D3DFMT_G16R16F: return F::G16R16F;
    case D3DFMT_A16B16G16R16F: return F::A16B16G16R16F;
    case D3DFMT_R32F: return F::R32F;
    case D3DFMT_G32R32F: return F::G32R32F;
    case D3DFMT_A32B32G32R32F: return F::A32B32G32R32F;
    default: return F::Unknown;
  }
}

bool IsDepthFormat(gfx::Format f) {
  using F = gfx::Format;
  return f == F::D16 || f == F::D24X8 || f == F::D24S8 || f == F::D32 ||
         f == F::D15S1;
}

bool IsBackBufferFormat(uint32_t f) {
  return f == D3DFMT_X8R8G8B8 || f == D3DFMT_A8R8G8B8 || f == D3DFMT_R5G6B5 ||
         f == D3DFMT_X1R5G5B5 || f == D3DFMT_A1R5G5B5;
}

gfx::RG16Support RG16Caps() {
  static const gfx::RG16Support caps = gfx::QueryRG16Support(hle::GfxBackend());
  return caps;
}

bool IsRenderTargetFormat(uint32_t f) {
  if (f == D3DFMT_G16R16) return RG16Caps().render_target;
  // Rendering to a BGRA surrogate does not enforce L8 luminance semantics.
  // Retain the approximation as an explicit diagnostic option.
  static const bool approximate_l8 = [] {
    const char* e = Env("APPROX_L8_RT");
    return e && *e == '1';
  }();
  return f == D3DFMT_NULL || IsBackBufferFormat(f) ||
         (f == D3DFMT_L8 && approximate_l8) ||
         f == D3DFMT_A16B16G16R16 || gfx::IsFloat(FormatFromD3D(f));
}

namespace {

using namespace guest;

constexpr GUID kIID_IUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIID_IDirect3D9 = {0x81BDCBCA, 0x64D4, 0x426D, {0xAE, 0x8D, 0xAD, 0x01, 0x47, 0xF4, 0x27, 0x5C}};
constexpr GUID kIID_IDirect3DDevice9 = {0xD0223B96, 0xBF7A, 0x43FD, {0x92, 0xBD, 0xA4, 0x3B, 0x0D, 0x82, 0xB9, 0xEB}};
constexpr GUID kIID_IDirect3DStateBlock9 = {0xB07C4FE5, 0x310D, 0x4BA8, {0xA2, 0x3C, 0x4F, 0x0F, 0x20, 0x6F, 0x21, 0x8B}};

constexpr uint32_t D3DCREATE_FPU_PRESERVE = 0x2;
constexpr uint32_t D3DPRESENT_INTERVAL_IMMEDIATE = 0x80000000;

// Display (adapter) formats: what a full-screen mode can be.
bool IsDisplayFormat(uint32_t f) {
  return f == D3DFMT_X8R8G8B8 || f == D3DFMT_R5G6B5;
}

// Synthetic raster with a short vertical blank at the end of each
// refresh period. The backend does not expose the display's scanline, but
// a game that trusts READ_SCANLINE must still see InVBlank change instead
// of spinning on a constant zero.
constexpr guest::D3DRASTER_STATUS RasterStatusAt(uint32_t height, uint32_t hz, uint64_t ns) {
  // Split off whole seconds before multiplying to avoid overflow.
  const uint64_t phase = ((ns % 1000000000) * hz) % 1000000000;
  constexpr uint64_t kActive = 950000000;  // final 5% is vertical blank
  if (phase >= kActive) return {1, 0};
  const uint32_t lines = std::max(1u, height);
  return {0, uint32_t(phase * lines / kActive)};
}

static_assert(RasterStatusAt(100, 120, 8000000).InVBlank);
static_assert(!RasterStatusAt(100, 60, 8000000).InVBlank);
static_assert(RasterStatusAt(100, 120, 25000000).ScanLine == 0);

uint32_t RefreshRate(const D3DPRESENT_PARAMETERS& pp) {
  if (!pp.Windowed && pp.FullScreen_RefreshRateInHz) return pp.FullScreen_RefreshRateInHz;
  return DesktopRefreshRate();
}

guest::D3DRASTER_STATUS RasterStatus(const D3DPRESENT_PARAMETERS& pp) {
  return RasterStatusAt(pp.BackBufferHeight, RefreshRate(pp), platform::MonotonicNs());
}

D3DCAPS9 Caps() {
  D3DCAPS9 d{};
  d.DeviceType = 1;  // HAL
  d.Caps = 0x20000;  // READ_SCANLINE
  // CANMANAGERESOURCE, DYNAMICTEXTURES
  d.Caps2 = 0x10000000 | 0x20000000;
  // ALPHA_FULLSCREEN_FLIP_OR_DISCARD, LINEAR_TO_SRGB_PRESENTATION,
  // COPY_TO_VIDMEM, COPY_TO_SYSTEMMEM
  d.Caps3 = 0x20 | 0x80 | 0x100 | 0x200;
  d.PresentationIntervals = 0x80000000 | 0x1 | 0x2 | 0x4 | 0x8;
  d.CursorCaps = 0x1 | 0x2;  // COLOR, LOWRES
  // EXECUTE/TLVERTEX/TEXTURE in system and video memory, DRAWPRIMTLVERTEX,
  // CANRENDERAFTERFLIP, TEXTURENONLOCALVIDMEM, DRAWPRIMITIVES2(EX),
  // HWTRANSFORMANDLIGHT, CANBLTSYSTONONLOCAL, HWRASTERIZATION, PUREDEVICE
  d.DevCaps = 0x10 | 0x20 | 0x40 | 0x80 | 0x100 | 0x200 | 0x400 | 0x800 |
              0x1000 | 0x2000 | 0x8000 | 0x10000 | 0x20000 | 0x80000 |
              0x100000;
  // MASKZ, CULLNONE/CW/CCW, COLORWRITEENABLE, CLIPPLANESCALEDPOINTS,
  // CLIPTLVERTS, TSSARGTEMP, BLENDOP, INDEPENDENTWRITEMASKS,
  // PERSTAGECONSTANT, FOGANDSPECULARALPHA, SEPARATEALPHABLEND,
  // MRTINDEPENDENTBITDEPTHS, MRTPOSTPIXELSHADERBLENDING, FOGVERTEXCLAMPED
  d.PrimitiveMiscCaps = 0x2 | 0x10 | 0x20 | 0x40 | 0x80 | 0x100 | 0x200 |
                        0x400 | 0x800 | 0x4000 | 0x8000 | 0x10000 | 0x20000 |
                        0x40000 | 0x80000 | 0x100000;
  // DITHER, ZTEST, FOGVERTEX, FOGTABLE, MIPMAPLODBIAS, FOGRANGE,
  // ANISOTROPY, WFOG, ZFOG, COLORPERSPECTIVE, SCISSORTEST,
  // SLOPESCALEDEPTHBIAS, DEPTHBIAS, MULTISAMPLE_TOGGLE
  d.RasterCaps = 0x1 | 0x10 | 0x80 | 0x100 | 0x2000 | 0x10000 | 0x20000 |
                 0x100000 | 0x200000 | 0x400000 | 0x1000000 | 0x2000000 |
                 0x4000000 | 0x8000000;
  d.ZCmpCaps = d.AlphaCmpCaps = 0xFF;
  d.SrcBlendCaps = d.DestBlendCaps = 0x3FFF;  // ZERO .. BLENDFACTOR
  // COLORGOURAUDRGB, SPECULARGOURAUDRGB, ALPHAGOURAUDBLEND, FOGGOURAUD
  d.ShadeCaps = 0x8 | 0x200 | 0x4000 | 0x80000;
  // PERSPECTIVE, ALPHA, TEXREPEATNOTSCALEDBYSIZE, PROJECTED, CUBEMAP,
  // MIPMAP, MIPCUBEMAP (no POW2: any size)
  d.TextureCaps = 0x1 | 0x4 | 0x8 | 0x400 | 0x800 | 0x4000 | 0x10000;
  // MIN/MAG point, linear, anisotropic; MIP point, linear
  d.TextureFilterCaps = d.CubeTextureFilterCaps =
      0x100 | 0x200 | 0x400 | 0x10000 | 0x20000 | 0x1000000 | 0x2000000 |
      0x4000000;
  // WRAP, MIRROR, CLAMP, BORDER, INDEPENDENTUV, MIRRORONCE
  d.TextureAddressCaps = 0x3F;
  d.LineCaps = 0x1 | 0x2 | 0x4 | 0x8 | 0x10;  // TEXTURE ZTEST BLEND ALPHACMP FOG
  d.MaxTextureWidth = d.MaxTextureHeight = 8192;
  d.MaxTextureRepeat = 8192;
  d.MaxTextureAspectRatio = 8192;
  d.MaxAnisotropy = 16;
  d.MaxVertexW = 1e10f;
  d.GuardBandLeft = d.GuardBandTop = -32768.0f;
  d.GuardBandRight = d.GuardBandBottom = 32768.0f;
  d.StencilCaps = 0x1FF;               // KEEP .. DECR, TWOSIDED
  d.FVFCaps = 8 | 0x80000 | 0x100000;  // 8 sets, DONOTSTRIPELEMENTS, PSIZE
  d.TextureOpCaps = 0x03FFFFFF;
  d.MaxTextureBlendStages = 8;
  d.MaxSimultaneousTextures = 8;
  // TEXGEN, MATERIALSOURCE7, DIRECTIONALLIGHTS, POSITIONALLIGHTS,
  // LOCALVIEWER, TWEENING, TEXGEN_SPHEREMAP
  d.VertexProcessingCaps = 0x1 | 0x2 | 0x8 | 0x10 | 0x20 | 0x40 | 0x100;
  d.MaxActiveLights = 8;
  d.MaxUserClipPlanes = 8;
  d.MaxVertexBlendMatrices = 4;
  d.MaxPointSize = 256.0f;
  d.MaxPrimitiveCount = 0xFFFFFF;
  d.MaxVertexIndex = 0xFFFFFF;
  d.MaxStreams = 16;
  d.MaxStreamStride = 508;
  d.VertexShaderVersion = 0xFFFE0300;  // vs_3_0
  d.MaxVertexShaderConst = 256;
  d.PixelShaderVersion = 0xFFFF0300;  // ps_3_0
  d.PixelShader1xMaxValue = 65504.0f;
  // STREAMOFFSET, CAN_STRETCHRECT_FROM_TEXTURES,
  // VERTEXELEMENTSCANSHARESTREAMOFFSET
  d.DevCaps2 = 0x1 | 0x10 | 0x40;
  d.NumberOfAdaptersInGroup = 1;
  d.DeclTypes = 0x3FF;  // UBYTE4 .. FLOAT16_4
  d.NumSimultaneousRTs = 4;
  d.StretchRectFilterCaps = 0x100 | 0x200 | 0x1000000 | 0x2000000;
  d.VS20Caps = {0x1, 24, 32, 4};             // PREDICATION
  d.PS20Caps = {0x1F, 24, 32, 4, 512};       // all 2_x caps
  d.VertexTextureFilterCaps = 0x100 | 0x200 | 0x1000000 | 0x2000000;
  d.MaxVShaderInstructionsExecuted = 65535;
  d.MaxPShaderInstructionsExecuted = 65535;
  d.MaxVertexShader30InstructionSlots = 32768;
  d.MaxPixelShader30InstructionSlots = 32768;
  return d;
}

struct Direct3D : com::Object {};

uint32_t Direct3DVtable() {
  return com::Vtable(
      "d3d9.dll", "IDirect3D9",
      {"QueryInterface", "AddRef", "Release", "RegisterSoftwareDevice",
       "GetAdapterCount", "GetAdapterIdentifier", "GetAdapterModeCount",
       "EnumAdapterModes", "GetAdapterDisplayMode", "CheckDeviceType",
       "CheckDeviceFormat", "CheckDeviceMultiSampleType",
       "CheckDepthStencilMatch", "CheckDeviceFormatConversion",
       "GetDeviceCaps", "GetAdapterMonitor", "CreateDevice"});
}

uint32_t DeviceVtable() {
  return com::Vtable(
      "d3d9.dll", "IDirect3DDevice9",
      {"QueryInterface", "AddRef", "Release", "TestCooperativeLevel",
       "GetAvailableTextureMem", "EvictManagedResources", "GetDirect3D",
       "GetDeviceCaps", "GetDisplayMode", "GetCreationParameters",
       "SetCursorProperties", "SetCursorPosition", "ShowCursor",
       "CreateAdditionalSwapChain", "GetSwapChain", "GetNumberOfSwapChains",
       "Reset", "Present", "GetBackBuffer", "GetRasterStatus",
       "SetDialogBoxMode", "SetGammaRamp", "GetGammaRamp", "CreateTexture",
       "CreateVolumeTexture", "CreateCubeTexture", "CreateVertexBuffer",
       "CreateIndexBuffer", "CreateRenderTarget", "CreateDepthStencilSurface",
       "UpdateSurface", "UpdateTexture", "GetRenderTargetData",
       "GetFrontBufferData", "StretchRect", "ColorFill",
       "CreateOffscreenPlainSurface", "SetRenderTarget", "GetRenderTarget",
       "SetDepthStencilSurface", "GetDepthStencilSurface", "BeginScene",
       "EndScene", "Clear", "SetTransform", "GetTransform",
       "MultiplyTransform", "SetViewport", "GetViewport", "SetMaterial",
       "GetMaterial", "SetLight", "GetLight", "LightEnable", "GetLightEnable",
       "SetClipPlane", "GetClipPlane", "SetRenderState", "GetRenderState",
       "CreateStateBlock", "BeginStateBlock", "EndStateBlock",
       "SetClipStatus", "GetClipStatus", "GetTexture", "SetTexture",
       "GetTextureStageState", "SetTextureStageState", "GetSamplerState",
       "SetSamplerState", "ValidateDevice", "SetPaletteEntries",
       "GetPaletteEntries", "SetCurrentTexturePalette",
       "GetCurrentTexturePalette", "SetScissorRect", "GetScissorRect",
       "SetSoftwareVertexProcessing", "GetSoftwareVertexProcessing",
       "SetNPatchMode", "GetNPatchMode", "DrawPrimitive",
       "DrawIndexedPrimitive", "DrawPrimitiveUP", "DrawIndexedPrimitiveUP",
       "ProcessVertices", "CreateVertexDeclaration", "SetVertexDeclaration",
       "GetVertexDeclaration", "SetFVF", "GetFVF", "CreateVertexShader",
       "SetVertexShader", "GetVertexShader", "SetVertexShaderConstantF",
       "GetVertexShaderConstantF", "SetVertexShaderConstantI",
       "GetVertexShaderConstantI", "SetVertexShaderConstantB",
       "GetVertexShaderConstantB", "SetStreamSource", "GetStreamSource",
       "SetStreamSourceFreq", "GetStreamSourceFreq", "SetIndices",
       "GetIndices", "CreatePixelShader", "SetPixelShader", "GetPixelShader",
       "SetPixelShaderConstantF", "GetPixelShaderConstantF",
       "SetPixelShaderConstantI", "GetPixelShaderConstantI",
       "SetPixelShaderConstantB", "GetPixelShaderConstantB", "DrawRectPatch",
       "DrawTriPatch", "DeletePatch", "CreateQuery"});
}

Device* Dev(Ctx& c) { return DeviceOf(hle::Arg(c, 0)); }

// Default render, sampler and texture stage states (D3D9 docs).
void InitDefaults(Device& d) {
  d.material = {};
  d.gfx->SetMaterial(d.material);
  for (const auto& [index, state] : d.lights)
    if (state.enabled) d.gfx->LightEnable(index, false);
  d.lights.clear();
  auto rs = [&](uint32_t s, uint32_t v) { d.rs.Set(s, v); };
  rs(7, d.pp.EnableAutoDepthStencil ? 1 : 0);  // ZENABLE
  rs(8, 3);            // FILLMODE solid
  rs(9, 2);            // SHADEMODE gouraud
  rs(14, 1);           // ZWRITEENABLE
  rs(16, 1);           // LASTPIXEL
  rs(19, 2);           // SRCBLEND one
  rs(20, 1);           // DESTBLEND zero
  rs(22, 3);           // CULLMODE ccw
  rs(23, 4);           // ZFUNC lessequal
  rs(25, 8);           // ALPHAFUNC always
  rs(37, 0x3F800000);  // FOGEND 1.0
  rs(38, 0x3F800000);  // FOGDENSITY 1.0
  rs(53, 1);           // STENCILFAIL keep
  rs(54, 1);           // STENCILZFAIL keep
  rs(55, 1);           // STENCILPASS keep
  rs(56, 8);           // STENCILFUNC always
  rs(58, 0xFFFFFFFF);  // STENCILMASK
  rs(59, 0xFFFFFFFF);  // STENCILWRITEMASK
  rs(60, 0xFFFFFFFF);  // TEXTUREFACTOR
  rs(136, 1);          // CLIPPING
  rs(137, 1);          // LIGHTING
  rs(141, 1);          // COLORVERTEX
  rs(142, 1);          // LOCALVIEWER
  rs(145, 1);          // DIFFUSEMATERIALSOURCE color1
  rs(146, 2);          // SPECULARMATERIALSOURCE color2
  rs(154, 0x3F800000);  // POINTSIZE 1.0
  rs(155, 0x3F800000);  // POINTSIZE_MIN 1.0
  rs(158, 0x3F800000);  // POINTSCALE_A 1.0
  rs(161, 1);          // MULTISAMPLEANTIALIAS
  rs(162, 0xFFFFFFFF);  // MULTISAMPLEMASK
  rs(166, 0x42800000);  // POINTSIZE_MAX 64.0
  rs(168, 0xF);        // COLORWRITEENABLE
  rs(171, 1);          // BLENDOP add
  rs(172, 3);          // POSITIONDEGREE cubic
  rs(173, 1);          // NORMALDEGREE linear
  rs(178, 0x3F800000);  // MINTESSELLATIONLEVEL 1.0
  rs(179, 0x3F800000);  // MAXTESSELLATIONLEVEL 1.0
  rs(182, 0x3F800000);  // ADAPTIVETESS_Z 1.0
  rs(186, 1);          // CCW_STENCILFAIL keep
  rs(187, 1);          // CCW_STENCILZFAIL keep
  rs(188, 1);          // CCW_STENCILPASS keep
  rs(189, 8);          // CCW_STENCILFUNC always
  rs(190, 0xF);        // COLORWRITEENABLE1
  rs(191, 0xF);        // COLORWRITEENABLE2
  rs(192, 0xF);        // COLORWRITEENABLE3
  rs(193, 0xFFFFFFFF);  // BLENDFACTOR
  rs(207, 2);          // SRCBLENDALPHA one
  rs(208, 1);          // DESTBLENDALPHA zero
  rs(209, 1);          // BLENDOPALPHA add
  for (auto& s : d.ss) {
    s[1] = s[2] = s[3] = 1;  // ADDRESSU/V/W wrap
    s[5] = s[6] = 1;         // MAGFILTER, MINFILTER point
    s[7] = 0;                // MIPFILTER none
    s[10] = 1;               // MAXANISOTROPY
  }
  d.SamplerStatesChanged();
  for (int s = 0; s < 8; s++) {
    d.tss[s][1] = s == 0 ? 4 : 1;  // COLOROP modulate / disable
    d.tss[s][2] = 2;               // COLORARG1 texture
    d.tss[s][3] = 1;               // COLORARG2 current
    d.tss[s][4] = s == 0 ? 2 : 1;  // ALPHAOP selectarg1 / disable
    d.tss[s][5] = 2;
    d.tss[s][6] = 1;
    d.tss[s][11] = uint32_t(s);    // TEXCOORDINDEX
    d.tss[s][26] = d.tss[s][27] = d.tss[s][28] = 1;  // COLORARG0/ALPHAARG0/RESULTARG current
  }
}

// The swap chain's size and format from the present parameters (zero
// sizes mean the window's client area in windowed mode), written back as
// Windows does.
void ResolvePresentParams(Device& d) {
  D3DPRESENT_PARAMETERS& p = d.pp;
  if (!p.BackBufferWidth || !p.BackBufferHeight) {
    int w = 0, h = 0;
    ClientAreaSize(d.hwnd, &w, &h);
    if (!p.BackBufferWidth) p.BackBufferWidth = UINT(w > 0 ? w : 640);
    if (!p.BackBufferHeight) p.BackBufferHeight = UINT(h > 0 ? h : 480);
  }
  if (p.BackBufferFormat == D3DFMT_UNKNOWN) p.BackBufferFormat = D3DFMT_X8R8G8B8;
  if (!p.BackBufferCount) p.BackBufferCount = 1;
}

bool Vsync(const D3DPRESENT_PARAMETERS& p) {
  if (const char* v = Env("VSYNC")) return *v && *v != '0';
  return p.PresentationInterval != D3DPRESENT_INTERVAL_IMMEDIATE;
}

// (Re)creates the swap chain and the implicit surfaces for d.pp, and binds
// them.
void SetUpSwapChain(Device& d, uint32_t self) {
  ResolvePresentParams(d);
  const D3DPRESENT_PARAMETERS& p = d.pp;
  if (!p.Windowed) {
    SetExclusiveMode(d.hwnd, int(p.BackBufferWidth), int(p.BackBufferHeight));
    // Fullscreen shows the device window: some games create it hidden
    // (ShowWindow(SW_HIDE)) and never show it themselves.
    ShowWindowNoActivate(d.hwnd);
  } else {
    SetExclusiveMode(d.hwnd, 0, 0);
  }
  d.gfx->ResetSwapChain(int(p.BackBufferWidth), int(p.BackBufferHeight), Vsync(p));
  d.gfx->SetBackBufferAlpha(p.BackBufferFormat == D3DFMT_A8R8G8B8 || p.BackBufferFormat == 35);  // A2R10G10B10
  for (auto& rt : d.render_targets) Bind(rt, 0);
  Bind(d.depth_stencil, 0);
  if (d.backbuffer) com::Release(d.backbuffer->guest);
  if (d.auto_depth) com::Release(d.auto_depth->guest);
  d.backbuffer.reset();
  d.auto_depth.reset();
  NewSurface(d, self, Surface::Kind::BackBuffer, p.BackBufferWidth,
             p.BackBufferHeight, p.BackBufferFormat, D3DUSAGE_RENDERTARGET,
             D3DPOOL_DEFAULT, &d.backbuffer);
  Bind(d.render_targets[0], d.backbuffer->guest);
  if (p.EnableAutoDepthStencil) {
    NewSurface(d, self, Surface::Kind::DepthStencil, p.BackBufferWidth,
               p.BackBufferHeight, p.AutoDepthStencilFormat,
               D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT, &d.auto_depth);
    Bind(d.depth_stencil, d.auto_depth->guest);
  }
  d.viewport = {0, 0, p.BackBufferWidth, p.BackBufferHeight, 0.0f, 1.0f};
  d.scissor = {0, 0, LONG(p.BackBufferWidth), LONG(p.BackBufferHeight)};
}

// Releases everything bound to the device (Reset, last Release).
void UnbindAll(Device& d) {
  for (auto& t : d.textures) Bind(t, 0);
  for (Device::Stream& st : d.streams) {
    Bind(st.buffer, 0);
    st = {};
  }
  Bind(d.indices, 0);
  Bind(d.decl, 0);
  Bind(d.vs, 0);
  Bind(d.ps, 0);
}

// LightEnable on an index with no light yet creates this: a white
// directional light pointing down +Z.
gfx::Light DefaultLight() {
  gfx::Light light{};
  light.type = 3;
  light.diffuse = {1, 1, 1, 0};
  light.direction[2] = 1;
  return light;
}

}  // namespace

// Defined outside the anonymous namespace: Device holds a recording block
// of it (d3d9_impl.h). A custom block (CreateStateBlock) captures the state
// its type names. A recorded block (BeginStateBlock/EndStateBlock) stores
// only the successful state-setting calls made while recording; recording
// does not change the device. Capture on either kind updates values for the
// states already in the block and never adds states.
struct StateBlock final : com::Tagged<com::TagOf("d3d9.StateBlock")> {
  uint32_t device = 0;
  uint32_t type = 1;  // D3DSBT_ALL
  RenderStates rs;
  uint32_t ss[20][14]{}, tss[8][33]{};
  Slot<Texture> textures[20];
  Device::Stream streams[16];
  Slot<Buffer> indices;
  Slot<VertexDecl> decl;
  Slot<Shader> vs, ps;
  uint32_t fvf = 0;
  guest::D3DVIEWPORT9 viewport{};
  guest::D3DRECT scissor{};
  std::map<uint32_t, std::array<float, 16>> transforms;
  gfx::Material material{};
  std::map<uint32_t, Device::LightState> lights;
  float clip_planes[6][4]{};
  float vs_f[256][4]{}, ps_f[224][4]{};
  int32_t vs_i[16][4]{}, ps_i[16][4]{};
  guest::BOOL vs_b[16]{}, ps_b[16]{};

  // A recorded block: only the masks below are applied. The values live in
  // the members above; lights additionally say which of their two fields
  // (light value, enabled) were recorded.
  bool recorded = false;
  bool counted = false;  // in Device::state_blocks
  uint64_t rs_mask[4]{};
  uint64_t ss_mask[20]{};
  uint64_t tss_mask[8]{};
  uint32_t texture_mask = 0;
  uint16_t stream_mask = 0;       // SetStreamSource
  uint16_t stream_freq_mask = 0;  // SetStreamSourceFreq
  bool has_indices = false, has_decl = false, has_vs = false, has_ps = false;
  bool has_fvf = false, has_viewport = false, has_scissor = false;
  bool has_material = false;
  uint16_t clip_mask = 0;
  uint64_t vs_f_mask[4]{}, ps_f_mask[4]{};
  uint16_t vs_i_mask = 0, ps_i_mask = 0, vs_b_mask = 0, ps_b_mask = 0;
  std::map<uint32_t, uint8_t> light_fields;  // bit 0 value, bit 1 enabled

  bool All() const { return type == 1; }
  bool Pixel() const { return type != 3; }
  bool Vertex() const { return type != 2; }

  // Each side acquires its own binding references before dropping old ones.
  // Render targets and depth/stencil bindings are outside D3DSBT_ALL.
  // Native D3D9's Capture updates the stream buffer and stride but not the
  // byte offset; Apply uses the offset the block already holds.
  void CopyBindings(auto& to, const auto& from, bool capture = false) {
    if (All()) {
      for (size_t i = 0; i < std::size(to.textures); ++i)
        Bind(to.textures[i], from.textures[i].guest);
      for (size_t i = 0; i < std::size(to.streams); ++i) {
        Bind(to.streams[i].buffer, from.streams[i].buffer.guest);
        if (!capture) to.streams[i].offset = from.streams[i].offset;
        to.streams[i].stride = from.streams[i].stride;
      }
      Bind(to.indices, from.indices.guest);
    }
    if (Vertex()) {
      for (size_t i = 0; i < std::size(to.streams); ++i)
        to.streams[i].freq = from.streams[i].freq;
      Bind(to.decl, from.decl.guest);
      Bind(to.vs, from.vs.guest);
    }
    if (Pixel()) Bind(to.ps, from.ps.guest);
  }

  void CopyValues(auto& to, const auto& from) {
    if (All()) {
      to.viewport = from.viewport;
      to.scissor = from.scissor;
      to.transforms = from.transforms;
      to.material = from.material;
      std::memcpy(to.clip_planes, from.clip_planes, sizeof clip_planes);
    }
    // Only the texture-stage and sampler states native D3D9 includes in a
    // state block; the others are not captured by any type.
    constexpr uint32_t pixel_stages[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
                                         22, 23, 24, 26, 27, 28};
    constexpr uint32_t vertex_stages[] = {11, 24};
    const std::span<const uint32_t> stages =
        Pixel() ? std::span<const uint32_t>(pixel_stages) : vertex_stages;
    for (size_t i = 0; i < std::size(to.tss); ++i)
      for (uint32_t state : stages) to.tss[i][state] = from.tss[i][state];
    // Pixel blocks own the pixel samplers; a vertex block owns the four
    // vertex samplers. Native D3D9 returns the same sampler values for both
    // in a pixel block, so all 20 slots are captured there.
    if (Pixel()) {
      for (size_t i = 0; i < std::size(to.ss); ++i)
        for (uint32_t state = 1; state < 14; ++state)
          to.ss[i][state] = from.ss[i][state];
    } else {
      for (size_t i = 16; i < std::size(to.ss); ++i)
        for (uint32_t state = 1; state < 14; ++state)
          to.ss[i][state] = from.ss[i][state];
    }
    if (Vertex()) {
      to.fvf = from.fvf;
      std::memcpy(to.vs_f, from.vs_f, sizeof vs_f);
      std::memcpy(to.vs_i, from.vs_i, sizeof vs_i);
      std::memcpy(to.vs_b, from.vs_b, sizeof vs_b);
    }
    if (Pixel()) {
      std::memcpy(to.ps_f, from.ps_f, sizeof ps_f);
      std::memcpy(to.ps_i, from.ps_i, sizeof ps_i);
      std::memcpy(to.ps_b, from.ps_b, sizeof ps_b);
    }
  }

  // ---- recording (BeginStateBlock .. EndStateBlock) -----------------------

  void RecordRenderState(uint32_t s, uint32_t v) {
    rs.v[s] = v;
    rs_mask[s >> 6] |= 1ull << (s & 63);
  }
  void RecordSamplerState(uint32_t s, uint32_t t, uint32_t v) {
    ss[s][t] = v;
    ss_mask[s] |= 1ull << t;
  }
  void RecordTextureStageState(uint32_t s, uint32_t t, uint32_t v) {
    tss[s][t] = v;
    tss_mask[s] |= 1ull << t;
  }
  void RecordTexture(uint32_t i, uint32_t texture) {
    Bind(textures[i], texture);
    texture_mask |= 1u << i;
  }
  void RecordStreamSource(uint32_t i, uint32_t buffer, uint32_t offset, uint32_t stride) {
    Bind(streams[i].buffer, buffer);
    streams[i].offset = offset;
    streams[i].stride = stride;
    stream_mask |= uint16_t(1u << i);
  }
  void RecordStreamSourceFreq(uint32_t i, uint32_t freq) {
    streams[i].freq = freq;
    stream_freq_mask |= uint16_t(1u << i);
  }
  void RecordIndices(uint32_t value) {
    Bind(indices, value);
    has_indices = true;
  }
  // SetVertexDeclaration and SetFVF each clear the other; a recorded block
  // keeps only the last call, so Apply reproduces its effect without
  // capturing an implicit state during Capture.
  void RecordVertexDeclaration(uint32_t value) {
    Bind(decl, value);
    has_decl = true;
    has_fvf = false;
    fvf = 0;
  }
  void RecordFVF(uint32_t value) {
    Bind(decl, 0);
    has_decl = false;
    has_fvf = true;
    fvf = value;
  }
  void RecordVertexShader(uint32_t value) {
    Bind(vs, value);
    has_vs = true;
  }
  void RecordPixelShader(uint32_t value) {
    Bind(ps, value);
    has_ps = true;
  }
  void RecordViewport(const guest::D3DVIEWPORT9& value) {
    viewport = value;
    has_viewport = true;
  }
  void RecordScissor(const guest::D3DRECT& value) {
    scissor = value;
    has_scissor = true;
  }
  void RecordTransform(uint32_t state, const std::array<float, 16>& matrix) {
    transforms[state] = matrix;
  }
  void RecordMaterial(const gfx::Material& value) {
    material = value;
    has_material = true;
  }
  void RecordClipPlane(uint32_t i, const float* plane) {
    std::memcpy(clip_planes[i], plane, sizeof clip_planes[i]);
    clip_mask |= uint16_t(1u << i);
  }
  void RecordLight(uint32_t index, const gfx::Light& light) {
    lights[index].light = light;
    light_fields[index] |= 1;
  }
  void RecordLightEnable(uint32_t index, bool enabled) {
    lights[index].enabled = enabled;
    light_fields[index] |= 2;
  }
  static void RecordFloatConstants(float (*regs)[4], uint64_t* mask,
                                   uint32_t start, uint32_t count, const void* src) {
    if (!count) return;
    std::memcpy(regs[start], src, size_t(count) * sizeof(float) * 4);
    uint32_t* u = reinterpret_cast<uint32_t*>(regs[start]);
    for (size_t i = 0; i < size_t(count) * 4; ++i)
      if ((u[i] & 0x7FFFFFFFu) > 0x7F800000u) u[i] = 0;
    for (uint32_t i = 0; i < count; ++i) mask[(start + i) >> 6] |= 1ull << ((start + i) & 63);
  }
  static void RecordIntConstants(int32_t (*regs)[4], uint16_t& mask,
                                 uint32_t start, uint32_t count, const void* src) {
    if (!count) return;
    std::memcpy(regs[start], src, size_t(count) * sizeof(int32_t) * 4);
    for (uint32_t i = 0; i < count; ++i) mask |= uint16_t(1u << (start + i));
  }
  static void RecordBoolConstants(guest::BOOL* regs, uint16_t& mask,
                                  uint32_t start, uint32_t count, const void* src) {
    if (!count) return;
    std::memcpy(&regs[start], src, size_t(count) * sizeof(guest::BOOL));
    for (uint32_t i = 0; i < count; ++i) mask |= uint16_t(1u << (start + i));
  }
  void RecordVertexFloatConstants(uint32_t start, uint32_t count, const void* src) {
    RecordFloatConstants(vs_f, vs_f_mask, start, count, src);
  }
  void RecordPixelFloatConstants(uint32_t start, uint32_t count, const void* src) {
    RecordFloatConstants(ps_f, ps_f_mask, start, count, src);
  }
  void RecordVertexIntConstants(uint32_t start, uint32_t count, const void* src) {
    RecordIntConstants(vs_i, vs_i_mask, start, count, src);
  }
  void RecordPixelIntConstants(uint32_t start, uint32_t count, const void* src) {
    RecordIntConstants(ps_i, ps_i_mask, start, count, src);
  }
  void RecordVertexBoolConstants(uint32_t start, uint32_t count, const void* src) {
    RecordBoolConstants(vs_b, vs_b_mask, start, count, src);
  }
  void RecordPixelBoolConstants(uint32_t start, uint32_t count, const void* src) {
    RecordBoolConstants(ps_b, ps_b_mask, start, count, src);
  }

  // ---- capture ------------------------------------------------------------

  void Capture(const Device& d, bool recapture = false) {
    if (recorded) {
      CaptureRecorded(d);
      return;
    }
    CopyValues(*this, d);
    CopyBindings(*this, d, recapture);
    // A predefined block keeps the lights it was created with; Capture only
    // refreshes their values (native D3D9 does not add lights created later).
    for (auto& [index, state] : lights) {
      const auto found = d.lights.find(index);
      if (found != d.lights.end()) state = found->second;
    }
    rs = d.rs;
  }

  void CaptureRecorded(const Device& d) {
    for (uint32_t i = 0; i < 256; ++i)
      if (rs_mask[i >> 6] & (1ull << (i & 63))) rs.v[i] = d.rs[i];
    for (uint32_t s = 0; s < std::size(ss); ++s)
      for (uint32_t t = 0; t < std::size(ss[s]); ++t)
        if (ss_mask[s] & (1ull << t)) ss[s][t] = d.ss[s][t];
    for (uint32_t s = 0; s < std::size(tss); ++s)
      for (uint32_t t = 0; t < std::size(tss[s]); ++t)
        if (tss_mask[s] & (1ull << t)) tss[s][t] = d.tss[s][t];
    for (uint32_t i = 0; i < std::size(textures); ++i)
      if (texture_mask & (1u << i)) Bind(textures[i], d.textures[i].guest);
    for (uint32_t i = 0; i < std::size(streams); ++i) {
      if (stream_mask & (1u << i)) {
        Bind(streams[i].buffer, d.streams[i].buffer.guest);
        // Native Capture leaves the block's stream offset unchanged.
        streams[i].stride = d.streams[i].stride;
      }
      if (stream_freq_mask & (1u << i)) streams[i].freq = d.streams[i].freq;
    }
    if (has_indices) Bind(indices, d.indices.guest);
    if (has_decl) Bind(decl, d.decl.guest);
    if (has_vs) Bind(vs, d.vs.guest);
    if (has_ps) Bind(ps, d.ps.guest);
    if (has_fvf) fvf = d.fvf;
    if (has_viewport) viewport = d.viewport;
    if (has_scissor) scissor = d.scissor;
    for (auto& [index, matrix] : transforms) {
      const auto found = d.transforms.find(index);
      if (found != d.transforms.end()) matrix = found->second;
    }
    if (has_material) material = d.material;
    for (auto& [index, state] : lights) {
      const auto found = d.lights.find(index);
      if (found == d.lights.end()) continue;
      const uint8_t fields = light_fields[index];
      if (fields & 1) state.light = found->second.light;
      if (fields & 2) state.enabled = found->second.enabled;
    }
    for (uint32_t i = 0; i < std::size(clip_planes); ++i)
      if (clip_mask & (1u << i))
        std::memcpy(clip_planes[i], d.clip_planes[i], sizeof clip_planes[i]);
    for (uint32_t i = 0; i < std::size(vs_f); ++i)
      if (vs_f_mask[i >> 6] & (1ull << (i & 63)))
        std::memcpy(vs_f[i], d.vs_f[i], sizeof vs_f[i]);
    for (uint32_t i = 0; i < std::size(ps_f); ++i)
      if (ps_f_mask[i >> 6] & (1ull << (i & 63)))
        std::memcpy(ps_f[i], d.ps_f[i], sizeof ps_f[i]);
    for (uint32_t i = 0; i < std::size(vs_i); ++i)
      if (vs_i_mask & (1u << i)) std::memcpy(vs_i[i], d.vs_i[i], sizeof vs_i[i]);
    for (uint32_t i = 0; i < std::size(ps_i); ++i)
      if (ps_i_mask & (1u << i)) std::memcpy(ps_i[i], d.ps_i[i], sizeof ps_i[i]);
    for (uint32_t i = 0; i < std::size(vs_b); ++i)
      if (vs_b_mask & (1u << i)) vs_b[i] = d.vs_b[i];
    for (uint32_t i = 0; i < std::size(ps_b); ++i)
      if (ps_b_mask & (1u << i)) ps_b[i] = d.ps_b[i];
  }

  // ---- apply --------------------------------------------------------------

  void ApplyRecorded(Device& d) {
    for (uint32_t i = 0; i < 256; ++i)
      if (rs_mask[i >> 6] & (1ull << (i & 63))) d.rs.Set(i, rs[i]);
    for (uint32_t s = 0; s < std::size(ss); ++s) {
      if (!ss_mask[s]) continue;
      for (uint32_t t = 0; t < std::size(ss[s]); ++t)
        if (ss_mask[s] & (1ull << t)) d.ss[s][t] = ss[s][t];
      d.ss_version[s] = ++d.ss_serial;
    }
    for (uint32_t s = 0; s < std::size(tss); ++s)
      for (uint32_t t = 0; t < std::size(tss[s]); ++t)
        if (tss_mask[s] & (1ull << t)) d.tss[s][t] = tss[s][t];
    for (uint32_t i = 0; i < std::size(textures); ++i)
      if (texture_mask & (1u << i)) Bind(d.textures[i], textures[i].guest);
    for (uint32_t i = 0; i < std::size(streams); ++i) {
      if (stream_mask & (1u << i)) {
        Bind(d.streams[i].buffer, streams[i].buffer.guest);
        d.streams[i].offset = streams[i].offset;
        d.streams[i].stride = streams[i].stride;
      }
      if (stream_freq_mask & (1u << i)) d.streams[i].freq = streams[i].freq;
    }
    if (has_indices) Bind(d.indices, indices.guest);
    if (has_decl) {
      Bind(d.decl, decl.guest);
      d.fvf = 0;
    }
    if (has_vs) Bind(d.vs, vs.guest);
    if (has_ps) Bind(d.ps, ps.guest);
    if (has_fvf) {
      Bind(d.decl, 0);
      d.fvf = fvf;
    }
    if (has_viewport) d.viewport = viewport;
    if (has_scissor) d.scissor = scissor;
    for (const auto& [index, matrix] : transforms) d.transforms[index] = matrix;
    if (has_material) {
      d.material = material;
      d.gfx->SetMaterial(material);
    }
    for (const auto& [index, state] : lights) {
      const uint8_t fields = light_fields[index];
      if (fields & 2) {
        auto [it, inserted] = d.lights.try_emplace(index);
        if (inserted) {
          it->second.light = DefaultLight();
          d.gfx->SetLight(index, it->second.light);
        }
        it->second.enabled = state.enabled;
        d.gfx->LightEnable(index, state.enabled);
      }
      if (fields & 1) {
        d.lights[index].light = state.light;
        d.gfx->SetLight(index, state.light);
      }
    }
    for (uint32_t i = 0; i < std::size(clip_planes); ++i)
      if (clip_mask & (1u << i)) {
        std::memcpy(d.clip_planes[i], clip_planes[i], sizeof clip_planes[i]);
        d.gfx->SetClipPlane(i, clip_planes[i]);
      }
    for (uint32_t i = 0; i < std::size(vs_f); ++i)
      if (vs_f_mask[i >> 6] & (1ull << (i & 63)))
        std::memcpy(d.vs_f[i], vs_f[i], sizeof vs_f[i]);
    for (uint32_t i = 0; i < std::size(ps_f); ++i)
      if (ps_f_mask[i >> 6] & (1ull << (i & 63)))
        std::memcpy(d.ps_f[i], ps_f[i], sizeof ps_f[i]);
    for (uint32_t i = 0; i < std::size(vs_i); ++i)
      if (vs_i_mask & (1u << i)) std::memcpy(d.vs_i[i], vs_i[i], sizeof vs_i[i]);
    for (uint32_t i = 0; i < std::size(ps_i); ++i)
      if (ps_i_mask & (1u << i)) std::memcpy(d.ps_i[i], ps_i[i], sizeof ps_i[i]);
    for (uint32_t i = 0; i < std::size(vs_b); ++i)
      if (vs_b_mask & (1u << i)) d.vs_b[i] = vs_b[i];
    for (uint32_t i = 0; i < std::size(ps_b); ++i)
      if (ps_b_mask & (1u << i)) d.ps_b[i] = ps_b[i];
    if (std::any_of(std::begin(vs_f_mask), std::end(vs_f_mask),
                    [](uint64_t m) { return m != 0; }))
      ++d.vs_f_version;
    if (std::any_of(std::begin(ps_f_mask), std::end(ps_f_mask),
                    [](uint64_t m) { return m != 0; }))
      ++d.ps_f_version;
    if (vs_i_mask || vs_b_mask) ++d.vs_ib_version;
    if (ps_i_mask || ps_b_mask) ++d.ps_ib_version;
  }

  void Apply(Device& d) {
    if (recorded) {
      ApplyRecorded(d);
      return;
    }
    CopyValues(d, *this);
    CopyBindings(d, *this);
    if (All()) {
      for (uint32_t i = 0; i < std::size(rs.v); ++i) d.rs.Set(i, rs[i]);
      d.gfx->SetMaterial(d.material);
      for (uint32_t i = 0; i < std::size(d.clip_planes); ++i)
        d.gfx->SetClipPlane(i, d.clip_planes[i]);
    } else {
      // Native D3D9 masks (SetRenderState/Apply/GetRenderState). Some
      // members, e.g. FOGENABLE and SHADEMODE, differ from the SDK tables.
      constexpr uint8_t pixel_states[] = {
          7, 8, 9, 14, 15, 16, 19, 20, 23, 24, 25, 26, 27, 36, 37, 38, 40,
          52, 53, 54, 55, 56, 57, 58, 59, 60, 128, 129, 130, 131, 132, 133, 134, 135,
          168, 171, 174, 175, 176, 185, 186, 187, 188, 189, 190, 191, 192, 193,
          194, 195, 198, 199, 200, 201, 202, 203, 204, 205, 206, 207, 208, 209};
      constexpr uint8_t vertex_states[] = {
          9, 22, 28, 29, 34, 35, 36, 37, 38, 48, 136, 137, 139, 140, 141, 142, 143,
          145, 146, 147, 148, 151, 152, 154, 155, 156, 157, 158, 159, 160, 161,
          162, 163, 166, 167, 170, 172, 173, 178, 179, 180, 181, 182, 183, 184};
      const std::span<const uint8_t> states =
          Pixel() ? std::span<const uint8_t>(pixel_states) : vertex_states;
      for (uint32_t state : states) d.rs.Set(state, rs[state]);
    }
    if (Pixel() || Vertex()) d.SamplerStatesChanged();
    if (Pixel()) {
      ++d.ps_f_version;
      ++d.ps_ib_version;
    }
    if (Vertex()) {
      ++d.vs_f_version;
      ++d.vs_ib_version;
    }
    for (const auto& [index, state] : lights) {
      d.lights[index] = state;
      d.gfx->SetLight(index, state.light);
      d.gfx->LightEnable(index, state.enabled);
    }
  }

  void Unbind() {
    for (uint32_t i = 0; i < std::size(textures); ++i)
      if (!recorded || (texture_mask & (1u << i))) Bind(textures[i], 0);
    for (uint32_t i = 0; i < std::size(streams); ++i)
      if (!recorded || (stream_mask & (1u << i))) Bind(streams[i].buffer, 0);
    if (!recorded || has_indices) Bind(indices, 0);
    if (!recorded || has_decl) Bind(decl, 0);
    if (!recorded || has_vs) Bind(vs, 0);
    if (!recorded || has_ps) Bind(ps, 0);
  }

  void PrepareForShutdown() override { Unbind(); }

  ~StateBlock() override {
    Unbind();
    if (counted) {
      if (Device* d = com::As<Device>(device))
        if (d->state_blocks) --d->state_blocks;
    }
  }
};

void Device::PrepareForShutdown() {
  recording.reset();  // its destructor unbinds the unfinished recording
  UnbindAll(*this);
  for (auto& rt : render_targets) Bind(rt, 0);
  Bind(depth_stencil, 0);
}

void RecordTexture(Device& d, uint32_t sampler, uint32_t texture) {
  if (d.recording) d.recording->RecordTexture(sampler, texture);
}
void RecordStreamSource(Device& d, uint32_t stream, uint32_t buffer,
                        uint32_t offset, uint32_t stride) {
  if (d.recording) d.recording->RecordStreamSource(stream, buffer, offset, stride);
}
void RecordStreamSourceFreq(Device& d, uint32_t stream, uint32_t freq) {
  if (d.recording) d.recording->RecordStreamSourceFreq(stream, freq);
}
void RecordIndices(Device& d, uint32_t indices) {
  if (d.recording) d.recording->RecordIndices(indices);
}
void RecordVertexDeclaration(Device& d, uint32_t decl) {
  if (d.recording) d.recording->RecordVertexDeclaration(decl);
}
void RecordVertexShader(Device& d, uint32_t shader) {
  if (d.recording) d.recording->RecordVertexShader(shader);
}
void RecordPixelShader(Device& d, uint32_t shader) {
  if (d.recording) d.recording->RecordPixelShader(shader);
}
void RecordVertexFloatConstants(Device& d, uint32_t start, uint32_t count, const void* src) {
  if (d.recording) d.recording->RecordVertexFloatConstants(start, count, src);
}
void RecordVertexIntConstants(Device& d, uint32_t start, uint32_t count, const void* src) {
  if (d.recording) d.recording->RecordVertexIntConstants(start, count, src);
}
void RecordVertexBoolConstants(Device& d, uint32_t start, uint32_t count, const void* src) {
  if (d.recording) d.recording->RecordVertexBoolConstants(start, count, src);
}
void RecordPixelFloatConstants(Device& d, uint32_t start, uint32_t count, const void* src) {
  if (d.recording) d.recording->RecordPixelFloatConstants(start, count, src);
}
void RecordPixelIntConstants(Device& d, uint32_t start, uint32_t count, const void* src) {
  if (d.recording) d.recording->RecordPixelIntConstants(start, count, src);
}
void RecordPixelBoolConstants(Device& d, uint32_t start, uint32_t count, const void* src) {
  if (d.recording) d.recording->RecordPixelBoolConstants(start, count, src);
}

namespace {

uint32_t StateBlockVtable() {
  return com::Vtable("d3d9.dll", "IDirect3DStateBlock9",
                     {"QueryInterface", "AddRef", "Release", "GetDevice", "Capture", "Apply"});
}

int g_perf_level = 0;

}  // namespace

uint32_t QueryInterfaceFor(Ctx& c, const guest::GUID& iid) {
  if (com::GuidEq(hle::Arg(c, 1), iid) || com::GuidEq(hle::Arg(c, 1), kIID_IUnknown)) {
    com::AddRef(hle::Arg(c, 0));
    Wr32(hle::Arg(c, 2), hle::Arg(c, 0));
    return D3D_OK;
  }
  Wr32(hle::Arg(c, 2), 0);
  return com::kE_NOINTERFACE;
}

PerfCounts g_perf;

Device* DeviceOf(uint32_t self) {
  Device* d = com::As<Device>(self);
  if (!d) FatalF("IDirect3DDevice9 call on unknown object %08X", self);
  return d;
}

int SamplerIndex(uint32_t s) {
  if (s < 16) return int(s);
  // D3DVERTEXTEXTURESAMPLER0-3 (D3DDMAPSAMPLER, 256, is the one before them).
  if (s >= 257 && s <= 260) return int(s - 241);
  return -1;
}

void CountBind(bool same) {
  if (!perf::On()) return;
  g_perf.binds.fetch_add(1, std::memory_order_relaxed);
  if (same) g_perf.rebinds.fetch_add(1, std::memory_order_relaxed);
}

// A bound texture level holds its texture, as the level's own references do.
void BindByGuest(uint32_t old_guest, uint32_t obj) {
  if (obj) com::AddRef(SurfaceRefTarget(obj));
  if (old_guest) com::Release(SurfaceRefTarget(old_guest));
}

void CheckBindings(const Device& d) {
  auto check = [&](const auto& slot, const char* what, int i) {
    using T = std::remove_pointer_t<decltype(slot.obj)>;
    if (slot.obj != com::As<T>(slot.guest))
      FatalF("d3d9: bound %s %d (%08X) is host object %p, the table says %p", what, i, slot.guest,
             static_cast<const void*>(slot.obj), static_cast<const void*>(com::As<T>(slot.guest)));
  };
  for (int i = 0; i < 4; i++) check(d.render_targets[i], "render target", i);
  check(d.depth_stencil, "depth stencil", 0);
  for (int i = 0; i < 20; i++) check(d.textures[i], "texture", i);
  for (int i = 0; i < 16; i++) check(d.streams[i].buffer, "stream", i);
  check(d.indices, "index buffer", 0);
  check(d.decl, "vertex declaration", 0);
  check(d.vs, "vertex shader", 0);
  check(d.ps, "pixel shader", 0);
}

}  // namespace recomp::d3d9

namespace recomp::hle {
namespace {

using namespace d3d9;
using namespace guest;

HLE("d3d9.dll", Direct3DCreate9, 1) {
  std::fprintf(stderr, "d3d9: Direct3DCreate9(SDK %u)\n", uint32_t(Arg(c, 0)));
  EnsureSdlVideo();
  return com::Publish(std::make_shared<Direct3D>(), Direct3DVtable());
}

// The PIX event markers: the nesting level the event starts / ends in.
HLE("d3d9.dll", D3DPERF_BeginEvent, 2) { return uint32_t(g_perf_level++); }
HLE("d3d9.dll", D3DPERF_EndEvent, 0) {
  if (g_perf_level > 0) g_perf_level--;
  return uint32_t(g_perf_level);
}
HLE("d3d9.dll", D3DPERF_SetMarker, 2) { return 0; }
HLE("d3d9.dll", D3DPERF_SetRegion, 2) { return 0; }
HLE("d3d9.dll", D3DPERF_QueryRepeatFrame, 0) { return 0; }
HLE("d3d9.dll", D3DPERF_SetOptions, 1) { return 0; }
HLE("d3d9.dll", D3DPERF_GetStatus, 0) { return 0; }  // no profiler attached

// ---- IDirect3D9 ------------------------------------------------------------------

HLE_NAMED("d3d9.dll", "IDirect3D9::QueryInterface", D3D9_QueryInterface, 3) {
  return QueryInterfaceFor(c, kIID_IDirect3D9);
}
HLE_NAMED("d3d9.dll", "IDirect3D9::AddRef", D3D9_AddRef, 1) { return com::AddRef(Arg(c, 0)); }
HLE_NAMED("d3d9.dll", "IDirect3D9::Release", D3D9_Release, 1) { return com::Release(Arg(c, 0)); }
HLE_NAMED("d3d9.dll", "IDirect3D9::GetAdapterCount", D3D9_GetAdapterCount, 1) { return 1; }

HLE_NAMED("d3d9.dll", "IDirect3D9::GetAdapterIdentifier", D3D9_GetAdapterIdentifier, 4) {
  if (Arg(c, 1) != 0) return D3DERR_INVALIDCALL;
  D3DADAPTER_IDENTIFIER9* id = G<D3DADAPTER_IDENTIFIER9>(Arg(c, 3));
  std::memset(id, 0, sizeof *id);
  std::snprintf(id->Driver, sizeof id->Driver, "recomp_d3d9.dll");
  if (!Game().gpu_description.empty())
    std::snprintf(id->Description, sizeof id->Description, "%s", Game().gpu_description.c_str());
  else
    std::snprintf(id->Description, sizeof id->Description, "x86recomp Direct3D 9 (%s)",
                  GfxBackend() == gfx::Backend::Gpu     ? "SDL_GPU"
                  : GfxBackend() == gfx::Backend::Metal ? "Metal"
                                                        : "dxvk-native");
  id->VendorId = Game().gpu_vendor_id;
  id->DeviceId = Game().gpu_device_id;
  std::snprintf(id->DeviceName, sizeof id->DeviceName, "\\\\.\\DISPLAY1");
  // 9.18.13.0 (a driver version of the D3D9 era).
  id->DriverVersionHighPart = (9u << 16) | 18u;
  id->DriverVersionLowPart = (13u << 16) | 0u;
  id->DeviceIdentifier = {0x7B2D3B1A, 0x5C8E, 0x4F4D, {0x9A, 0x1E, 0x52, 0x45, 0x43, 0x4F, 0x4D, 0x50}};
  id->WHQLLevel = 1;
  return D3D_OK;
}

void FillMode(D3DDISPLAYMODE* m, int w, int h, uint32_t fmt, uint32_t hz = 0) {
  m->Width = UINT(w);
  m->Height = UINT(h);
  m->RefreshRate = hz ? hz : DesktopRefreshRate();
  m->Format = fmt;
}

HLE_NAMED("d3d9.dll", "IDirect3D9::GetAdapterModeCount", D3D9_GetAdapterModeCount, 3) {
  if (Arg(c, 1) != 0 || !IsDisplayFormat(Arg(c, 2))) return 0;
  return uint32_t(DisplayModeSizes().size());
}

HLE_NAMED("d3d9.dll", "IDirect3D9::EnumAdapterModes", D3D9_EnumAdapterModes, 5) {
  uint32_t fmt = Arg(c, 2), i = Arg(c, 3);
  std::vector<ModeSize> modes = DisplayModeSizes();
  if (Arg(c, 1) != 0 || !IsDisplayFormat(fmt) || i >= modes.size())
    return D3DERR_INVALIDCALL;
  FillMode(G<D3DDISPLAYMODE>(Arg(c, 4)), modes[i].w, modes[i].h, fmt);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3D9::GetAdapterDisplayMode", D3D9_GetAdapterDisplayMode, 3) {
  if (Arg(c, 1) != 0) return D3DERR_INVALIDCALL;
  int w = 0, h = 0;
  DesktopSize(&w, &h);
  FillMode(G<D3DDISPLAYMODE>(Arg(c, 2)), w, h, D3DFMT_X8R8G8B8);
  return D3D_OK;
}

// (Adapter, DevType, AdapterFormat, BackBufferFormat, Windowed)
HLE_NAMED("d3d9.dll", "IDirect3D9::CheckDeviceType", D3D9_CheckDeviceType, 6) {
  uint32_t adapter_fmt = Arg(c, 3), bb_fmt = Arg(c, 4);
  bool ok = Arg(c, 1) == 0 && Arg(c, 2) == 1 && IsDisplayFormat(adapter_fmt) &&
            (bb_fmt == D3DFMT_UNKNOWN || IsBackBufferFormat(bb_fmt));
  RECOMP_TRACE("  CheckDeviceType(%u, %u, %u) -> %s\n", adapter_fmt, bb_fmt,
               uint32_t(Arg(c, 5)), ok ? "ok" : "not available");
  return ok ? D3D_OK : D3DERR_NOTAVAILABLE;
}

// (Adapter, DeviceType, AdapterFormat, Usage, RType, CheckFormat)
HLE_NAMED("d3d9.dll", "IDirect3D9::CheckDeviceFormat", D3D9_CheckDeviceFormat, 7) {
  uint32_t usage = Arg(c, 4), rtype = Arg(c, 5), fmt = Arg(c, 6);
  if (fmt == D3DFMT_NULL) {
    // A colour-less render target: only the depth/stencil attachment is used.
    const bool ok = Arg(c, 1) == 0 && usage == D3DUSAGE_RENDERTARGET &&
                    (rtype == D3DRTYPE_SURFACE || rtype == D3DRTYPE_TEXTURE);
    RECOMP_TRACE("  CheckDeviceFormat(usage %X, rtype %u, fmt NULL) -> %s\n", usage,
                 rtype, ok ? "ok" : "not available");
    return ok ? D3D_OK : D3DERR_NOTAVAILABLE;
  }
  gfx::Format f = FormatFromD3D(fmt);
  bool ok = Arg(c, 1) == 0 && f != gfx::Format::Unknown && f != gfx::Format::P8;
  // D3D9 D32 is integer UNORM; SDL_GPU's D32_FLOAT is not equivalent.
  // Conservatively reject the exact D32 format until its semantics are implemented.
  if (ok && fmt == D3DFMT_D32 && rtype == D3DRTYPE_SURFACE) ok = false;
  if (ok && IsDepthFormat(f))
    ok = (usage & D3DUSAGE_DEPTHSTENCIL) &&
         (rtype == D3DRTYPE_SURFACE || (rtype == D3DRTYPE_TEXTURE && fmt == D3DFMT_INTZ));
  else if (ok && (usage & D3DUSAGE_DEPTHSTENCIL))
    ok = false;
  if (ok && (usage & D3DUSAGE_RENDERTARGET)) ok = IsRenderTargetFormat(fmt);
  if (ok && (usage & (D3DUSAGE_QUERY_SRGBREAD | D3DUSAGE_QUERY_SRGBWRITE)))
    ok = false;
  // Vertex shaders sample textures through the same translation as pixel
  // shaders, including block-compressed formats: the host backend can do it
  // even though D3D9-era hardware could not, and titles probe for it to pick
  // a rendering tier.
  if (ok && rtype != D3DRTYPE_SURFACE && rtype != D3DRTYPE_TEXTURE &&
      rtype != D3DRTYPE_CUBETEXTURE)
    ok = false;
  if (ok && fmt == D3DFMT_G16R16) {
    const auto caps = RG16Caps();
    if (rtype == D3DRTYPE_CUBETEXTURE)
      ok = caps.cube && !(usage & D3DUSAGE_RENDERTARGET);
    if (rtype == D3DRTYPE_TEXTURE)
      ok = caps.texture;
  }
  RECOMP_TRACE("  CheckDeviceFormat(usage %X, rtype %u, fmt %X) -> %s\n", usage,
               rtype, fmt, ok ? "ok" : "not available");
  if (!ok) return D3DERR_NOTAVAILABLE;
  // The base format remains usable, but the runtime does not generate mips.
  constexpr uint32_t kNoAutoGen = 0x0876086f;  // D3DOK_NOAUTOGEN
  return (usage & D3DUSAGE_AUTOGENMIPMAP) ? kNoAutoGen : D3D_OK;
}

// (Adapter, DeviceType, SurfaceFormat, Windowed, MultiSampleType,
// pQualityLevels): no multisampling yet.
HLE_NAMED("d3d9.dll", "IDirect3D9::CheckDeviceMultiSampleType", D3D9_CheckDeviceMultiSampleType, 7) {
  uint32_t type = Arg(c, 5), quality = Arg(c, 6);
  if (type == 0) {
    if (quality) Wr32(quality, 1);
    return D3D_OK;
  }
  if (quality) Wr32(quality, 0);
  return D3DERR_NOTAVAILABLE;
}

// (Adapter, DeviceType, AdapterFormat, RenderTargetFormat, DepthStencilFormat)
HLE_NAMED("d3d9.dll", "IDirect3D9::CheckDepthStencilMatch", D3D9_CheckDepthStencilMatch, 6) {
  const uint32_t depth = Arg(c, 5);
  return depth != D3DFMT_D32 && IsDepthFormat(FormatFromD3D(depth)) &&
                 IsRenderTargetFormat(Arg(c, 4))
             ? D3D_OK
             : D3DERR_NOTAVAILABLE;
}

HLE_NAMED("d3d9.dll", "IDirect3D9::GetDeviceCaps", D3D9_GetDeviceCaps, 4) {
  if (Arg(c, 1) != 0 || Arg(c, 2) != 1) return D3DERR_INVALIDCALL;
  *G<D3DCAPS9>(Arg(c, 3)) = Caps();
  return D3D_OK;
}

// (Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPresentationParameters,
// ppReturnedDeviceInterface)
HLE_NAMED("d3d9.dll", "IDirect3D9::CreateDevice", D3D9_CreateDevice, 7) {
  uint32_t focus = Arg(c, 3), behavior = Arg(c, 4), ppp = Arg(c, 5), out = Arg(c, 6);
  if (Arg(c, 1) != 0 || Arg(c, 2) != 1) return D3DERR_INVALIDCALL;
  auto d = std::make_shared<Device>();
  d->d3d = Arg(c, 0);
  d->creation = {0, 1, focus, behavior};
  d->pp = *G<D3DPRESENT_PARAMETERS>(ppp);
  if (d->pp.EnableAutoDepthStencil && d->pp.AutoDepthStencilFormat == D3DFMT_D32) {
    Wr32(out, 0);
    return D3DERR_NOTAVAILABLE;
  }
  d->hwnd = d->pp.hDeviceWindow ? d->pp.hDeviceWindow : focus;
  SDL_Window* w = SdlWindowFor(d->hwnd);
  if (!w) FatalF("d3d9: CreateDevice: no SDL window for hwnd %08X", d->hwnd);
  d->gfx = CreateGfxDevice(w);
  d->buffer_versions = d->gfx->TracksBufferContents();
  if (d->buffer_versions) BufferContentsTracked().store(true, std::memory_order_relaxed);
  SetUpSharedBuffers(*d);
  uint32_t self = com::Publish(d, DeviceVtable());
  com::AddRef(d->d3d);
  SetUpSwapChain(*d, self);
  *G<D3DPRESENT_PARAMETERS>(ppp) = d->pp;
  InitDefaults(*d);
  BindTargets(*d);
  Wr32(out, self);

  if (!(behavior & D3DCREATE_FPU_PRESERVE)) {
    uint16_t cw = x87::ControlWord(c.fpu);
    uint16_t ncw = uint16_t((cw & ~0x0300u) | 0x003F);  // PC=24, mask all
    x87::SetControlWord(c.fpu, ncw);
    std::fprintf(stderr, "d3d9: CreateDevice set the FPU to single precision "
                         "(cw %04X -> %04X)\n", cw, ncw);
  }
  const D3DPRESENT_PARAMETERS& p = d->pp;
  std::fprintf(stderr,
               "d3d9: CreateDevice %ux%u fmt %u x%u %s, depth %s fmt %u, "
               "interval %X, behavior %X\n",
               p.BackBufferWidth, p.BackBufferHeight, p.BackBufferFormat,
               p.BackBufferCount, p.Windowed ? "windowed" : "fullscreen",
               p.EnableAutoDepthStencil ? "auto" : "none",
               p.AutoDepthStencilFormat, p.PresentationInterval, behavior);
  return D3D_OK;
}

// ---- IDirect3DDevice9 --------------------------------------------------------------

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::QueryInterface", D3DDev9_QueryInterface, 3) {
  return QueryInterfaceFor(c, kIID_IDirect3DDevice9);
}
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::AddRef", D3DDev9_AddRef, 1) { return com::AddRef(Arg(c, 0)); }

uint32_t ReleaseDevice(uint32_t self, Device* d) {
  if (d->refs > 1) return com::Release(self);
  // Last reference: what is bound, the implicit surfaces and the
  // IDirect3D9 go with it.
  uint32_t d3d = d->d3d;
  d->PrepareForShutdown();
  if (d->backbuffer) com::Release(d->backbuffer->guest);
  if (d->auto_depth) com::Release(d->auto_depth->guest);
  d->backbuffer.reset();
  d->auto_depth.reset();
  uint32_t left = com::Release(self);
  com::Release(d3d);
  return left;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::Release", D3DDev9_Release, 1) {
  return ReleaseDevice(Arg(c, 0), Dev(c));
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::CreateStateBlock", D3DDev9_CreateStateBlock, 3) {
  Device* d = Dev(c);
  const uint32_t type = Arg(c, 1);
  const uint32_t out = Arg(c, 2);
  if (d->recording || type < 1 || type > 3 || !out) return D3DERR_INVALIDCALL;
  auto block = std::make_shared<StateBlock>();
  block->type = type;
  if (block->Vertex()) block->lights = d->lights;
  block->Capture(*d);
  block->device = Arg(c, 0);
  com::AddRef(block->device);
  block->counted = true;
  ++d->state_blocks;
  Wr32(out, com::Publish(block, StateBlockVtable()));
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::BeginStateBlock", D3DDev9_BeginStateBlock, 1) {
  Device* d = Dev(c);
  if (d->recording) return D3DERR_INVALIDCALL;
  d->recording = std::make_shared<StateBlock>();
  d->recording->recorded = true;
  d->recording->type = 1;
  return D3D_OK;
}

// (ppStateBlock): the calls made since BeginStateBlock. They did not change
// the device; applying the block later does.
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::EndStateBlock", D3DDev9_EndStateBlock, 2) {
  Device* d = Dev(c);
  const uint32_t out = Arg(c, 1);
  if (!d->recording || !out) return D3DERR_INVALIDCALL;
  std::shared_ptr<StateBlock> block = std::move(d->recording);
  d->recording.reset();
  block->device = Arg(c, 0);
  com::AddRef(block->device);
  block->counted = true;
  ++d->state_blocks;
  Wr32(out, com::Publish(block, StateBlockVtable()));
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DStateBlock9::QueryInterface", D3DState9_QueryInterface, 3) {
  return QueryInterfaceFor(c, kIID_IDirect3DStateBlock9);
}

HLE_NAMED("d3d9.dll", "IDirect3DStateBlock9::AddRef", D3DState9_AddRef, 1) {
  return com::AddRef(Arg(c, 0));
}

HLE_NAMED("d3d9.dll", "IDirect3DStateBlock9::Release", D3DState9_Release, 1) {
  const uint32_t self = Arg(c, 0);
  StateBlock* block = com::As<StateBlock>(self);
  if (block->refs > 1) return com::Release(self);
  const uint32_t device = block->device;
  const uint32_t left = com::Release(self);  // ~StateBlock unbinds and uncounts
  ReleaseDevice(device, com::As<Device>(device));
  return left;
}

HLE_NAMED("d3d9.dll", "IDirect3DStateBlock9::GetDevice", D3DState9_GetDevice, 2) {
  const uint32_t out = Arg(c, 1);
  if (!out) return D3DERR_INVALIDCALL;
  const uint32_t device = com::As<StateBlock>(Arg(c, 0))->device;
  com::AddRef(device);
  Wr32(out, device);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DStateBlock9::Capture", D3DState9_Capture, 1) {
  StateBlock* block = com::As<StateBlock>(Arg(c, 0));
  Device* d = com::As<Device>(block->device);
  if (d->recording) return D3DERR_INVALIDCALL;
  block->Capture(*d, true);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DStateBlock9::Apply", D3DState9_Apply, 1) {
  StateBlock* block = com::As<StateBlock>(Arg(c, 0));
  Device* d = com::As<Device>(block->device);
  if (d->recording) return D3DERR_INVALIDCALL;
  block->Apply(*d);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::TestCooperativeLevel", D3DDev9_TestCooperativeLevel, 1) {
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetAvailableTextureMem", D3DDev9_GetAvailableTextureMem, 1) {
  return Game().video_memory_mb << 20;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::EvictManagedResources", D3DDev9_EvictManagedResources, 1) {
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetDirect3D", D3DDev9_GetDirect3D, 2) {
  uint32_t d3d = Dev(c)->d3d;
  com::AddRef(d3d);
  Wr32(Arg(c, 1), d3d);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetDeviceCaps", D3DDev9_GetDeviceCaps, 2) {
  *G<D3DCAPS9>(Arg(c, 1)) = Caps();
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetDisplayMode", D3DDev9_GetDisplayMode, 3) {
  Device* d = Dev(c);
  if (Arg(c, 1) != 0) return D3DERR_INVALIDCALL;
  int w = int(d->pp.BackBufferWidth), h = int(d->pp.BackBufferHeight);
  if (d->pp.Windowed) DesktopSize(&w, &h);
  FillMode(G<D3DDISPLAYMODE>(Arg(c, 2)), w, h, D3DFMT_X8R8G8B8, RefreshRate(d->pp));
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetCreationParameters", D3DDev9_GetCreationParameters, 2) {
  *G<D3DDEVICE_CREATION_PARAMETERS>(Arg(c, 1)) = Dev(c)->creation;
  return D3D_OK;
}

// The D3D cursor is not drawn yet; games that draw their own keep it
// hidden. A visible one with an image is reported once.
void NoteCursor(Device& d) {
  static bool warned = false;
  if (d.cursor_shown && d.cursor_set && !warned) {
    warned = true;
    WarnF("d3d9: the D3D cursor is shown but not drawn yet\n");
  }
}

// (bShow): returns the previous visibility.
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::ShowCursor", D3DDev9_ShowCursor, 2) {
  Device* d = Dev(c);
  bool was = d->cursor_shown;
  d->cursor_shown = Arg(c, 1) != 0;
  NoteCursor(*d);
  return was ? 1 : 0;
}

// (XHotSpot, YHotSpot, pCursorBitmap)
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetCursorProperties", D3DDev9_SetCursorProperties, 4) {
  Device* d = Dev(c);
  if (!Arg(c, 3)) return D3DERR_INVALIDCALL;
  d->cursor_set = true;
  NoteCursor(*d);
  return D3D_OK;
}

// (X, Y, Flags): the D3D cursor follows the host pointer.
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetCursorPosition", D3DDev9_SetCursorPosition, 4) {
  return 0;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetNumberOfSwapChains", D3DDev9_GetNumberOfSwapChains, 1) {
  return 1;
}

// (pPresentationParameters)
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::Reset", D3DDev9_Reset, 2) {
  Device* d = Dev(c);
  // Native D3D9 refuses Reset while a user state block exists (and while a
  // block is being recorded); the application must release them first.
  if (d->recording || d->state_blocks) return D3DERR_INVALIDCALL;
  const auto pp = *G<D3DPRESENT_PARAMETERS>(Arg(c, 1));
  if (pp.EnableAutoDepthStencil && pp.AutoDepthStencilFormat == D3DFMT_D32)
    return D3DERR_NOTAVAILABLE;
  d->pp = pp;
  if (!d->pp.hDeviceWindow) d->pp.hDeviceWindow = d->hwnd;
  UnbindAll(*d);
  SetUpSwapChain(*d, Arg(c, 0));
  *G<D3DPRESENT_PARAMETERS>(Arg(c, 1)) = d->pp;
  d->rs.Clear();
  std::memset(d->ss, 0, sizeof d->ss);
  std::memset(d->tss, 0, sizeof d->tss);
  InitDefaults(*d);
  // Reset loses all state, not just the render states: matrices, clip
  // planes, shader constants and the vertex format go back to defaults.
  d->transforms.clear();
  const float zero_plane[4] = {0, 0, 0, 0};
  for (uint32_t i = 0; i < std::size(d->clip_planes); ++i) {
    std::memcpy(d->clip_planes[i], zero_plane, sizeof zero_plane);
    d->gfx->SetClipPlane(i, d->clip_planes[i]);
  }
  std::memset(d->vs_f, 0, sizeof d->vs_f);
  std::memset(d->ps_f, 0, sizeof d->ps_f);
  std::memset(d->vs_i, 0, sizeof d->vs_i);
  std::memset(d->ps_i, 0, sizeof d->ps_i);
  std::memset(d->vs_b, 0, sizeof d->vs_b);
  std::memset(d->ps_b, 0, sizeof d->ps_b);
  ++d->vs_f_version;
  ++d->ps_f_version;
  ++d->vs_ib_version;
  ++d->ps_ib_version;
  d->fvf = 0;
  d->software_vp = 0;
  BindTargets(*d);
  std::fprintf(stderr, "d3d9: Reset %ux%u %s\n", d->pp.BackBufferWidth,
               d->pp.BackBufferHeight, d->pp.Windowed ? "windowed" : "fullscreen");
  return D3D_OK;
}

// Every 2 s (from either Present): the front end's counters (PerfCounts)
// per frame.
void ReportPerf() {
  static uint64_t t0 = 0, frames = 0;
  const uint64_t now = platform::MonotonicNs();
  if (!t0) t0 = now;
  frames++;
  if (now - t0 < 2000000000u) return;
  auto take = [&](std::atomic<uint64_t>& a) { return double(a.exchange(0, std::memory_order_relaxed)); };
  const double f = double(frames), draws = take(g_perf.draws), ns = take(g_perf.draw_ns);
  const double vs = take(g_perf.standin_vs), ps = take(g_perf.standin_ps);
  const double binds = take(g_perf.binds), rebinds = take(g_perf.rebinds);
  WarnF("d3d9: perf: per frame %.0f draws, %.2f ms in them (%.2f us each), stand-in vs %.1f ps %.1f, "
        "%.0f Binds (%.0f of what was bound)\n",
        draws / f, ns / f / 1e6, draws ? ns / draws / 1e3 : 0.0, vs / f, ps / f, binds / f, rebinds / f);
  t0 = now;
  frames = 0;
}

// (pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion)
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::Present", D3DDev9_Present, 5) {
  Device* d = Dev(c);
  if (perf::On()) ReportPerf();
  MemoryReport();
  PresentFrame(*d->gfx, int(d->pp.BackBufferWidth), int(d->pp.BackBufferHeight));
  return D3D_OK;
}

uint32_t BackBufferOf(Device& d, uint32_t index, uint32_t type, uint32_t out) {
  if (index != 0 || type != 0 || !d.backbuffer) {
    Wr32(out, 0);
    return D3DERR_INVALIDCALL;
  }
  com::AddRef(d.backbuffer->guest);
  Wr32(out, d.backbuffer->guest);
  return D3D_OK;
}

// (iSwapChain, iBackBuffer, Type, ppBackBuffer)
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetBackBuffer", D3DDev9_GetBackBuffer, 5) {
  if (Arg(c, 1) != 0) {
    Wr32(Arg(c, 4), 0);
    return D3DERR_INVALIDCALL;
  }
  return BackBufferOf(*Dev(c), Arg(c, 2), Arg(c, 3), Arg(c, 4));
}

// ---- the implicit swap chain -----------------------------------------------

uint32_t SwapChainVtable() {
  return com::Vtable("d3d9.dll", "IDirect3DSwapChain9",
                     {"QueryInterface", "AddRef", "Release", "Present",
                      "GetFrontBufferData", "GetBackBuffer", "GetRasterStatus",
                      "GetDisplayMode", "GetDevice", "GetPresentParameters"});
}

Device* SwapDev(Ctx& c) {
  SwapChain* s = com::As<SwapChain>(Arg(c, 0));
  if (!s) FatalF("IDirect3DSwapChain9 call on unknown object %08X", uint32_t(Arg(c, 0)));
  return DeviceOf(s->device);
}

// (iSwapChain, ppSwapChain): one swap chain, kept by the device.
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetSwapChain", D3DDev9_GetSwapChain, 3) {
  Device* d = Dev(c);
  if (Arg(c, 1) != 0) {
    Wr32(Arg(c, 2), 0);
    return D3DERR_INVALIDCALL;
  }
  if (!d->swapchain) {
    auto s = std::make_shared<SwapChain>();
    s->device = uint32_t(Arg(c, 0));
    d->swapchain = com::Publish(s, SwapChainVtable());  // the device's reference
  }
  com::AddRef(d->swapchain);
  Wr32(Arg(c, 2), d->swapchain);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DSwapChain9::AddRef", D3DSwap9_AddRef, 1) { return com::AddRef(Arg(c, 0)); }
HLE_NAMED("d3d9.dll", "IDirect3DSwapChain9::Release", D3DSwap9_Release, 1) { return com::Release(Arg(c, 0)); }

// (pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags)
HLE_NAMED("d3d9.dll", "IDirect3DSwapChain9::Present", D3DSwap9_Present, 6) {
  Device* d = SwapDev(c);
  if (perf::On()) ReportPerf();
  MemoryReport();
  PresentFrame(*d->gfx, int(d->pp.BackBufferWidth), int(d->pp.BackBufferHeight));
  return D3D_OK;
}

// (iBackBuffer, Type, ppBackBuffer)
HLE_NAMED("d3d9.dll", "IDirect3DSwapChain9::GetBackBuffer", D3DSwap9_GetBackBuffer, 4) {
  return BackBufferOf(*SwapDev(c), Arg(c, 1), Arg(c, 2), Arg(c, 3));
}

HLE_NAMED("d3d9.dll", "IDirect3DSwapChain9::GetRasterStatus", D3DSwap9_GetRasterStatus, 2) {
  if (!Arg(c, 1)) return D3DERR_INVALIDCALL;
  Device* d = SwapDev(c);
  *G<D3DRASTER_STATUS>(Arg(c, 1)) = RasterStatus(d->pp);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DSwapChain9::GetDisplayMode", D3DSwap9_GetDisplayMode, 2) {
  Device* d = SwapDev(c);
  int w = int(d->pp.BackBufferWidth), h = int(d->pp.BackBufferHeight);
  if (d->pp.Windowed) DesktopSize(&w, &h);
  FillMode(G<D3DDISPLAYMODE>(Arg(c, 1)), w, h, D3DFMT_X8R8G8B8, RefreshRate(d->pp));
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DSwapChain9::GetDevice", D3DSwap9_GetDevice, 2) {
  SwapChain* s = com::As<SwapChain>(Arg(c, 0));
  com::AddRef(s->device);
  Wr32(Arg(c, 1), s->device);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DSwapChain9::GetPresentParameters", D3DSwap9_GetPresentParameters, 2) {
  *G<D3DPRESENT_PARAMETERS>(Arg(c, 1)) = SwapDev(c)->pp;
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetRasterStatus", D3DDev9_GetRasterStatus, 3) {
  if (Arg(c, 1) || !Arg(c, 2)) return D3DERR_INVALIDCALL;
  Device* d = Dev(c);
  *G<D3DRASTER_STATUS>(Arg(c, 2)) = RasterStatus(d->pp);
  return D3D_OK;
}

// (index, ppRenderTarget)
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetRenderTarget", D3DDev9_GetRenderTarget, 3) {
  Device* d = Dev(c);
  uint32_t i = Arg(c, 1);
  if (i >= 4 || !d->render_targets[i].guest) {
    Wr32(Arg(c, 2), 0);
    return i < 4 ? D3DERR_NOTFOUND : D3DERR_INVALIDCALL;
  }
  com::AddRef(SurfaceRefTarget(d->render_targets[i].guest));
  Wr32(Arg(c, 2), d->render_targets[i].guest);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetDepthStencilSurface", D3DDev9_GetDepthStencilSurface, 2) {
  Device* d = Dev(c);
  if (!d->depth_stencil.guest) {
    Wr32(Arg(c, 1), 0);
    return D3DERR_NOTFOUND;
  }
  com::AddRef(SurfaceRefTarget(d->depth_stencil.guest));
  Wr32(Arg(c, 1), d->depth_stencil.guest);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::BeginScene", D3DDev9_BeginScene, 1) {
  Device* d = Dev(c);
  if (d->scene_depth++) return D3DERR_INVALIDCALL;
  d->gfx->BeginScene();
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::EndScene", D3DDev9_EndScene, 1) {
  Device* d = Dev(c);
  if (d->scene_depth == 0) return D3DERR_INVALIDCALL;
  if (--d->scene_depth == 0) d->gfx->EndScene();
  return D3D_OK;
}

// (Count, pRects, Flags, Color, Z, Stencil)
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::Clear", D3DDev9_Clear, 7) {
  Device* d = Dev(c);
  uint32_t count = Arg(c, 1), rects = Arg(c, 2);
  float z;
  uint32_t zbits = Arg(c, 5);
  std::memcpy(&z, &zbits, 4);
  std::vector<gfx::Rect> r;
  for (uint32_t i = 0; rects && i < count; i++) {
    const D3DRECT& dr = G<D3DRECT>(rects)[i];
    r.push_back({dr.x1, dr.y1, dr.x2, dr.y2});
  }
  SyncState(*d);
  d->gfx->Clear(uint32_t(r.size()), r.empty() ? nullptr : r.data(), Arg(c, 3),
                Arg(c, 4), z, Arg(c, 6));
  return D3D_OK;
}

// (State, Matrix*)
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetTransform", D3DDev9_SetTransform, 3) {
  Device* d = Dev(c);
  if (!Arg(c, 2)) return D3DERR_INVALIDCALL;
  std::array<float, 16> m;
  std::memcpy(m.data(), GPtr(Arg(c, 2)), sizeof m);
  if (d->recording) {
    d->recording->RecordTransform(Arg(c, 1), m);
    return D3D_OK;
  }
  d->transforms[Arg(c, 1)] = m;
  return D3D_OK;
}

// (Index, pPlane): user clip plane in world space (clip space with a
// vertex shader), enabled by D3DRS_CLIPPLANEENABLE.
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetClipPlane", D3DDev9_SetClipPlane, 3) {
  Device* d = Dev(c);
  const uint32_t i = Arg(c, 1);
  if (i >= 6 || !Arg(c, 2)) return D3DERR_INVALIDCALL;
  if (d->recording) {
    d->recording->RecordClipPlane(i, G<float>(Arg(c, 2)));
    return D3D_OK;
  }
  std::memcpy(d->clip_planes[i], GPtr(Arg(c, 2)), sizeof d->clip_planes[i]);
  d->gfx->SetClipPlane(i, d->clip_planes[i]);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetClipPlane", D3DDev9_GetClipPlane, 3) {
  Device* d = Dev(c);
  const uint32_t i = Arg(c, 1);
  if (i >= 6 || !Arg(c, 2)) return D3DERR_INVALIDCALL;
  std::memcpy(GPtr(Arg(c, 2)), d->clip_planes[i], sizeof d->clip_planes[i]);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetTransform", D3DDev9_GetTransform, 3) {
  Device* d = Dev(c);
  std::array<float, 16> m{};
  auto it = d->transforms.find(Arg(c, 1));
  if (it != d->transforms.end())
    m = it->second;
  else
    m[0] = m[5] = m[10] = m[15] = 1.0f;
  std::memcpy(GPtr(Arg(c, 2)), m.data(), sizeof m);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetViewport", D3DDev9_SetViewport, 2) {
  Device* d = Dev(c);
  if (!Arg(c, 1)) return D3DERR_INVALIDCALL;
  const guest::D3DVIEWPORT9 viewport = *G<guest::D3DVIEWPORT9>(Arg(c, 1));
  if (d->recording) {
    d->recording->RecordViewport(viewport);
    return D3D_OK;
  }
  d->viewport = viewport;
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetViewport", D3DDev9_GetViewport, 2) {
  *G<D3DVIEWPORT9>(Arg(c, 1)) = Dev(c)->viewport;
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetMaterial", D3DDev9_SetMaterial, 2) {
  static_assert(sizeof(gfx::Material) == 68);
  Device* d = Dev(c);
  if (!Arg(c, 1)) return D3DERR_INVALIDCALL;
  gfx::Material material;
  std::memcpy(&material, GPtr(Arg(c, 1)), sizeof material);
  if (d->recording) {
    d->recording->RecordMaterial(material);
    return D3D_OK;
  }
  d->material = material;
  d->gfx->SetMaterial(d->material);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetMaterial", D3DDev9_GetMaterial, 2) {
  Device* d = Dev(c);
  if (!Arg(c, 1)) return D3DERR_INVALIDCALL;
  std::memcpy(GPtr(Arg(c, 1)), &d->material, sizeof d->material);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetLight", D3DDev9_SetLight, 3) {
  static_assert(sizeof(gfx::Light) == 104);
  Device* d = Dev(c);
  if (!Arg(c, 2)) return D3DERR_INVALIDCALL;
  gfx::Light light;
  std::memcpy(&light, GPtr(Arg(c, 2)), sizeof light);
  if (light.type < 1 || light.type > 3) return D3DERR_INVALIDCALL;
  const uint32_t index = Arg(c, 1);
  if (d->recording) {
    d->recording->RecordLight(index, light);
    return D3D_OK;
  }
  d->lights[index].light = light;
  d->gfx->SetLight(index, light);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetLight", D3DDev9_GetLight, 3) {
  Device* d = Dev(c);
  const auto it = d->lights.find(Arg(c, 1));
  if (it == d->lights.end() || !Arg(c, 2)) return D3DERR_INVALIDCALL;
  std::memcpy(GPtr(Arg(c, 2)), &it->second.light, sizeof it->second.light);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::LightEnable", D3DDev9_LightEnable, 3) {
  Device* d = Dev(c);
  const uint32_t index = Arg(c, 1);
  const bool enabled = Arg(c, 2) != 0;
  if (d->recording) {
    d->recording->RecordLightEnable(index, enabled);
    return D3D_OK;
  }
  auto [it, inserted] = d->lights.try_emplace(index);
  if (inserted) {
    // D3D9 initializes an undefined index to a white directional light.
    it->second.light = DefaultLight();
    d->gfx->SetLight(index, it->second.light);
  }
  it->second.enabled = enabled;
  d->gfx->LightEnable(index, enabled);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetLightEnable", D3DDev9_GetLightEnable, 3) {
  Device* d = Dev(c);
  const auto it = d->lights.find(Arg(c, 1));
  if (it == d->lights.end() || !Arg(c, 2)) return D3DERR_INVALIDCALL;
  Wr32(Arg(c, 2), it->second.enabled ? 128 : 0);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetRenderState", D3DDev9_SetRenderState, 3) {
  uint32_t s = Arg(c, 1);
  if (s >= 256) return D3DERR_INVALIDCALL;
  Device* d = Dev(c);
  if (d->recording) {
    d->recording->RecordRenderState(s, Arg(c, 2));
    return D3D_OK;
  }
  d->rs.Set(s, Arg(c, 2));
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetRenderState", D3DDev9_GetRenderState, 3) {
  uint32_t s = Arg(c, 1);
  if (s >= 256) return D3DERR_INVALIDCALL;
  Wr32(Arg(c, 2), Dev(c)->rs[s]);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetSamplerState", D3DDev9_SetSamplerState, 4) {
  int s = SamplerIndex(Arg(c, 1));
  uint32_t t = Arg(c, 2);
  if (s < 0 || t >= 14) return D3DERR_INVALIDCALL;
  Device* d = Dev(c);
  if (d->recording) {
    d->recording->RecordSamplerState(uint32_t(s), t, Arg(c, 3));
    return D3D_OK;
  }
  d->SetSamplerState(uint32_t(s), t, Arg(c, 3));
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetSamplerState", D3DDev9_GetSamplerState, 4) {
  int s = SamplerIndex(Arg(c, 1));
  uint32_t t = Arg(c, 2);
  if (s < 0 || t >= 14) return D3DERR_INVALIDCALL;
  Wr32(Arg(c, 3), Dev(c)->ss[s][t]);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetTextureStageState", D3DDev9_SetTextureStageState, 4) {
  uint32_t s = Arg(c, 1), t = Arg(c, 2);
  if (s >= 8 || t >= 33) return D3DERR_INVALIDCALL;
  Device* d = Dev(c);
  if (d->recording) {
    d->recording->RecordTextureStageState(s, t, Arg(c, 3));
    return D3D_OK;
  }
  d->tss[s][t] = Arg(c, 3);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetTextureStageState", D3DDev9_GetTextureStageState, 4) {
  uint32_t s = Arg(c, 1), t = Arg(c, 2);
  if (s >= 8 || t >= 33) return D3DERR_INVALIDCALL;
  Wr32(Arg(c, 3), Dev(c)->tss[s][t]);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetScissorRect", D3DDev9_SetScissorRect, 2) {
  Device* d = Dev(c);
  if (!Arg(c, 1)) return D3DERR_INVALIDCALL;
  const guest::D3DRECT scissor = *G<guest::D3DRECT>(Arg(c, 1));
  if (d->recording) {
    d->recording->RecordScissor(scissor);
    return D3D_OK;
  }
  d->scissor = scissor;
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetScissorRect", D3DDev9_GetScissorRect, 2) {
  *G<D3DRECT>(Arg(c, 1)) = Dev(c)->scissor;
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetSoftwareVertexProcessing", D3DDev9_SetSoftwareVertexProcessing, 2) {
  Dev(c)->software_vp = BOOL(Arg(c, 1));
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetSoftwareVertexProcessing", D3DDev9_GetSoftwareVertexProcessing, 1) {
  return uint32_t(Dev(c)->software_vp);
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetFVF", D3DDev9_SetFVF, 2) {
  Device* d = Dev(c);
  if (d->recording) {
    d->recording->RecordFVF(Arg(c, 1));
    return D3D_OK;
  }
  Bind(d->decl, 0);
  d->fvf = Arg(c, 1);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetFVF", D3DDev9_GetFVF, 2) {
  Wr32(Arg(c, 1), Dev(c)->fvf);
  return D3D_OK;
}

}  // namespace
}  // namespace recomp::hle
