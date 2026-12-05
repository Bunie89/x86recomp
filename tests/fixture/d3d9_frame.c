// 32-bit guest fixture: a Direct3D 9 device, a fixed-function quad, a
// vertex/pixel shader pair compiled through D3DXCompileShader, a managed
// texture, vertex and index buffers, one Present, through the d3d9/d3dx9
// HLE and the host's gfx device. The launcher checks the BMP that
// <ID>_SHOT_EVERY makes PresentFrame save.
//
// entry is the PE entry point and its callees (the compiler may put other
// functions before it).
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <d3dx9.h>

typedef struct {
  float x, y, z, w;
  DWORD color;
} Vertex;

static int CompileVertexShader(const char* source, unsigned int length,
                               IDirect3DDevice9* device, IDirect3DVertexShader9** out);
static int CompilePixelShader(const char* source, unsigned int length,
                              IDirect3DDevice9* device, IDirect3DPixelShader9** out);
static void TestResetClearsState(IDirect3DDevice9* device, HWND window);
static void TestStreamStateBlocks(IDirect3DDevice9* device);

static void TestMaterialAndLights(IDirect3DDevice9* device) {
  D3DMATERIAL9 material = {0}, actual;
  D3DLIGHT9 light = {0}, readback;
  BOOL enabled = FALSE;
  material.Diffuse.r = 0.5f;
  material.Emissive.b = 0.25f;
  material.Power = 16.0f;
  if (FAILED(IDirect3DDevice9_SetMaterial(device, &material)) ||
      FAILED(IDirect3DDevice9_GetMaterial(device, &actual)) ||
      actual.Diffuse.r != 0.5f || actual.Emissive.b != 0.25f ||
      actual.Power != 16.0f)
    ExitProcess(80);
  if (IDirect3DDevice9_GetLight(device, 17, &readback) != D3DERR_INVALIDCALL ||
      FAILED(IDirect3DDevice9_LightEnable(device, 17, TRUE)) ||
      FAILED(IDirect3DDevice9_GetLight(device, 17, &readback)) ||
      readback.Type != D3DLIGHT_DIRECTIONAL || readback.Direction.z != 1.0f ||
      readback.Diffuse.r != 1.0f)
    ExitProcess(81);
  light.Type = D3DLIGHT_POINT;
  light.Position.x = 2.0f;
  light.Range = 8.0f;
  light.Attenuation0 = 1.0f;
  if (FAILED(IDirect3DDevice9_SetLight(device, 17, &light)) ||
      FAILED(IDirect3DDevice9_GetLight(device, 17, &readback)) ||
      readback.Type != D3DLIGHT_POINT || readback.Position.x != 2.0f ||
      readback.Range != 8.0f ||
      FAILED(IDirect3DDevice9_GetLightEnable(device, 17, &enabled)) || !enabled ||
      FAILED(IDirect3DDevice9_LightEnable(device, 17, FALSE)) ||
      FAILED(IDirect3DDevice9_GetLightEnable(device, 17, &enabled)) || enabled)
    ExitProcess(82);
}

static void TestLitDraw(IDirect3DDevice9* device) {
  static const float vertices[3][6] = {
      {-1, -1, 0.5f, 0, 0, -1}, {0, 1, 0.5f, 0, 0, -1},
      {1, -1, 0.5f, 0, 0, -1}};
  IDirect3DSurface9 *back = 0, *target = 0, *copy = 0;
  D3DLIGHT9 light = {0};
  D3DMATERIAL9 material = {0};
  D3DLOCKED_RECT lock;
  light.Type = D3DLIGHT_DIRECTIONAL;
  light.Direction.z = 1.0f;
  light.Diffuse.r = 1.0f;
  material.Diffuse.r = material.Diffuse.a = 1.0f;
  material.Emissive.b = 1.0f;
  if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &back)) ||
      FAILED(IDirect3DDevice9_CreateRenderTarget(device, 8, 8, D3DFMT_A8R8G8B8,
          D3DMULTISAMPLE_NONE, 0, FALSE, &target, 0)) ||
      FAILED(IDirect3DDevice9_CreateOffscreenPlainSurface(device, 8, 8,
          D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &copy, 0)) ||
      FAILED(IDirect3DDevice9_SetRenderTarget(device, 0, target)) ||
      FAILED(IDirect3DDevice9_SetMaterial(device, &material)) ||
      FAILED(IDirect3DDevice9_SetLight(device, 17, &light)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_LIGHTING, TRUE)) ||
      FAILED(IDirect3DDevice9_SetFVF(device, D3DFVF_XYZ | D3DFVF_NORMAL)))
    ExitProcess(83);
  for (BOOL enabled = FALSE; enabled <= TRUE; ++enabled) {
    if (FAILED(IDirect3DDevice9_LightEnable(device, 17, enabled)) ||
        FAILED(IDirect3DDevice9_Clear(device, 0, 0, D3DCLEAR_TARGET, 0, 1.0f, 0)) ||
        FAILED(IDirect3DDevice9_BeginScene(device)) ||
        FAILED(IDirect3DDevice9_DrawPrimitiveUP(device, D3DPT_TRIANGLELIST, 1,
            vertices, sizeof vertices[0])) ||
        FAILED(IDirect3DDevice9_EndScene(device)) ||
        FAILED(IDirect3DDevice9_GetRenderTargetData(device, target, copy)) ||
        FAILED(IDirect3DSurface9_LockRect(copy, &lock, 0, D3DLOCK_READONLY)))
      ExitProcess(84);
    const DWORD* row = (const DWORD*)((const char*)lock.pBits + 4 * lock.Pitch);
    if (row[4] != (enabled ? 0xFFFF00FFu : 0xFF0000FFu)) ExitProcess(85 + enabled);
    IDirect3DSurface9_UnlockRect(copy);
  }
  IDirect3DDevice9_LightEnable(device, 17, FALSE);
  IDirect3DDevice9_SetRenderState(device, D3DRS_LIGHTING, FALSE);
  if (FAILED(IDirect3DDevice9_SetRenderTarget(device, 0, back))) ExitProcess(87);
  IDirect3DSurface9_Release(copy);
  IDirect3DSurface9_Release(target);
  IDirect3DSurface9_Release(back);
}

static void TestRecordedStateBlock(IDirect3DDevice9* device) {
  IDirect3DStateBlock9* block = 0;
  IDirect3DTexture9* texture = 0;
  D3DMATERIAL9 material = {0}, actual;
  D3DLIGHT9 light = {0}, back;
  BOOL enabled = FALSE;
  IDirect3DBaseTexture9* bound = 0;
  DWORD value = 0;
  material.Diffuse.g = 0.75f;
  light.Type = D3DLIGHT_DIRECTIONAL;
  light.Diffuse.r = 0.5f;
  if (FAILED(IDirect3DDevice9_CreateTexture(device, 4, 4, 1, 0,
          D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, 0)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_AMBIENT, 0x111111u)) ||
      FAILED(IDirect3DDevice9_BeginStateBlock(device)) ||
      IDirect3DDevice9_BeginStateBlock(device) != D3DERR_INVALIDCALL ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 42)) ||
      FAILED(IDirect3DDevice9_SetTexture(device, 0, (IDirect3DBaseTexture9*)texture)) ||
      FAILED(IDirect3DDevice9_SetMaterial(device, &material)) ||
      FAILED(IDirect3DDevice9_SetLight(device, 5, &light)) ||
      FAILED(IDirect3DDevice9_LightEnable(device, 5, TRUE)) ||
      FAILED(IDirect3DDevice9_EndStateBlock(device, &block)) ||
      IDirect3DDevice9_EndStateBlock(device, &block) != D3DERR_INVALIDCALL)
    ExitProcess(94);
  IDirect3DTexture9_Release(texture);
  if (FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 7)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_AMBIENT, 0x222222u)) ||
      FAILED(IDirect3DDevice9_SetTexture(device, 0, 0)) ||
      FAILED(IDirect3DDevice9_SetMaterial(device, &(D3DMATERIAL9){0})) ||
      FAILED(IDirect3DDevice9_LightEnable(device, 5, FALSE)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHAREF, &value)) || value != 42 ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_AMBIENT, &value)) ||
      value != 0x222222u ||
      FAILED(IDirect3DDevice9_GetTexture(device, 0, &bound)) ||
      (IDirect3DTexture9*)bound != texture ||
      FAILED(IDirect3DDevice9_GetMaterial(device, &actual)) || actual.Diffuse.g != 0.75f ||
      FAILED(IDirect3DDevice9_GetLight(device, 5, &back)) ||
      back.Type != D3DLIGHT_DIRECTIONAL || back.Diffuse.r != 0.5f ||
      FAILED(IDirect3DDevice9_GetLightEnable(device, 5, &enabled)) || !enabled)
    ExitProcess(95);
  IDirect3DBaseTexture9_Release(bound);
  IDirect3DDevice9_LightEnable(device, 5, FALSE);
  IDirect3DDevice9_SetTexture(device, 0, 0);
  IDirect3DDevice9_SetMaterial(device, &(D3DMATERIAL9){0});
  IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 0);
  IDirect3DDevice9_SetRenderState(device, D3DRS_AMBIENT, 0);
  IDirect3DStateBlock9_Release(block);
}

// Recording tracks the successful state-setting calls; it never changes the
// live device, records equal-value assignments, and keeps the last value of
// a state set more than once.
static void TestRecordingSemantics(IDirect3DDevice9* device) {
  IDirect3DStateBlock9 *block = 0, *other = 0;
  IDirect3DTexture9* texture = 0;
  IDirect3DBaseTexture9* bound = 0;
  DWORD value = 0;
  if (FAILED(IDirect3DDevice9_CreateTexture(device, 4, 4, 1, 0,
          D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, 0)) ||
      FAILED(IDirect3DDevice9_SetTexture(device, 0, (IDirect3DBaseTexture9*)texture)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 11)))
    ExitProcess(120);
  if (FAILED(IDirect3DDevice9_GetTexture(device, 0, &bound))) ExitProcess(130);
  if (!bound) ExitProcess(131);
  if ((IDirect3DTexture9*)bound != texture) ExitProcess(132);
  IDirect3DBaseTexture9_Release(bound);
  bound = 0;
  // A record call must leave the live device unchanged, even when it assigns
  // the value already there.
  if (FAILED(IDirect3DDevice9_BeginStateBlock(device))) ExitProcess(123);
  if (FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 11)) ||
      FAILED(IDirect3DDevice9_SetTexture(device, 0, (IDirect3DBaseTexture9*)texture)))
    ExitProcess(124);
  if (FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHAREF, &value)) ||
      value != 11)
    ExitProcess(125);
  if (FAILED(IDirect3DDevice9_GetTexture(device, 0, &bound))) ExitProcess(133);
  if (!bound) ExitProcess(134);
  if ((IDirect3DTexture9*)bound != texture) ExitProcess(135);
  if (bound) IDirect3DBaseTexture9_Release(bound);
  bound = 0;
  if (FAILED(IDirect3DDevice9_EndStateBlock(device, &block))) ExitProcess(127);
  if (FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHAREF, &value)) ||
      value != 11)
    ExitProcess(128);
  if (FAILED(IDirect3DDevice9_GetTexture(device, 0, &bound)) ||
      (IDirect3DTexture9*)bound != texture)
    ExitProcess(129);
  if (bound) IDirect3DBaseTexture9_Release(bound);
  bound = 0;
  if (FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 12)) ||
      FAILED(IDirect3DDevice9_SetTexture(device, 0, 0)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHAREF, &value)) ||
      value != 11 ||
      FAILED(IDirect3DDevice9_GetTexture(device, 0, &bound)) ||
      (IDirect3DTexture9*)bound != texture)
    ExitProcess(97);
  if (bound) IDirect3DBaseTexture9_Release(bound);
  bound = 0;
  IDirect3DStateBlock9_Release(block);

  // Set-and-undo still records the state: native D3D9 keeps the last value
  // assigned during recording, not a before/after difference.
  if (FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 20)) ||
      FAILED(IDirect3DDevice9_BeginStateBlock(device)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 21)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 20)) ||
      FAILED(IDirect3DDevice9_EndStateBlock(device, &block)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 22)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHAREF, &value)) ||
      value != 20)
    ExitProcess(98);
  IDirect3DStateBlock9_Release(block);

  // An empty recorded block applies nothing.
  if (FAILED(IDirect3DDevice9_BeginStateBlock(device)) ||
      FAILED(IDirect3DDevice9_EndStateBlock(device, &block)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 23)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHAREF, &value)) ||
      value != 23)
    ExitProcess(99);
  IDirect3DStateBlock9_Release(block);

  // Capture refreshes a recorded block's own states and keeps its mask.
  if (FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 0x30)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_CW)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_AMBIENT, 0x1111)) ||
      FAILED(IDirect3DDevice9_BeginStateBlock(device)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 0x31)) ||
      FAILED(IDirect3DDevice9_EndStateBlock(device, &block)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 0x40)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_CCW)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_AMBIENT, 0x2222)) ||
      FAILED(IDirect3DStateBlock9_Capture(block)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 0x41)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_NONE)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_AMBIENT, 0x3333)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHAREF, &value)) ||
      value != 0x40 ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_CULLMODE, &value)) ||
      value != D3DCULL_NONE ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_AMBIENT, &value)) ||
      value != 0x3333)
    ExitProcess(111);
  IDirect3DStateBlock9_Release(block);

  // Methods outside the recordable set run normally during recording; the
  // state-block lifecycle calls that would interfere are rejected.
  if (FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_ALL, &other)))
    ExitProcess(99);
  if (FAILED(IDirect3DDevice9_BeginStateBlock(device)))
    ExitProcess(99);
  if (IDirect3DDevice9_CreateStateBlock(device, D3DSBT_ALL, &block) !=
          D3DERR_INVALIDCALL ||
      IDirect3DStateBlock9_Apply(other) != D3DERR_INVALIDCALL ||
      IDirect3DStateBlock9_Capture(other) != D3DERR_INVALIDCALL)
    ExitProcess(99);
  if (FAILED(IDirect3DDevice9_EndStateBlock(device, &block)))
    ExitProcess(99);
  IDirect3DStateBlock9_Release(block);
  IDirect3DStateBlock9_Release(other);

  IDirect3DDevice9_SetTexture(device, 0, 0);
  IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 0);
  IDirect3DTexture9_Release(texture);
}

// Capture refreshes only the states already in a block. A predefined block
// keeps its type and light inventory, and lights created after it do not
// join it.
static void TestCaptureMasksAndLights(IDirect3DDevice9* device) {
  IDirect3DStateBlock9* block = 0;
  IDirect3DTexture9 *first = 0, *second = 0;
  IDirect3DBaseTexture9* bound = 0;
  DWORD value = 0, fvf = 0;
  D3DLIGHT9 light = {0}, actual;
  BOOL enabled = FALSE;

  if (FAILED(IDirect3DDevice9_CreateTexture(device, 4, 4, 1, 0,
          D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &first, 0)) ||
      FAILED(IDirect3DDevice9_CreateTexture(device, 4, 4, 1, 0,
          D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &second, 0)))
    ExitProcess(100);

  // ALL: Capture updates both pixel and vertex values, and the block stays
  // an all-state block.
  if (FAILED(IDirect3DDevice9_SetTexture(device, 0, (IDirect3DBaseTexture9*)first)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 0x51)) ||
      FAILED(IDirect3DDevice9_SetFVF(device, D3DFVF_XYZ)) ||
      FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_ALL, &block)) ||
      FAILED(IDirect3DDevice9_SetTexture(device, 0, (IDirect3DBaseTexture9*)second)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 0x52)) ||
      FAILED(IDirect3DDevice9_SetFVF(device, D3DFVF_XYZRHW)) ||
      FAILED(IDirect3DStateBlock9_Capture(block)) ||
      FAILED(IDirect3DDevice9_SetTexture(device, 0, 0)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 0x53)) ||
      FAILED(IDirect3DDevice9_SetFVF(device, D3DFVF_XYZB1)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetTexture(device, 0, &bound)) ||
      (IDirect3DTexture9*)bound != second ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHAREF, &value)) ||
      value != 0x52 ||
      FAILED(IDirect3DDevice9_GetFVF(device, &fvf)) || fvf != D3DFVF_XYZRHW)
    ExitProcess(100);
  IDirect3DBaseTexture9_Release(bound);
  bound = 0;
  IDirect3DStateBlock9_Release(block);

  // PIXEL: Capture updates pixel values only; vertex state and the light
  // inventory are not part of the block.
  if (FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 5)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_CW)) ||
      FAILED(IDirect3DDevice9_SetFVF(device, D3DFVF_XYZ)) ||
      FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_PIXELSTATE, &block)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 6)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_CCW)) ||
      FAILED(IDirect3DDevice9_SetFVF(device, D3DFVF_XYZRHW)) ||
      FAILED(IDirect3DStateBlock9_Capture(block)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 7)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_NONE)) ||
      FAILED(IDirect3DDevice9_SetFVF(device, D3DFVF_XYZB1)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHAREF, &value)) ||
      value != 6 ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_CULLMODE, &value)) ||
      value != D3DCULL_NONE ||
      FAILED(IDirect3DDevice9_GetFVF(device, &fvf)) || fvf != D3DFVF_XYZB1)
    ExitProcess(101);
  IDirect3DStateBlock9_Release(block);

  // VERTEX: Capture updates vertex values only.
  if (FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_CW)) ||
      FAILED(IDirect3DDevice9_SetFVF(device, D3DFVF_XYZ)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 9)) ||
      FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_VERTEXSTATE, &block)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_CCW)) ||
      FAILED(IDirect3DDevice9_SetFVF(device, D3DFVF_XYZRHW)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 10)) ||
      FAILED(IDirect3DStateBlock9_Capture(block)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_NONE)) ||
      FAILED(IDirect3DDevice9_SetFVF(device, D3DFVF_XYZB1)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 11)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_CULLMODE, &value)) ||
      value != D3DCULL_CCW ||
      FAILED(IDirect3DDevice9_GetFVF(device, &fvf)) || fvf != D3DFVF_XYZRHW ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHAREF, &value)) ||
      value != 11)
    ExitProcess(102);
  IDirect3DStateBlock9_Release(block);

  // A vertex block keeps the lights it was created with. A light created
  // after the block is not captured, and Capture still updates the original
  // ones.
  light.Type = D3DLIGHT_POINT;
  light.Diffuse.r = 0.25f;
  if (FAILED(IDirect3DDevice9_SetLight(device, 0, &light)) ||
      FAILED(IDirect3DDevice9_LightEnable(device, 0, TRUE)) ||
      FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_VERTEXSTATE, &block)))
    ExitProcess(103);
  light.Type = D3DLIGHT_SPOT;
  light.Diffuse.b = 0.75f;
  if (FAILED(IDirect3DDevice9_SetLight(device, 2, &light)) ||
      FAILED(IDirect3DDevice9_LightEnable(device, 2, TRUE)))
    ExitProcess(103);
  light.Type = D3DLIGHT_POINT;
  light.Diffuse.r = 0.35f;
  if (FAILED(IDirect3DDevice9_SetLight(device, 0, &light)) ||
      FAILED(IDirect3DDevice9_LightEnable(device, 0, FALSE)) ||
      FAILED(IDirect3DStateBlock9_Capture(block)))
    ExitProcess(103);
  light.Type = D3DLIGHT_DIRECTIONAL;
  light.Diffuse.r = 0.9f;
  if (FAILED(IDirect3DDevice9_SetLight(device, 0, &light)) ||
      FAILED(IDirect3DDevice9_SetLight(device, 2, &light)) ||
      FAILED(IDirect3DDevice9_LightEnable(device, 0, TRUE)) ||
      FAILED(IDirect3DDevice9_LightEnable(device, 2, FALSE)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetLight(device, 0, &actual)) ||
      actual.Type != D3DLIGHT_POINT || actual.Diffuse.r != 0.35f ||
      FAILED(IDirect3DDevice9_GetLightEnable(device, 0, &enabled)) || enabled ||
      FAILED(IDirect3DDevice9_GetLight(device, 2, &actual)) ||
      actual.Type != D3DLIGHT_DIRECTIONAL || actual.Diffuse.r != 0.9f ||
      FAILED(IDirect3DDevice9_GetLightEnable(device, 2, &enabled)) || enabled)
    ExitProcess(103);
  IDirect3DStateBlock9_Release(block);

  // A light index the block never had is not added by Capture.
  if (FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_VERTEXSTATE, &block)))
    ExitProcess(104);
  light.Type = D3DLIGHT_POINT;
  light.Diffuse.r = 0.6f;
  if (FAILED(IDirect3DDevice9_SetLight(device, 7, &light)) ||
      FAILED(IDirect3DDevice9_LightEnable(device, 7, TRUE)) ||
      FAILED(IDirect3DStateBlock9_Capture(block)))
    ExitProcess(104);
  light.Type = D3DLIGHT_POINT;
  light.Diffuse.r = 0.7f;
  if (FAILED(IDirect3DDevice9_SetLight(device, 7, &light)) ||
      FAILED(IDirect3DDevice9_LightEnable(device, 7, FALSE)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetLight(device, 7, &actual)) ||
      actual.Diffuse.r != 0.7f ||
      FAILED(IDirect3DDevice9_GetLightEnable(device, 7, &enabled)) || enabled)
    ExitProcess(104);
  IDirect3DStateBlock9_Release(block);

  // SetLight and LightEnable are recorded as separate fields: applying one
  // does not overwrite the other.
  light.Type = D3DLIGHT_POINT;
  light.Diffuse.r = 0.4f;
  if (FAILED(IDirect3DDevice9_SetLight(device, 3, &light)) ||
      FAILED(IDirect3DDevice9_LightEnable(device, 3, TRUE)) ||
      FAILED(IDirect3DDevice9_BeginStateBlock(device)))
    ExitProcess(112);
  light.Diffuse.r = 0.5f;
  if (FAILED(IDirect3DDevice9_SetLight(device, 3, &light)) ||
      FAILED(IDirect3DDevice9_EndStateBlock(device, &block)))
    ExitProcess(112);
  light.Type = D3DLIGHT_DIRECTIONAL;
  light.Diffuse.r = 0.9f;
  if (FAILED(IDirect3DDevice9_SetLight(device, 3, &light)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetLight(device, 3, &actual)) ||
      actual.Type != D3DLIGHT_POINT || actual.Diffuse.r != 0.5f ||
      FAILED(IDirect3DDevice9_GetLightEnable(device, 3, &enabled)) || !enabled)
    ExitProcess(112);
  IDirect3DStateBlock9_Release(block);

  if (FAILED(IDirect3DDevice9_BeginStateBlock(device)))
    ExitProcess(112);
  if (FAILED(IDirect3DDevice9_LightEnable(device, 3, FALSE)) ||
      FAILED(IDirect3DDevice9_EndStateBlock(device, &block)))
    ExitProcess(112);
  light.Type = D3DLIGHT_POINT;
  light.Diffuse.r = 0.9f;
  if (FAILED(IDirect3DDevice9_SetLight(device, 3, &light)) ||
      FAILED(IDirect3DDevice9_LightEnable(device, 3, TRUE)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetLightEnable(device, 3, &enabled)) || enabled ||
      FAILED(IDirect3DDevice9_GetLight(device, 3, &actual)) ||
      actual.Type != D3DLIGHT_POINT || actual.Diffuse.r != 0.9f)
    ExitProcess(112);
  IDirect3DStateBlock9_Release(block);
  IDirect3DDevice9_LightEnable(device, 3, FALSE);

  IDirect3DDevice9_LightEnable(device, 0, FALSE);
  IDirect3DDevice9_LightEnable(device, 2, FALSE);
  IDirect3DDevice9_LightEnable(device, 7, FALSE);
  IDirect3DDevice9_SetTexture(device, 0, 0);
  IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 0);
  IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_NONE);
  IDirect3DDevice9_SetFVF(device, 0);
  IDirect3DTexture9_Release(first);
  IDirect3DTexture9_Release(second);
}

// A live state block (or an active recording) makes Reset fail, as native
// D3D9 requires all user state blocks to be released first. A block holds
// references to its captured resources and to its device until released.
static void TestStateBlockLifetime(IDirect3DDevice9* device) {
  IDirect3DStateBlock9 *block = 0, *recorded = 0;
  IDirect3DTexture9* texture = 0;
  D3DPRESENT_PARAMETERS pp = {0};
  ULONG base_refs, texture_refs, device_refs, device_base;

  if (FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_ALL, &block)))
    ExitProcess(105);
  if (IDirect3DDevice9_Reset(device, &pp) != D3DERR_INVALIDCALL)
    ExitProcess(105);
  IDirect3DStateBlock9_Release(block);
  if (FAILED(IDirect3DDevice9_BeginStateBlock(device)) ||
      IDirect3DDevice9_Reset(device, &pp) != D3DERR_INVALIDCALL)
    ExitProcess(105);
  if (FAILED(IDirect3DDevice9_EndStateBlock(device, &recorded)))
    ExitProcess(105);
  IDirect3DStateBlock9_Release(recorded);

  if (FAILED(IDirect3DDevice9_CreateTexture(device, 4, 4, 1, 0,
          D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, 0)))
    ExitProcess(106);
  base_refs = IDirect3DTexture9_AddRef(texture);
  IDirect3DTexture9_Release(texture);
  device_base = IDirect3DDevice9_AddRef(device);
  IDirect3DDevice9_Release(device);
  if (FAILED(IDirect3DDevice9_SetTexture(device, 0, (IDirect3DBaseTexture9*)texture)))
    ExitProcess(106);
  if (FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_ALL, &block)))
    ExitProcess(106);
  texture_refs = IDirect3DTexture9_AddRef(texture);
  IDirect3DTexture9_Release(texture);
  if (texture_refs != base_refs + 2) ExitProcess(106);  // device, block
  device_refs = IDirect3DDevice9_AddRef(device);
  IDirect3DDevice9_Release(device);
  if (device_refs != device_base + 1) ExitProcess(106);
  if (FAILED(IDirect3DDevice9_SetTexture(device, 0, 0)))
    ExitProcess(106);
  texture_refs = IDirect3DTexture9_AddRef(texture);
  IDirect3DTexture9_Release(texture);
  if (texture_refs != base_refs + 1) ExitProcess(106);  // block
  IDirect3DStateBlock9_Release(block);
  texture_refs = IDirect3DTexture9_AddRef(texture);
  IDirect3DTexture9_Release(texture);
  if (texture_refs != base_refs) ExitProcess(106);
  device_refs = IDirect3DDevice9_AddRef(device);
  IDirect3DDevice9_Release(device);
  if (device_refs != device_base) ExitProcess(106);
  IDirect3DTexture9_Release(texture);
}

// Custom blocks restore shader, sampler and constant state; recorded blocks
// restore the objects and state values their calls named.
static void TestShaderAndSamplerStateBlocks(IDirect3DDevice9* device) {
  if (FAILED(IDirect3DDevice9_SetVertexShaderConstantF(device, 256, 0, 0)) ||
      FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, 256, 0, 0)))
    ExitProcess(116);
  IDirect3DStateBlock9* block = 0;
  IDirect3DVertexShader9* vs = 0;
  IDirect3DPixelShader9* ps = 0;
  IDirect3DTexture9* texture = 0;
  IDirect3DBaseTexture9* bound = 0;
  static const char kVs[] =
      "float4 main(float4 p : POSITION) : POSITION { return p; }";
  static const char kPs[] =
      "float4 main() : COLOR { return 1; }";
  float constants[4] = {1, 2, 3, 4}, value[4] = {0};
  DWORD state = 0, fvf = 0;

  if (CompileVertexShader(kVs, sizeof kVs - 1, device, &vs) ||
      CompilePixelShader(kPs, sizeof kPs - 1, device, &ps) ||
      FAILED(IDirect3DDevice9_CreateTexture(device, 4, 4, 1, 0,
          D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, 0)))
    ExitProcess(107);

  // PIXEL captures the pixel shader, every sampler (including the vertex
  // samplers) and pixel constants, but not texture bindings.
  if (FAILED(IDirect3DDevice9_SetPixelShader(device, ps)) ||
      FAILED(IDirect3DDevice9_SetSamplerState(device, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT)) ||
      FAILED(IDirect3DDevice9_SetSamplerState(device, 257, D3DSAMP_MINFILTER, D3DTEXF_POINT)) ||
      FAILED(IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_ADD)) ||
      FAILED(IDirect3DDevice9_SetPixelShaderConstantF(device, 2, constants, 1)) ||
      FAILED(IDirect3DDevice9_SetTexture(device, 0, (IDirect3DBaseTexture9*)texture)) ||
      FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_PIXELSTATE, &block)) ||
      FAILED(IDirect3DDevice9_SetPixelShader(device, 0)) ||
      FAILED(IDirect3DDevice9_SetSamplerState(device, 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR)) ||
      FAILED(IDirect3DDevice9_SetSamplerState(device, 257, D3DSAMP_MINFILTER, D3DTEXF_LINEAR)) ||
      FAILED(IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_MODULATE)) ||
      (constants[0] = 9, FAILED(IDirect3DDevice9_SetPixelShaderConstantF(device, 2, constants, 1))) ||
      FAILED(IDirect3DDevice9_SetTexture(device, 0, 0)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetPixelShader(device, &ps)) || !ps ||
      FAILED(IDirect3DDevice9_GetSamplerState(device, 0, D3DSAMP_MINFILTER, &state)) ||
      state != D3DTEXF_POINT ||
      FAILED(IDirect3DDevice9_GetSamplerState(device, 257, D3DSAMP_MINFILTER, &state)) ||
      state != D3DTEXF_POINT ||
      FAILED(IDirect3DDevice9_GetTextureStageState(device, 0, D3DTSS_COLOROP, &state)) ||
      state != D3DTOP_ADD ||
      FAILED(IDirect3DDevice9_GetPixelShaderConstantF(device, 2, value, 1)) ||
      value[0] != 1.0f ||
      FAILED(IDirect3DDevice9_GetTexture(device, 0, &bound)) || bound)
    ExitProcess(108);
  IDirect3DPixelShader9_Release(ps);  // GetPixelShader's reference
  IDirect3DStateBlock9_Release(block);

  // VERTEX captures the vertex shader, FVF and vertex constants.
  if (FAILED(IDirect3DDevice9_SetVertexShader(device, vs)) ||
      FAILED(IDirect3DDevice9_SetFVF(device, D3DFVF_XYZ)) ||
      (constants[0] = 1, FAILED(IDirect3DDevice9_SetVertexShaderConstantF(device, 2, constants, 1))) ||
      FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_VERTEXSTATE, &block)) ||
      FAILED(IDirect3DDevice9_SetVertexShader(device, 0)) ||
      FAILED(IDirect3DDevice9_SetFVF(device, D3DFVF_XYZRHW)) ||
      (constants[0] = 9, FAILED(IDirect3DDevice9_SetVertexShaderConstantF(device, 2, constants, 1))) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetVertexShader(device, &vs)) || !vs ||
      FAILED(IDirect3DDevice9_GetFVF(device, &fvf)) || fvf != D3DFVF_XYZ ||
      FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, 2, value, 1)) ||
      value[0] != 1.0f)
    ExitProcess(109);
  IDirect3DVertexShader9_Release(vs);  // GetVertexShader's reference
  IDirect3DStateBlock9_Release(block);

  // A recorded block stores the successful Set* calls: objects, sampler and
  // texture-stage state, and constants.
  if (FAILED(IDirect3DDevice9_BeginStateBlock(device)) ||
      FAILED(IDirect3DDevice9_SetVertexShaderConstantF(device, 256, 0, 0)) ||
      FAILED(IDirect3DDevice9_SetPixelShader(device, ps)) ||
      FAILED(IDirect3DDevice9_SetVertexShader(device, vs)) ||
      FAILED(IDirect3DDevice9_SetSamplerState(device, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT)) ||
      FAILED(IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_ADD)) ||
      (constants[0] = 1, FAILED(IDirect3DDevice9_SetPixelShaderConstantF(device, 2, constants, 1))) ||
      FAILED(IDirect3DDevice9_SetTexture(device, 0, (IDirect3DBaseTexture9*)texture)) ||
      FAILED(IDirect3DDevice9_EndStateBlock(device, &block)) ||
      FAILED(IDirect3DDevice9_SetPixelShader(device, 0)) ||
      FAILED(IDirect3DDevice9_SetVertexShader(device, 0)) ||
      FAILED(IDirect3DDevice9_SetSamplerState(device, 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR)) ||
      FAILED(IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_MODULATE)) ||
      (constants[0] = 9, FAILED(IDirect3DDevice9_SetPixelShaderConstantF(device, 2, constants, 1))) ||
      FAILED(IDirect3DDevice9_SetTexture(device, 0, 0)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetPixelShader(device, &ps)) || !ps ||
      FAILED(IDirect3DDevice9_GetVertexShader(device, &vs)) || !vs ||
      FAILED(IDirect3DDevice9_GetSamplerState(device, 0, D3DSAMP_MINFILTER, &state)) ||
      state != D3DTEXF_POINT ||
      FAILED(IDirect3DDevice9_GetTextureStageState(device, 0, D3DTSS_COLOROP, &state)) ||
      state != D3DTOP_ADD ||
      FAILED(IDirect3DDevice9_GetPixelShaderConstantF(device, 2, value, 1)) ||
      value[0] != 1.0f ||
      FAILED(IDirect3DDevice9_GetTexture(device, 0, &bound)) ||
      (IDirect3DTexture9*)bound != texture)
    ExitProcess(110);
  if (bound) IDirect3DBaseTexture9_Release(bound);
  IDirect3DPixelShader9_Release(ps);   // GetPixelShader's reference
  IDirect3DVertexShader9_Release(vs);  // GetVertexShader's reference
  IDirect3DStateBlock9_Release(block);

  IDirect3DDevice9_SetTexture(device, 0, 0);
  IDirect3DDevice9_SetPixelShader(device, 0);
  IDirect3DDevice9_SetVertexShader(device, 0);
  IDirect3DDevice9_SetFVF(device, 0);
  IDirect3DTexture9_Release(texture);
  IDirect3DVertexShader9_Release(vs);
  IDirect3DPixelShader9_Release(ps);
}

static void TestStateBlock(IDirect3DDevice9* device) {
  IDirect3DStateBlock9* block = 0;
  IDirect3DDevice9* owner = 0;
  IDirect3DTexture9* texture = 0;
  IDirect3DBaseTexture9 *bound = 0, *original;
  DWORD value = 0;
  if (FAILED(IDirect3DDevice9_CreateTexture(device, 4, 4, 1, 0,
          D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, 0)))
    ExitProcess(88);
  original = (IDirect3DBaseTexture9*)texture;
  if (FAILED(IDirect3DDevice9_SetTexture(device, 0, original)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_AMBIENT, 0x123456u)) ||
      FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_ALL, &block)) ||
      FAILED(IDirect3DStateBlock9_GetDevice(block, &owner)) || owner != device)
    ExitProcess(89);
  IDirect3DDevice9_Release(owner);
  IDirect3DTexture9_Release(texture);
  if (FAILED(IDirect3DDevice9_SetTexture(device, 0, 0)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_AMBIENT, 0)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_AMBIENT, &value)) ||
      value != 0x123456u ||
      FAILED(IDirect3DDevice9_GetTexture(device, 0, &bound)) || bound != original)
    ExitProcess(90);
  IDirect3DBaseTexture9_Release(bound);
  if (FAILED(IDirect3DDevice9_SetTexture(device, 0, 0)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_AMBIENT, 0x654321u)) ||
      FAILED(IDirect3DStateBlock9_Capture(block)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_AMBIENT, 0)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetTexture(device, 0, &bound)) || bound ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_AMBIENT, &value)) ||
      value != 0x654321u || IDirect3DStateBlock9_Release(block) != 0)
    ExitProcess(91);
  if (FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 5)) ||
      FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_PIXELSTATE, &block)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 8)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_AMBIENT, 0)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHAREF, &value)) || value != 5 ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_AMBIENT, &value)) || value != 0)
    ExitProcess(92);
  IDirect3DStateBlock9_Release(block);
  if (FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_VERTEXSTATE, &block)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 8)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_AMBIENT, 1)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHAREF, &value)) || value != 8 ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_AMBIENT, &value)) || value != 0)
    ExitProcess(93);
  IDirect3DStateBlock9_Release(block);
  IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 0);
}

// Read back a real alpha-bearing render target and check lock exclusion.
// Deliberately use offscreen plain surfaces, not texture-level aliases.
static void TestReadback(IDirect3DDevice9* device) {
  IDirect3DSurface9 *back = 0, *rt = 0, *sys = 0;
  D3DLOCKED_RECT lock;
  if (FAILED(device->lpVtbl->GetRenderTarget(device, 0, &back)) ||
      FAILED(device->lpVtbl->CreateRenderTarget(device, 4, 4, D3DFMT_A8R8G8B8,
          D3DMULTISAMPLE_NONE, 0, FALSE, &rt, 0)) ||
      FAILED(device->lpVtbl->CreateOffscreenPlainSurface(device, 4, 4,
          D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, 0)))
    ExitProcess(20);
  if (FAILED(device->lpVtbl->SetRenderTarget(device, 0, rt)) ||
      FAILED(device->lpVtbl->Clear(device, 0, 0, D3DCLEAR_TARGET, 0x40203040u, 1.0f, 0)))
    ExitProcess(21);
  if (FAILED(sys->lpVtbl->LockRect(sys, &lock, 0, 0))) ExitProcess(22);
  if (sys->lpVtbl->LockRect(sys, &lock, 0, 0) != D3DERR_INVALIDCALL ||
      device->lpVtbl->GetRenderTargetData(device, rt, sys) != D3DERR_INVALIDCALL)
    ExitProcess(23);
  if (FAILED(sys->lpVtbl->UnlockRect(sys)) ||
      sys->lpVtbl->UnlockRect(sys) != D3DERR_INVALIDCALL ||
      FAILED(device->lpVtbl->GetRenderTargetData(device, rt, sys)) ||
      FAILED(sys->lpVtbl->LockRect(sys, &lock, 0, D3DLOCK_READONLY)))
    ExitProcess(24);
  {
    int x, y;
    for (y = 0; y < 4; ++y) {
      const DWORD* row = (const DWORD*)((const char*)lock.pBits + y * lock.Pitch);
      for (x = 0; x < 4; ++x)
        if (row[x] != 0x40203040u) ExitProcess(25);
    }
  }
  sys->lpVtbl->UnlockRect(sys);
  if (FAILED(device->lpVtbl->SetRenderTarget(device, 0, back))) ExitProcess(26);
  // Give standalone DEFAULT surfaces a non-uniform partial copy and
  // verify the exact destination rectangle in their lockable memory.
  IDirect3DSurface9* plain = 0;
  if (FAILED(device->lpVtbl->CreateOffscreenPlainSurface(device, 4, 4,
          D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &plain, 0)) ||
      FAILED(plain->lpVtbl->LockRect(plain, &lock, 0, 0))) ExitProcess(38);
  {
    int x, y;
    for (y = 0; y < 4; ++y) {
      DWORD* row = (DWORD*)((char*)lock.pBits + y * lock.Pitch);
      for (x = 0; x < 4; ++x) row[x] = 0xFF010203u;
    }
  }
  if (FAILED(plain->lpVtbl->UnlockRect(plain))) ExitProcess(39);
  RECT rect = {0, 0, 2, 2};
  POINT offset = {1, 1};
  if (FAILED(device->lpVtbl->UpdateSurface(device, sys, &rect, plain, &offset)) ||
      FAILED(plain->lpVtbl->LockRect(plain, &lock, 0, D3DLOCK_READONLY))) ExitProcess(40);
  {
    int x, y;
    for (y = 0; y < 4; ++y) {
      const DWORD* row = (const DWORD*)((const char*)lock.pBits + y * lock.Pitch);
      for (x = 0; x < 4; ++x) {
        const DWORD expected = x >= 1 && x <= 2 && y >= 1 && y <= 2 ?
                               0x40203040u : 0xFF010203u;
        if (row[x] != expected) ExitProcess(41);
      }
    }
  }
  plain->lpVtbl->UnlockRect(plain);
  plain->lpVtbl->Release(plain);
  sys->lpVtbl->Release(sys);
  rt->lpVtbl->Release(rt);
  back->lpVtbl->Release(back);
}

// D3D9 advertises READ_SCANLINE. The status must change over time: a
// constant {0, 0} makes a vblank wait spin forever.
static void TestRasterStatus(IDirect3DDevice9* device) {
  D3DRASTER_STATUS invalid = {0, 0};
  if (device->lpVtbl->GetRasterStatus(device, 1, &invalid) != D3DERR_INVALIDCALL)
    ExitProcess(71);
  bool moved = false;
  for (int i = 0; i < 20; i++) {
    D3DRASTER_STATUS status = {0, 0};
    if (FAILED(device->lpVtbl->GetRasterStatus(device, 0, &status))) ExitProcess(71);
    if (status.ScanLine != 0 || status.InVBlank) moved = true;
    Sleep(1);
  }
  if (!moved) ExitProcess(72);
}

// A corrupt DDS header must be a data error, not an out-of-bounds walk:
// 0xFFFFFFFF mip levels would shift past the word width and wrap the
// level-size sum.
static void TestMalformedDds(IDirect3DDevice9* device) {
  BYTE data[128] = {0};
  memcpy(data, "DDS ", 4);
  *(DWORD*)(data + 4) = 124;         // dwSize
  *(DWORD*)(data + 12) = 16;         // dwHeight
  *(DWORD*)(data + 16) = 16;         // dwWidth
  *(DWORD*)(data + 28) = 0xFFFFFFFF; // dwMipMapCount
  *(DWORD*)(data + 76) = 32;         // DDS_PIXELFORMAT.dwSize
  *(DWORD*)(data + 80) = 0x40;       // DDPF_RGB
  *(DWORD*)(data + 88) = 32;         // dwRGBBitCount
  *(DWORD*)(data + 92) = 0x00FF0000; // R
  *(DWORD*)(data + 96) = 0x0000FF00; // G
  *(DWORD*)(data + 100) = 0x000000FF; // B
  *(DWORD*)(data + 104) = 0xFF000000; // A
  *(DWORD*)(data + 108) = 0x1000;    // DDSCAPS_TEXTURE
  IDirect3DTexture9* texture = 0;
  const HRESULT hr = D3DXCreateTextureFromFileInMemory(
      device, data, sizeof data, &texture);
  if (hr != 0x88760B59 /* D3DXERR_INVALIDDATA */ || texture)
    ExitProcess(70);
}

// A system-memory chain's smaller mip must update a matching dynamic
// destination, including the destination's CPU lock shadow.
static void TestUpdateTexture(IDirect3DDevice9* device) {
  IDirect3DTexture9 *src = 0, *dst = 0, *wrong = 0;
  D3DLOCKED_RECT lock;
  if (FAILED(device->lpVtbl->CreateTexture(device, 4, 4, 2, 0,
          D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &src, 0)) ||
      FAILED(device->lpVtbl->CreateTexture(device, 2, 2, 1, D3DUSAGE_DYNAMIC,
          D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &dst, 0)) ||
      FAILED(device->lpVtbl->CreateTexture(device, 3, 3, 1, 0,
          D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &wrong, 0)))
    ExitProcess(31);
  if (FAILED(dst->lpVtbl->LockRect(dst, 0, &lock, 0, 0))) ExitProcess(32);
  if (device->lpVtbl->UpdateTexture(device, (IDirect3DBaseTexture9*)src,
          (IDirect3DBaseTexture9*)dst) != D3DERR_INVALIDCALL ||
      FAILED(dst->lpVtbl->UnlockRect(dst, 0))) ExitProcess(33);
  if (FAILED(src->lpVtbl->LockRect(src, 1, &lock, 0, 0))) ExitProcess(34);
  {
    int x, y;
    for (y = 0; y < 2; ++y) {
      DWORD* row = (DWORD*)((char*)lock.pBits + y * lock.Pitch);
      for (x = 0; x < 2; ++x) row[x] = 0x40718293u;
    }
  }
  if (device->lpVtbl->UpdateTexture(device, (IDirect3DBaseTexture9*)src,
          (IDirect3DBaseTexture9*)dst) != D3DERR_INVALIDCALL ||
      FAILED(src->lpVtbl->UnlockRect(src, 1))) ExitProcess(35);
  if (device->lpVtbl->UpdateTexture(device, (IDirect3DBaseTexture9*)src,
          (IDirect3DBaseTexture9*)wrong) != D3DERR_INVALIDCALL ||
      FAILED(device->lpVtbl->UpdateTexture(device, (IDirect3DBaseTexture9*)src,
          (IDirect3DBaseTexture9*)dst)) ||
      FAILED(dst->lpVtbl->LockRect(dst, 0, &lock, 0, D3DLOCK_READONLY)))
    ExitProcess(36);
  {
    int x, y;
    for (y = 0; y < 2; ++y) {
      const DWORD* row = (const DWORD*)((const char*)lock.pBits + y * lock.Pitch);
      for (x = 0; x < 2; ++x) if (row[x] != 0x40718293u) ExitProcess(37);
    }
  }
  dst->lpVtbl->UnlockRect(dst, 0);
  wrong->lpVtbl->Release(wrong);
  dst->lpVtbl->Release(dst);
  src->lpVtbl->Release(src);
}

// Query contract tests: do not assert a fabricated sample count is a
// hardware result. An ended query must not change when the viewport changes.
static void TestQueries(IDirect3DDevice9* device) {
  IDirect3DQuery9 *event = 0, *occ = 0;
  DWORD result = 0, before = 0;
  D3DVIEWPORT9 original, changed;
  if (FAILED(device->lpVtbl->CreateQuery(device, D3DQUERYTYPE_EVENT, &event)) ||
      FAILED(event->lpVtbl->Issue(event, D3DISSUE_END)) ||
      event->lpVtbl->GetData(event, 0, 0, D3DGETDATA_FLUSH) != D3D_OK ||
      event->lpVtbl->GetData(event, &result, sizeof(result), 0) != D3D_OK ||
      result != TRUE) ExitProcess(61);
  if (event->lpVtbl->GetData(event, &result, 1, 0) != D3DERR_INVALIDCALL ||
      event->lpVtbl->GetData(event, 0, sizeof(result), 0) != D3DERR_INVALIDCALL ||
      event->lpVtbl->Issue(event, D3DISSUE_BEGIN) != D3DERR_INVALIDCALL) ExitProcess(43);
  if (FAILED(device->lpVtbl->CreateQuery(device, D3DQUERYTYPE_OCCLUSION, &occ)) ||
      FAILED(occ->lpVtbl->Issue(occ, D3DISSUE_BEGIN)) ||
      !FAILED(occ->lpVtbl->GetData(occ, 0, 0, 0)) ||
      FAILED(occ->lpVtbl->Issue(occ, D3DISSUE_END)) ||
      occ->lpVtbl->GetData(occ, &before, sizeof(before), D3DGETDATA_FLUSH) != D3D_OK)
    ExitProcess(44);
  if (FAILED(device->lpVtbl->GetViewport(device, &original))) ExitProcess(45);
  changed = original;
  changed.Width = original.Width > 1 ? original.Width / 2 : 1;
  if (FAILED(device->lpVtbl->SetViewport(device, &changed)) ||
      occ->lpVtbl->GetData(occ, 0, 0, 0) != D3D_OK ||
      occ->lpVtbl->GetData(occ, &result, sizeof(result), 0) != D3D_OK ||
      result != before ||
      FAILED(device->lpVtbl->SetViewport(device, &original))) ExitProcess(45);
  event->lpVtbl->Release(event);
  occ->lpVtbl->Release(occ);
}

// DXT1 copies are exact block copies, including 2x2 and 1x1 mips.
// The two source blocks have deliberately different bit patterns.
static void TestCompressedUpload(IDirect3DDevice9* device) {
  static const BYTE blocks[16] = {0x00,0xf8,0xe0,0x07,0x11,0x22,0x33,0x44,
                                  0x1f,0x00,0xff,0xff,0x55,0x66,0x77,0x88};
  IDirect3DTexture9* texture = 0;
  if (FAILED(device->lpVtbl->CreateTexture(device, 4, 4, 3, 0, D3DFMT_DXT1,
             D3DPOOL_SYSTEMMEM, &texture, 0))) ExitProcess(46);
  for (UINT level = 0; level < 3; ++level) {
    IDirect3DSurface9* surface = 0;
    D3DLOCKED_RECT lock;
    LONG size = 4 >> level;
    RECT source = {4, 0, 4 + size, size};
    if (FAILED(texture->lpVtbl->GetSurfaceLevel(texture, level, &surface)) ||
        FAILED(surface->lpVtbl->LockRect(surface, &lock, 0, 0))) ExitProcess(47);
    if (D3DXLoadSurfaceFromMemory(surface, 0, 0, blocks, D3DFMT_DXT1, 16,
                                 0, &source, D3DX_FILTER_NONE, 0) != D3DERR_INVALIDCALL ||
        FAILED(surface->lpVtbl->UnlockRect(surface))) ExitProcess(48);
    // Row pitch must cover the source origin as well as the copied block.
    if (D3DXLoadSurfaceFromMemory(surface, 0, 0, blocks, D3DFMT_DXT1, 8,
                                 0, &source, D3DX_FILTER_NONE, 0) != D3DERR_INVALIDCALL)
      ExitProcess(49);
    RECT huge = {4, 0x40000000L, 4 + size, 0x40000000L + size};
    if (D3DXLoadSurfaceFromMemory(surface, 0, 0, blocks, D3DFMT_DXT1, 16,
                                 0, &huge, D3DX_FILTER_NONE, 0) != D3DERR_INVALIDCALL)
      ExitProcess(50);
    if (FAILED(D3DXLoadSurfaceFromMemory(surface, 0, 0, blocks, D3DFMT_DXT1, 16,
                                        0, &source, D3DX_FILTER_NONE, 0)) ||
        FAILED(surface->lpVtbl->LockRect(surface, &lock, 0, D3DLOCK_READONLY)))
      ExitProcess(51);
    for (int i = 0; i < 8; ++i)
      if (((const BYTE*)lock.pBits)[i] != blocks[i + 8]) ExitProcess(52);
    surface->lpVtbl->UnlockRect(surface);
    surface->lpVtbl->Release(surface);
  }
  texture->lpVtbl->Release(texture);
}

// NULL textures are not sampleable and must not alter guest color masks.
static void TestNullTarget(IDirect3DDevice9* device) {
  const D3DFORMAT nullfmt = (D3DFORMAT)MAKEFOURCC('N','U','L','L');
  IDirect3DTexture9* texture = 0;
  IDirect3DSurface9 *surface = 0, *back = 0;
  DWORD mask = 0;
  if (FAILED(device->lpVtbl->GetRenderTarget(device, 0, &back)) ||
      FAILED(device->lpVtbl->CreateTexture(device, 64, 64, 1,
          D3DUSAGE_RENDERTARGET, nullfmt, D3DPOOL_DEFAULT, &texture, 0)) ||
      FAILED(texture->lpVtbl->GetSurfaceLevel(texture, 0, &surface))) ExitProcess(53);
  if (device->lpVtbl->SetTexture(device, 0, (IDirect3DBaseTexture9*)texture) != D3DERR_INVALIDCALL ||
      FAILED(device->lpVtbl->SetRenderTarget(device, 0, surface)) ||
      FAILED(device->lpVtbl->GetRenderState(device, D3DRS_COLORWRITEENABLE, &mask)) ||
      mask != 15) ExitProcess(54);
  // Write depth through NULL, then switch to a real color target with
  // the same depth buffer. A farther fragment must fail and a nearer
  // one must draw, without the game resetting COLORWRITEENABLE.
  IDirect3DSurface9 *depth = 0, *color = 0, *sys = 0;
  if (FAILED(device->lpVtbl->CreateDepthStencilSurface(device, 64, 64,
           D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &depth, 0)) ||
      FAILED(device->lpVtbl->CreateRenderTarget(device, 64, 64,
           D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &color, 0)) ||
      FAILED(device->lpVtbl->CreateOffscreenPlainSurface(device, 64, 64,
           D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, 0)) ||
      FAILED(device->lpVtbl->SetDepthStencilSurface(device, depth))) ExitProcess(55);
  device->lpVtbl->SetFVF(device, D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
  device->lpVtbl->SetRenderState(device, D3DRS_ZENABLE, D3DZB_TRUE);
  device->lpVtbl->SetRenderState(device, D3DRS_ZWRITEENABLE, TRUE);
  device->lpVtbl->SetRenderState(device, D3DRS_ZFUNC, D3DCMP_LESS);
  static const Vertex near_tri[] = {
      {8,8,.25f,1,0xFFFF0000u}, {56,8,.25f,1,0xFFFF0000u}, {8,56,.25f,1,0xFFFF0000u}};
  static const Vertex far_tri[] = {
      {8,8,.75f,1,0xFF00FF00u}, {56,8,.75f,1,0xFF00FF00u}, {8,56,.75f,1,0xFF00FF00u}};
  static const Vertex nearest_tri[] = {
      {8,8,.125f,1,0xFF0000FFu}, {56,8,.125f,1,0xFF0000FFu}, {8,56,.125f,1,0xFF0000FFu}};
  if (FAILED(device->lpVtbl->BeginScene(device)) ||
      FAILED(device->lpVtbl->Clear(device, 0, 0, D3DCLEAR_ZBUFFER, 0, 1.0f, 0)) ||
      FAILED(device->lpVtbl->DrawPrimitiveUP(device, D3DPT_TRIANGLELIST, 1,
                                             near_tri, sizeof(Vertex))) ||
      FAILED(device->lpVtbl->SetRenderTarget(device, 0, color)) ||
      FAILED(device->lpVtbl->Clear(device, 0, 0, D3DCLEAR_TARGET, 0xFF000000u, 1.0f, 0)) ||
      FAILED(device->lpVtbl->DrawPrimitiveUP(device, D3DPT_TRIANGLELIST, 1,
                                             far_tri, sizeof(Vertex))) ||
      FAILED(device->lpVtbl->EndScene(device))) ExitProcess(56);
  for (int pass = 0; pass < 2; ++pass) {
    D3DLOCKED_RECT lock;
    if (FAILED(device->lpVtbl->GetRenderTargetData(device, color, sys)) ||
        FAILED(sys->lpVtbl->LockRect(sys, &lock, 0, D3DLOCK_READONLY))) ExitProcess(57);
    const DWORD* row = (const DWORD*)((const char*)lock.pBits + 16 * lock.Pitch);
    if (row[16] != (pass ? 0xFF0000FFu : 0xFF000000u)) ExitProcess(58);
    sys->lpVtbl->UnlockRect(sys);
    if (!pass && (FAILED(device->lpVtbl->BeginScene(device)) ||
        FAILED(device->lpVtbl->DrawPrimitiveUP(device, D3DPT_TRIANGLELIST, 1,
                                               nearest_tri, sizeof(Vertex))) ||
        FAILED(device->lpVtbl->EndScene(device)))) ExitProcess(59);
  }
  device->lpVtbl->SetRenderState(device, D3DRS_ZENABLE, D3DZB_FALSE);
  device->lpVtbl->SetRenderState(device, D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
  if (FAILED(device->lpVtbl->SetDepthStencilSurface(device, 0)) ||
      FAILED(device->lpVtbl->SetRenderTarget(device, 0, back))) ExitProcess(60);
  sys->lpVtbl->Release(sys);
  color->lpVtbl->Release(color);
  depth->lpVtbl->Release(depth);
  surface->lpVtbl->Release(surface);
  texture->lpVtbl->Release(texture);
  back->lpVtbl->Release(back);
}

// D3DXFillTexture calls its callback per texel at every level and keeps
// float/16-bit precision. The native oracle (D3DX 9.35 on an NVIDIA
// adapter) reports 65792 calls for 257x256 and the same first texels.
static LONG fill_calls;
// The host invokes this callback; export it as an explicit lift root.
__declspec(dllexport) void WINAPI FillCallback(D3DXVECTOR4* out, const D3DXVECTOR2* uv,
                                              const D3DXVECTOR2* texel, void* data) {
  (void)texel;
  (void)data;
  InterlockedIncrement(&fill_calls);
  out->x = uv->x;
  out->y = uv->y;
  out->z = 0.25f;
  out->w = 1.0f;
}

static void TestFillTexture(IDirect3DDevice9* device) {
  IDirect3DTexture9* tex = 0;
  D3DLOCKED_RECT lock;
  fill_calls = 0;
  if (FAILED(device->lpVtbl->CreateTexture(device, 257, 256, 1, 0,
          D3DFMT_A32B32G32R32F, D3DPOOL_MANAGED, &tex, 0)) ||
      FAILED(D3DXFillTexture(tex, FillCallback, 0))) ExitProcess(62);
  if (fill_calls != 257 * 256) ExitProcess(63);
  if (FAILED(tex->lpVtbl->LockRect(tex, 0, &lock, 0, D3DLOCK_READONLY)))
    ExitProcess(64);
  {
    const float* p = (const float*)lock.pBits;
    const float ex = 0.5f / 257.0f, ey = 0.5f / 256.0f;
    if (p[0] < ex - 1e-6f || p[0] > ex + 1e-6f ||
        p[1] < ey - 1e-6f || p[1] > ey + 1e-6f ||
        p[2] < 0.249f || p[2] > 0.251f || p[3] != 1.0f) ExitProcess(65);
  }
  tex->lpVtbl->UnlockRect(tex, 0);
  tex->lpVtbl->Release(tex);

  if (FAILED(device->lpVtbl->CreateTexture(device, 64, 64, 1, 0,
          D3DFMT_A16B16G16R16, D3DPOOL_MANAGED, &tex, 0)) ||
      FAILED(D3DXFillTexture(tex, FillCallback, 0)) ||
      FAILED(tex->lpVtbl->LockRect(tex, 0, &lock, 0, D3DLOCK_READONLY)))
    ExitProcess(66);
  {
    const WORD* p = (const WORD*)lock.pBits;
    if (p[0] != 512 || p[1] != 512 || p[2] != 16384 || p[3] != 65535)
      ExitProcess(67);
  }
  tex->lpVtbl->UnlockRect(tex, 0);
  tex->lpVtbl->Release(tex);

  if (FAILED(device->lpVtbl->CreateTexture(device, 64, 64, 1, 0,
          D3DFMT_L8, D3DPOOL_MANAGED, &tex, 0)) ||
      FAILED(D3DXFillTexture(tex, FillCallback, 0)) ||
      FAILED(tex->lpVtbl->LockRect(tex, 0, &lock, 0, D3DLOCK_READONLY)))
    ExitProcess(68);
  if (((const BYTE*)lock.pBits)[0] != 7) ExitProcess(68);
  tex->lpVtbl->UnlockRect(tex, 0);
  tex->lpVtbl->Release(tex);
}

static void TestRG16(IDirect3DDevice9* device, BOOL render_target) {
  IDirect3DTexture9* tex = 0;
  IDirect3DCubeTexture9* cube = 0;
  D3DLOCKED_RECT lock;
  if (FAILED(IDirect3DDevice9_CreateTexture(device, 64, 32, 1, 0,
          D3DFMT_G16R16, D3DPOOL_MANAGED, &tex, 0)) ||
      FAILED(D3DXFillTexture(tex, FillCallback, 0)) ||
      FAILED(IDirect3DTexture9_LockRect(tex, 0, &lock, 0, D3DLOCK_READONLY)))
    ExitProcess(171);
  const WORD* words = (const WORD*)lock.pBits;
  if (lock.Pitch != 64 * 4 || words[0] != 512 || words[1] != 1024)
    ExitProcess(172);
  IDirect3DTexture9_UnlockRect(tex, 0);
  IDirect3DTexture9_Release(tex);

  static const DWORD dds[36] = {
      [0] = 0x20534444, [1] = 124, [2] = 0x100f, [3] = 2, [4] = 2, [5] = 8,
      [19] = 32, [20] = 0x40, [22] = 32, [23] = 0x0000ffff, [24] = 0xffff0000,
      [27] = 0x1000, [32] = 0xabc01234, [33] = 0xabc41238,
      [34] = 0xabc8123c, [35] = 0xabcc1240,
  };
  if (FAILED(D3DXCreateTextureFromFileInMemory(device, dds, sizeof dds, &tex)) ||
      FAILED(IDirect3DTexture9_LockRect(tex, 1, &lock, 0, D3DLOCK_READONLY)) ||
      lock.Pitch != 4 || *(const DWORD*)lock.pBits != 0xabc6123au)
    ExitProcess(181);
  IDirect3DTexture9_UnlockRect(tex, 1);
  IDirect3DTexture9_Release(tex);

  if (FAILED(IDirect3DDevice9_CreateCubeTexture(device, 4, 2, 0,
          D3DFMT_G16R16, D3DPOOL_MANAGED, &cube, 0)))
    ExitProcess(173);
  for (int face = 0; face < 6; ++face) {
    if (FAILED(IDirect3DCubeTexture9_LockRect(cube, face, 1, &lock, 0, 0)) ||
        lock.Pitch != 8)
      ExitProcess(174);
    WORD* pair = (WORD*)((BYTE*)lock.pBits + lock.Pitch + 4);
    pair[0] = 0x1234 + face;
    pair[1] = 0xabcd - face;
    if (FAILED(IDirect3DCubeTexture9_UnlockRect(cube, face, 1))) ExitProcess(175);
  }
  for (int face = 0; face < 6; ++face) {
    IDirect3DSurface9* surface = 0;
    D3DSURFACE_DESC desc;
    if (FAILED(IDirect3DCubeTexture9_GetCubeMapSurface(cube, face, 1, &surface)) ||
        FAILED(IDirect3DSurface9_GetDesc(surface, &desc)) || desc.Format != D3DFMT_G16R16 ||
        desc.Width != 2 || desc.Height != 2 ||
        FAILED(IDirect3DSurface9_LockRect(surface, &lock, 0, D3DLOCK_READONLY)))
      ExitProcess(176);
    const WORD* pair = (const WORD*)((const BYTE*)lock.pBits + lock.Pitch + 4);
    if (pair[0] != 0x1234 + face || pair[1] != 0xabcd - face) ExitProcess(177);
    IDirect3DSurface9_UnlockRect(surface);
    IDirect3DSurface9_Release(surface);
  }
  IDirect3DCubeTexture9_Release(cube);

  if (render_target) {
    IDirect3DSurface9 *back = 0, *target = 0, *copy = 0;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &back)) ||
        FAILED(IDirect3DDevice9_CreateRenderTarget(device, 4, 4, D3DFMT_G16R16,
            D3DMULTISAMPLE_NONE, 0, FALSE, &target, 0)) ||
        FAILED(IDirect3DDevice9_CreateOffscreenPlainSurface(device, 4, 4, D3DFMT_G16R16,
            D3DPOOL_SYSTEMMEM, &copy, 0)) ||
        IDirect3DDevice9_StretchRect(device, target, 0, back, 0, D3DTEXF_NONE) != D3DERR_INVALIDCALL ||
        IDirect3DDevice9_StretchRect(device, back, 0, target, 0, D3DTEXF_NONE) != D3DERR_INVALIDCALL ||
        FAILED(IDirect3DDevice9_SetRenderTarget(device, 0, target)) ||
        FAILED(IDirect3DDevice9_Clear(device, 0, 0, D3DCLEAR_TARGET, 0xff2173b5u, 1, 0)) ||
        FAILED(IDirect3DDevice9_GetRenderTargetData(device, target, copy)) ||
        FAILED(IDirect3DSurface9_LockRect(copy, &lock, 0, D3DLOCK_READONLY)))
      ExitProcess(178);
    const WORD* pair = (const WORD*)lock.pBits;
    if (pair[0] != 0x2121 || pair[1] != 0x7373) ExitProcess(179);
    IDirect3DSurface9_UnlockRect(copy);
    if (FAILED(IDirect3DDevice9_SetRenderTarget(device, 0, back))) ExitProcess(180);
    IDirect3DSurface9_Release(copy);
    IDirect3DSurface9_Release(target);
    IDirect3DSurface9_Release(back);
  }
}

void entry(void) {
  HWND window = CreateWindowExA(0, "static", "d3d9 frame", WS_POPUP, 0, 0, 64, 64,
                                0, 0, 0, 0);
  if (!window) ExitProcess(1);

  // Resolving a real export before any import has been called must load the
  // companion module and return a callable thunk.
  HMODULE d3d9_module = GetModuleHandleA("d3d9.dll");
  IDirect3D9* (WINAPI* create_d3d9)(UINT) =
      (IDirect3D9 * (WINAPI*)(UINT))(void*)(
          d3d9_module ? GetProcAddress(d3d9_module, "Direct3DCreate9") : 0);
  if (!create_d3d9) ExitProcess(69);

  IDirect3D9* d3d = create_d3d9(D3D_SDK_VERSION);
  if (!d3d) ExitProcess(2);
  D3DCAPS9 caps;
  if (FAILED(d3d->lpVtbl->GetDeviceCaps(d3d, 0, D3DDEVTYPE_HAL, &caps)) ||
      (caps.Caps2 & (D3DCAPS2_CANAUTOGENMIPMAP | D3DCAPS2_FULLSCREENGAMMA)) ||
      (caps.TextureCaps & (D3DPTEXTURECAPS_VOLUMEMAP | D3DPTEXTURECAPS_MIPVOLUMEMAP)) ||
      caps.MaxVolumeExtent || caps.VolumeTextureFilterCaps || caps.VolumeTextureAddressCaps)
    ExitProcess(73);
  if (d3d->lpVtbl->CheckDeviceFormat(d3d, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
                                    D3DUSAGE_AUTOGENMIPMAP, D3DRTYPE_TEXTURE,
                                    D3DFMT_A8R8G8B8) != D3DOK_NOAUTOGEN)
    ExitProcess(74);

  if (FAILED(IDirect3D9_CheckDeviceFormat(d3d, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
          0, D3DRTYPE_TEXTURE, D3DFMT_G16R16)) ||
      FAILED(IDirect3D9_CheckDeviceFormat(d3d, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
          0, D3DRTYPE_CUBETEXTURE, D3DFMT_G16R16)) ||
      IDirect3D9_CheckDeviceFormat(d3d, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
          D3DUSAGE_QUERY_SRGBREAD, D3DRTYPE_TEXTURE, D3DFMT_G16R16) != D3DERR_NOTAVAILABLE)
    ExitProcess(170);
  const BOOL rg16_target = SUCCEEDED(IDirect3D9_CheckDeviceFormat(d3d, 0,
      D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE,
      D3DFMT_G16R16));

  D3DPRESENT_PARAMETERS pp = {0};
  pp.Windowed = TRUE;
  pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
  pp.BackBufferFormat = D3DFMT_X8R8G8B8;
  pp.BackBufferWidth = 64;
  pp.BackBufferHeight = 64;
  pp.hDeviceWindow = window;
  pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
  IDirect3DDevice9* device = 0;
  if (FAILED(d3d->lpVtbl->CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL,
                                       window, D3DCREATE_SOFTWARE_VERTEXPROCESSING,
                                       &pp, &device)))
    ExitProcess(3);

  device->lpVtbl->SetRenderState(device, D3DRS_LIGHTING, FALSE);
  device->lpVtbl->SetRenderState(device, D3DRS_CULLMODE, D3DCULL_NONE);
  device->lpVtbl->SetRenderState(device, D3DRS_ZENABLE, D3DZB_FALSE);
  TestRasterStatus(device);
  TestMaterialAndLights(device);
  TestLitDraw(device);
  TestStateBlock(device);
  TestRecordedStateBlock(device);
  TestRecordingSemantics(device);
  TestCaptureMasksAndLights(device);
  TestStateBlockLifetime(device);
  TestShaderAndSamplerStateBlocks(device);
  TestStreamStateBlocks(device);
  TestMalformedDds(device);
  TestReadback(device);
  TestUpdateTexture(device);
  TestQueries(device);
  TestCompressedUpload(device);
  TestNullTarget(device);
  TestFillTexture(device);
  TestRG16(device, rg16_target);

  // The vertex shader reads clip-space POSITION from stream 0, passes it
  // through and takes its colour from c0; the pixel shader scales it by
  // its own c0. Both constants are set through the device below.
  static const char kVs[] =
      "float4 tint : register(c0);\n"
      "struct VOut { float4 pos : POSITION; float4 color : COLOR0; };\n"
      "VOut main(float4 pos : POSITION) {\n"
      "  VOut o;\n"
      "  o.pos = pos;\n"
      "  o.color = tint;\n"
      "  return o;\n"
      "}\n";
  static const char kPs[] =
      "float4 tint : register(c0);\n"
      "float4 main(float4 color : COLOR0) : COLOR {\n"
      "  return color * tint;\n"
      "}\n";
  static const char kPsTex[] =
      "sampler2D s0 : register(s0);\n"
      "float4 main() : COLOR {\n"
      "  return tex2D(s0, float2(0.5, 0.5));\n"
      "}\n";
  IDirect3DVertexShader9* vs = 0;
  IDirect3DPixelShader9* ps = 0;
  IDirect3DPixelShader9* ps_tex = 0;
  if (CompileVertexShader(kVs, sizeof kVs - 1, device, &vs)) ExitProcess(4);
  if (CompilePixelShader(kPs, sizeof kPs - 1, device, &ps)) ExitProcess(5);
  if (CompilePixelShader(kPsTex, sizeof kPsTex - 1, device, &ps_tex)) ExitProcess(13);

  device->lpVtbl->BeginScene(device);
  device->lpVtbl->Clear(device, 0, 0, D3DCLEAR_TARGET, 0xFF203040, 1.0f, 0);

  // The fixed-function quad covers (8, 8)-(56, 56); pixel (32, 32) is white
  // and (2, 2) keeps the clear colour.
  device->lpVtbl->SetFVF(device, D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
  static const Vertex quad[6] = {
      {8.0f, 8.0f, 0.5f, 1.0f, 0xFFFFFFFFu},
      {56.0f, 8.0f, 0.5f, 1.0f, 0xFFFFFFFFu},
      {8.0f, 56.0f, 0.5f, 1.0f, 0xFFFFFFFFu},
      {56.0f, 8.0f, 0.5f, 1.0f, 0xFFFFFFFFu},
      {56.0f, 56.0f, 0.5f, 1.0f, 0xFFFFFFFFu},
      {8.0f, 56.0f, 0.5f, 1.0f, 0xFFFFFFFFu},
  };
  device->lpVtbl->DrawPrimitiveUP(device, D3DPT_TRIANGLELIST, 2, quad, sizeof(Vertex));

  // The shader triangle covers the top-right quadrant of the frame in clip
  // space; pixel (48, 18) turns red over the white quad. The vertex shader's
  // c0 is white, the pixel shader's c0 red.
  device->lpVtbl->SetVertexShader(device, vs);
  device->lpVtbl->SetPixelShader(device, ps);
  static const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  static const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
  device->lpVtbl->SetVertexShaderConstantF(device, 0, white, 1);
  device->lpVtbl->SetPixelShaderConstantF(device, 0, red, 1);
  device->lpVtbl->SetFVF(device, D3DFVF_XYZ);
  static const float tri[9] = {
      0.2f, 0.2f, 0.5f,
      0.9f, 0.2f, 0.5f,
      0.2f, 0.9f, 0.5f,
  };
  device->lpVtbl->DrawPrimitiveUP(device, D3DPT_TRIANGLELIST, 1, tri, 3 * sizeof(float));

  // The same shader pair, now with a managed vertex buffer and an index
  // buffer: pixel (10, 45) is green (the pixel shader's c0 is white).
  IDirect3DVertexBuffer9* vb = 0;
  if (FAILED(device->lpVtbl->CreateVertexBuffer(device, 3 * 3 * sizeof(float), 0,
                                                D3DFVF_XYZ, D3DPOOL_MANAGED, &vb, 0)))
    ExitProcess(6);
  void* locked = 0;
  if (FAILED(vb->lpVtbl->Lock(vb, 0, 0, &locked, 0))) ExitProcess(7);
  {
    float* p = (float*)locked;
    static const float verts[9] = {
        -0.9f, -0.2f, 0.5f,
        -0.2f, -0.2f, 0.5f,
        -0.9f, -0.9f, 0.5f,
    };
    int i;
    for (i = 0; i < 9; i++) p[i] = verts[i];
  }
  vb->lpVtbl->Unlock(vb);

  IDirect3DIndexBuffer9* ib = 0;
  if (FAILED(device->lpVtbl->CreateIndexBuffer(device, 3 * sizeof(WORD), 0,
                                               D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, 0)))
    ExitProcess(8);
  if (FAILED(ib->lpVtbl->Lock(ib, 0, 0, &locked, 0))) ExitProcess(9);
  {
    WORD* p = (WORD*)locked;
    p[0] = 0;
    p[1] = 1;
    p[2] = 2;
  }
  ib->lpVtbl->Unlock(ib);

  device->lpVtbl->SetStreamSource(device, 0, vb, 0, 3 * sizeof(float));
  device->lpVtbl->SetIndices(device, ib);
  static const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
  device->lpVtbl->SetVertexShaderConstantF(device, 0, green, 1);
  device->lpVtbl->SetPixelShaderConstantF(device, 0, white, 1);
  if (FAILED(device->lpVtbl->DrawIndexedPrimitive(device, D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1)))
    ExitProcess(10);

  // A 4x4 magenta texture through CreateTexture/LockRect: the pixel shader
  // samples it, so pixel (48, 48) is magenta.
  IDirect3DTexture9* tex = 0;
  if (FAILED(device->lpVtbl->CreateTexture(device, 4, 4, 1, 0, D3DFMT_A8R8G8B8,
                                           D3DPOOL_MANAGED, &tex, 0)))
    ExitProcess(11);
  D3DLOCKED_RECT locked_rect;
  if (FAILED(tex->lpVtbl->LockRect(tex, 0, &locked_rect, 0, 0))) ExitProcess(12);
  {
    int y, x;
    for (y = 0; y < 4; y++) {
      DWORD* row = (DWORD*)((char*)locked_rect.pBits + y * locked_rect.Pitch);
      for (x = 0; x < 4; x++) row[x] = 0xFFFF00FFu;
    }
  }
  tex->lpVtbl->UnlockRect(tex, 0);

  // Exercise a SYSTEMMEM offscreen source and a partial copy to a
  // DEFAULT texture. The sample at (0.5, 0.5) must see magenta, while
  // invalid source rectangles and locked surfaces are rejected.
  IDirect3DSurface9 *sys = 0, *target = 0;
  IDirect3DTexture9* uploaded = 0;
  if (FAILED(device->lpVtbl->CreateOffscreenPlainSurface(device, 4, 4,
          D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, 0)) ||
      FAILED(device->lpVtbl->CreateTexture(device, 4, 4, 1, 0,
          D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &uploaded, 0)) ||
      FAILED(uploaded->lpVtbl->GetSurfaceLevel(uploaded, 0, &target)))
    ExitProcess(27);
  if (FAILED(sys->lpVtbl->LockRect(sys, &locked_rect, 0, 0))) ExitProcess(28);
  {
    int y, x;
    for (y = 0; y < 4; y++) {
      DWORD* row = (DWORD*)((char*)locked_rect.pBits + y * locked_rect.Pitch);
      for (x = 0; x < 4; x++) row[x] = 0xFFFF00FFu;
    }
  }
  if (device->lpVtbl->UpdateSurface(device, sys, 0, target, 0) != D3DERR_INVALIDCALL ||
      FAILED(sys->lpVtbl->UnlockRect(sys)))
    ExitProcess(29);
  {
    RECT bad = {-1, 0, 4, 4};
    RECT part = {0, 0, 3, 3};
    POINT offset = {1, 1};
    if (device->lpVtbl->UpdateSurface(device, sys, &bad, target, 0) != D3DERR_INVALIDCALL ||
        FAILED(device->lpVtbl->UpdateSurface(device, sys, 0, target, 0)) ||
        FAILED(device->lpVtbl->UpdateSurface(device, sys, &part, target, &offset)))
      ExitProcess(30);
  }
  target->lpVtbl->Release(target);
  sys->lpVtbl->Release(sys);
  device->lpVtbl->SetPixelShader(device, ps_tex);
  device->lpVtbl->SetTexture(device, 0, (IDirect3DBaseTexture9*)uploaded);
  static const float tex_tri[9] = {
      0.2f, -0.2f, 0.5f,
      0.9f, -0.2f, 0.5f,
      0.2f, -0.9f, 0.5f,
  };
  device->lpVtbl->DrawPrimitiveUP(device, D3DPT_TRIANGLELIST, 1, tex_tri, 3 * sizeof(float));

  device->lpVtbl->EndScene(device);
  device->lpVtbl->Present(device, 0, 0, 0, 0);

  TestResetClearsState(device, window);

  // Leave a recaptured block and an unfinished recording for process
  // teardown. The buffer is published after the block, so an address-
  // ordered forced release can retire it before either owner unbinds.
  IDirect3DStateBlock9* leaked_block = 0;
  IDirect3DVertexBuffer9* leaked_buffer = 0;
  if (FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_ALL, &leaked_block)) ||
      FAILED(IDirect3DDevice9_CreateVertexBuffer(device, 64, 0, D3DFVF_XYZ,
          D3DPOOL_MANAGED, &leaked_buffer, 0)) ||
      (uintptr_t)leaked_buffer <= (uintptr_t)leaked_block ||
      FAILED(IDirect3DDevice9_SetStreamSource(device, 0, leaked_buffer, 0, 12)) ||
      FAILED(IDirect3DStateBlock9_Capture(leaked_block)) ||
      FAILED(IDirect3DDevice9_BeginStateBlock(device)) ||
      FAILED(IDirect3DDevice9_SetStreamSource(device, 1, leaked_buffer, 0, 12)))
    ExitProcess(115);
  IDirect3DVertexBuffer9_Release(leaked_buffer);

  ExitThread(42);
}

// State blocks keep the stream offset they captured; Capture refreshes the
// buffer, stride and frequency only, as native D3D9 does.
static void TestStreamStateBlocks(IDirect3DDevice9* device) {
  IDirect3DVertexBuffer9 *first = 0, *second = 0, *got = 0;
  IDirect3DStateBlock9* block = 0;
  UINT offset = 0, stride = 0, freq = 0;
  if (FAILED(IDirect3DDevice9_CreateVertexBuffer(device, 64, 0, D3DFVF_XYZ,
          D3DPOOL_MANAGED, &first, 0)) ||
      FAILED(IDirect3DDevice9_CreateVertexBuffer(device, 64, 0, D3DFVF_XYZ,
          D3DPOOL_MANAGED, &second, 0)))
    ExitProcess(114);

  if (FAILED(IDirect3DDevice9_SetStreamSource(device, 0, first, 4, 20)) ||
      FAILED(IDirect3DDevice9_SetStreamSourceFreq(device, 0, 2)) ||
      FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_ALL, &block)) ||
      FAILED(IDirect3DDevice9_SetStreamSource(device, 0, second, 8, 24)) ||
      FAILED(IDirect3DDevice9_SetStreamSourceFreq(device, 0, 3)) ||
      FAILED(IDirect3DStateBlock9_Capture(block)) ||
      FAILED(IDirect3DDevice9_SetStreamSource(device, 0, second, 12, 28)) ||
      FAILED(IDirect3DDevice9_SetStreamSourceFreq(device, 0, 4)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetStreamSource(device, 0, &got, &offset, &stride)) ||
      got != second || offset != 4 || stride != 24 ||
      FAILED(IDirect3DDevice9_GetStreamSourceFreq(device, 0, &freq)) || freq != 3)
    ExitProcess(114);
  if (got) IDirect3DVertexBuffer9_Release(got);
  got = 0;
  IDirect3DStateBlock9_Release(block);

  if (FAILED(IDirect3DDevice9_SetStreamSource(device, 0, first, 4, 20)) ||
      FAILED(IDirect3DDevice9_SetStreamSourceFreq(device, 0, 2)) ||
      FAILED(IDirect3DDevice9_BeginStateBlock(device)) ||
      FAILED(IDirect3DDevice9_SetStreamSource(device, 0, second, 8, 24)) ||
      FAILED(IDirect3DDevice9_SetStreamSourceFreq(device, 0, 3)) ||
      FAILED(IDirect3DDevice9_EndStateBlock(device, &block)) ||
      FAILED(IDirect3DStateBlock9_Capture(block)) ||
      FAILED(IDirect3DDevice9_SetStreamSource(device, 0, second, 12, 28)) ||
      FAILED(IDirect3DDevice9_SetStreamSourceFreq(device, 0, 4)) ||
      FAILED(IDirect3DStateBlock9_Apply(block)) ||
      FAILED(IDirect3DDevice9_GetStreamSource(device, 0, &got, &offset, &stride)) ||
      got != first || offset != 8 || stride != 20 ||
      FAILED(IDirect3DDevice9_GetStreamSourceFreq(device, 0, &freq)) || freq != 2)
    ExitProcess(114);
  if (got) IDirect3DVertexBuffer9_Release(got);
  IDirect3DStateBlock9_Release(block);
  IDirect3DDevice9_SetStreamSource(device, 0, 0, 0, 0);
  IDirect3DDevice9_SetStreamSourceFreq(device, 0, 1);
  IDirect3DVertexBuffer9_Release(first);
  IDirect3DVertexBuffer9_Release(second);
}

// A successful Reset needs every user state block released first. It then
// clears all device state, not just the render states.
static void TestResetClearsState(IDirect3DDevice9* device, HWND window) {
  D3DPRESENT_PARAMETERS pp = {0};
  IDirect3DTexture9* texture = 0;
  IDirect3DBaseTexture9* bound = 0;
  D3DMATRIX transform;
  D3DMATERIAL9 material;
  D3DLIGHT9 light;
  D3DVIEWPORT9 viewport;
  float plane[4] = {1, 2, 3, 4};
  float constants[4] = {5, 6, 7, 8}, values[4] = {0};
  DWORD value = 0, fvf = 0;
  BOOL enabled = FALSE;

  pp.Windowed = TRUE;
  pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
  pp.BackBufferFormat = D3DFMT_X8R8G8B8;
  pp.BackBufferWidth = 64;
  pp.BackBufferHeight = 64;
  pp.BackBufferCount = 1;
  pp.hDeviceWindow = window;
  pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
  memset(&transform, 0, sizeof transform);
  transform.m[0][0] = 5.0f;
  transform.m[1][1] = 6.0f;
  transform.m[2][2] = 7.0f;
  transform.m[3][3] = 8.0f;
  memset(&material, 0, sizeof material);
  material.Diffuse.r = 0.5f;
  memset(&light, 0, sizeof light);
  light.Type = D3DLIGHT_POINT;
  light.Diffuse.g = 0.5f;
  if (FAILED(IDirect3DDevice9_CreateTexture(device, 4, 4, 1, 0,
          D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, 0)) ||
      FAILED(IDirect3DDevice9_SetTexture(device, 0, (IDirect3DBaseTexture9*)texture)) ||
      FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHAREF, 77)) ||
      FAILED(IDirect3DDevice9_SetFVF(device, D3DFVF_XYZ)) ||
      FAILED(IDirect3DDevice9_SetTransform(device, D3DTS_WORLD, &transform)) ||
      FAILED(IDirect3DDevice9_SetMaterial(device, &material)) ||
      FAILED(IDirect3DDevice9_SetLight(device, 0, &light)) ||
      FAILED(IDirect3DDevice9_LightEnable(device, 0, TRUE)) ||
      FAILED(IDirect3DDevice9_SetClipPlane(device, 0, plane)) ||
      FAILED(IDirect3DDevice9_SetVertexShaderConstantF(device, 0, constants, 1)) ||
      FAILED(IDirect3DDevice9_Reset(device, &pp)))
    ExitProcess(113);
  if (FAILED(IDirect3DDevice9_GetTexture(device, 0, &bound)) || bound ||
      FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHAREF, &value)) ||
      value != 0 ||
      FAILED(IDirect3DDevice9_GetFVF(device, &fvf)) || fvf != 0 ||
      FAILED(IDirect3DDevice9_GetTransform(device, D3DTS_WORLD, &transform)) ||
      transform.m[0][0] != 1.0f || transform.m[1][1] != 1.0f ||
      transform.m[2][2] != 1.0f || transform.m[3][3] != 1.0f ||
      FAILED(IDirect3DDevice9_GetMaterial(device, &material)) ||
      material.Diffuse.r != 0.0f ||
      IDirect3DDevice9_GetLight(device, 0, &light) != D3DERR_INVALIDCALL ||
      IDirect3DDevice9_GetLightEnable(device, 0, &enabled) != D3DERR_INVALIDCALL ||
      FAILED(IDirect3DDevice9_GetClipPlane(device, 0, plane)) ||
      plane[0] != 0.0f || plane[1] != 0.0f || plane[2] != 0.0f || plane[3] != 0.0f ||
      FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, 0, values, 1)) ||
      values[0] != 0.0f ||
      FAILED(IDirect3DDevice9_GetViewport(device, &viewport)) ||
      viewport.X != 0 || viewport.Y != 0 || viewport.Width != 64 ||
      viewport.Height != 64)
    ExitProcess(113);
  IDirect3DTexture9_Release(texture);
}

static int CompileVertexShader(const char* source, unsigned int length,
                               IDirect3DDevice9* device, IDirect3DVertexShader9** out) {
  ID3DXBuffer* code = 0;
  HRESULT hr = D3DXCompileShader(source, length, 0, 0, "main", "vs_2_0", 0, &code, 0, 0);
  if (FAILED(hr) || !code) return 1;
  hr = device->lpVtbl->CreateVertexShader(device,
                                          (const DWORD*)code->lpVtbl->GetBufferPointer(code), out);
  code->lpVtbl->Release(code);
  return FAILED(hr) ? 1 : 0;
}

static int CompilePixelShader(const char* source, unsigned int length,
                              IDirect3DDevice9* device, IDirect3DPixelShader9** out) {
  ID3DXBuffer* code = 0;
  HRESULT hr = D3DXCompileShader(source, length, 0, 0, "main", "ps_2_0", 0, &code, 0, 0);
  if (FAILED(hr) || !code) return 1;
  hr = device->lpVtbl->CreatePixelShader(device,
                                         (const DWORD*)code->lpVtbl->GetBufferPointer(code), out);
  code->lpVtbl->Release(code);
  return FAILED(hr) ? 1 : 0;
}
