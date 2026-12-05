// Native D3D9 oracle for the state-block semantics implemented by the HLE.
// Windows only: it creates a real D3D9 device and needs a display/GPU. It is
// opt-in (RECOMP_NATIVE_D3D9_TESTS) because the hosted CI machines are
// headless. Build and run:
//
//   cmake -S . -B out/native-d3d9 -DRECOMP_NATIVE_D3D9_TESTS=ON
//   cmake --build out/native-d3d9 --target native_d3d9_stateblock_oracle
//   ctest --test-dir out/native-d3d9 -R native_d3d9
//
// The checks are the native comparison for the fixture's recording, capture,
// light-inventory and Reset cases.

#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <d3dx9.h>
#include <stdio.h>
#include <string.h>

static IDirect3DDevice9* device;
static HWND window;
static int failures;

static const char* HrName(HRESULT hr) {
  switch (hr) {
    case D3D_OK: return "D3D_OK";
    case S_FALSE: return "S_FALSE";
    case D3DERR_INVALIDCALL: return "D3DERR_INVALIDCALL";
    case D3DERR_NOTAVAILABLE: return "D3DERR_NOTAVAILABLE";
    case D3DERR_DEVICELOST: return "D3DERR_DEVICELOST";
    default: return "other";
  }
}

static void Check(const char* what, int ok) {
  if (!ok) {
    ++failures;
    printf("FAIL %s\n", what);
  }
}

static void CheckHr(const char* what, HRESULT hr, HRESULT want) {
  if (hr != want) {
    ++failures;
    printf("FAIL %s: %s (0x%08lX), want %s\n", what, HrName(hr),
           (unsigned long)hr, HrName(want));
  }
}

static DWORD GetRS(D3DRENDERSTATETYPE state) {
  DWORD value = 0xDEADBEEF;
  device->lpVtbl->GetRenderState(device, state, &value);
  return value;
}

static DWORD GetSS(DWORD sampler, D3DSAMPLERSTATETYPE state) {
  DWORD value = 0xDEADBEEF;
  device->lpVtbl->GetSamplerState(device, sampler, state, &value);
  return value;
}

static DWORD GetTSS(DWORD stage, D3DTEXTURESTAGESTATETYPE state) {
  DWORD value = 0xDEADBEEF;
  device->lpVtbl->GetTextureStageState(device, stage, state, &value);
  return value;
}

static IDirect3DBaseTexture9* GetTexture(DWORD sampler) {
  IDirect3DBaseTexture9* texture = 0;
  device->lpVtbl->GetTexture(device, sampler, &texture);
  return texture;
}

static void ReleaseTexture(DWORD sampler) {
  IDirect3DBaseTexture9* texture = GetTexture(sampler);
  if (texture) texture->lpVtbl->Release(texture);
}

static void TestRecording(IDirect3DTexture9* texture) {
  IDirect3DStateBlock9 *block = 0, *other = 0;
  IDirect3DBaseTexture9* bound = 0;
  DWORD value = 0;

  CheckHr("recording setup",
          device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 11), D3D_OK);
  CheckHr("SetTexture before recording",
          device->lpVtbl->SetTexture(device, 0, (IDirect3DBaseTexture9*)texture),
          D3D_OK);
  CheckHr("BeginStateBlock", device->lpVtbl->BeginStateBlock(device), D3D_OK);
  CheckHr("record equal ALPHAREF",
          device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 11), D3D_OK);
  CheckHr("record equal texture",
          device->lpVtbl->SetTexture(device, 0, (IDirect3DBaseTexture9*)texture),
          D3D_OK);
  Check("recording leaves ALPHAREF live",
        device->lpVtbl->GetRenderState(device, D3DRS_ALPHAREF, &value) == D3D_OK &&
            value == 11);
  Check("recording leaves texture live",
        device->lpVtbl->GetTexture(device, 0, &bound) == D3D_OK &&
            bound == (IDirect3DBaseTexture9*)texture);
  if (bound) bound->lpVtbl->Release(bound);
  bound = 0;
  CheckHr("EndStateBlock", device->lpVtbl->EndStateBlock(device, &block), D3D_OK);
  Check("EndStateBlock leaves ALPHAREF live",
        device->lpVtbl->GetRenderState(device, D3DRS_ALPHAREF, &value) == D3D_OK &&
            value == 11);
  Check("EndStateBlock leaves texture live",
        device->lpVtbl->GetTexture(device, 0, &bound) == D3D_OK &&
            bound == (IDirect3DBaseTexture9*)texture);
  if (bound) bound->lpVtbl->Release(bound);
  bound = 0;

  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 12);
  device->lpVtbl->SetTexture(device, 0, 0);
  CheckHr("apply equal-value block", block->lpVtbl->Apply(block), D3D_OK);
  Check("equal-value ALPHAREF recorded",
        device->lpVtbl->GetRenderState(device, D3DRS_ALPHAREF, &value) == D3D_OK &&
            value == 11);
  Check("equal-value texture recorded",
        device->lpVtbl->GetTexture(device, 0, &bound) == D3D_OK &&
            bound == (IDirect3DBaseTexture9*)texture);
  if (bound) bound->lpVtbl->Release(bound);
  block->lpVtbl->Release(block);

  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 20);
  CheckHr("begin undo recording", device->lpVtbl->BeginStateBlock(device), D3D_OK);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 21);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 20);
  CheckHr("end undo recording", device->lpVtbl->EndStateBlock(device, &block), D3D_OK);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 22);
  CheckHr("apply undo recording", block->lpVtbl->Apply(block), D3D_OK);
  Check("last recorded value wins",
        device->lpVtbl->GetRenderState(device, D3DRS_ALPHAREF, &value) == D3D_OK &&
            value == 20);
  block->lpVtbl->Release(block);

  CheckHr("begin empty recording", device->lpVtbl->BeginStateBlock(device), D3D_OK);
  CheckHr("end empty recording", device->lpVtbl->EndStateBlock(device, &block), D3D_OK);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 23);
  CheckHr("apply empty recording", block->lpVtbl->Apply(block), D3D_OK);
  Check("empty recording changes nothing",
        device->lpVtbl->GetRenderState(device, D3DRS_ALPHAREF, &value) == D3D_OK &&
            value == 23);
  block->lpVtbl->Release(block);

  CheckHr("make block for recording checks",
          device->lpVtbl->CreateStateBlock(device, D3DSBT_ALL, &other), D3D_OK);
  CheckHr("begin recording checks", device->lpVtbl->BeginStateBlock(device), D3D_OK);
  CheckHr("CreateStateBlock while recording",
          device->lpVtbl->CreateStateBlock(device, D3DSBT_ALL, &block),
          D3DERR_INVALIDCALL);
  CheckHr("Clear while recording",
          device->lpVtbl->Clear(device, 0, 0, D3DCLEAR_TARGET, 0, 1.0f, 0),
          D3D_OK);
  CheckHr("Apply while recording", other->lpVtbl->Apply(other), D3DERR_INVALIDCALL);
  CheckHr("Capture while recording", other->lpVtbl->Capture(other), D3DERR_INVALIDCALL);
  CheckHr("end recording checks", device->lpVtbl->EndStateBlock(device, &block), D3D_OK);
  block->lpVtbl->Release(block);
  other->lpVtbl->Release(other);
}

static void TestCapture(IDirect3DTexture9* first, IDirect3DTexture9* second) {
  IDirect3DStateBlock9* block = 0;
  IDirect3DBaseTexture9* bound = 0;
  DWORD value = 0, fvf = 0;

  device->lpVtbl->SetTexture(device, 0, (IDirect3DBaseTexture9*)first);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 0x51);
  device->lpVtbl->SetFVF(device, D3DFVF_XYZ);
  CheckHr("create ALL capture block",
          device->lpVtbl->CreateStateBlock(device, D3DSBT_ALL, &block), D3D_OK);
  device->lpVtbl->SetTexture(device, 0, (IDirect3DBaseTexture9*)second);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 0x52);
  device->lpVtbl->SetFVF(device, D3DFVF_XYZRHW);
  CheckHr("capture ALL", block->lpVtbl->Capture(block), D3D_OK);
  device->lpVtbl->SetTexture(device, 0, 0);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 0x53);
  device->lpVtbl->SetFVF(device, D3DFVF_XYZB1);
  CheckHr("apply ALL capture", block->lpVtbl->Apply(block), D3D_OK);
  Check("ALL capture texture",
        device->lpVtbl->GetTexture(device, 0, &bound) == D3D_OK &&
            bound == (IDirect3DBaseTexture9*)second);
  if (bound) bound->lpVtbl->Release(bound);
  Check("ALL capture pixel state",
        device->lpVtbl->GetRenderState(device, D3DRS_ALPHAREF, &value) == D3D_OK &&
            value == 0x52);
  Check("ALL capture vertex state",
        device->lpVtbl->GetFVF(device, &fvf) == D3D_OK && fvf == D3DFVF_XYZRHW);
  block->lpVtbl->Release(block);

  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 5);
  device->lpVtbl->SetRenderState(device, D3DRS_CULLMODE, D3DCULL_CW);
  device->lpVtbl->SetFVF(device, D3DFVF_XYZ);
  CheckHr("create PIXEL capture block",
          device->lpVtbl->CreateStateBlock(device, D3DSBT_PIXELSTATE, &block), D3D_OK);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 6);
  device->lpVtbl->SetRenderState(device, D3DRS_CULLMODE, D3DCULL_CCW);
  device->lpVtbl->SetFVF(device, D3DFVF_XYZRHW);
  CheckHr("capture PIXEL", block->lpVtbl->Capture(block), D3D_OK);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 7);
  device->lpVtbl->SetRenderState(device, D3DRS_CULLMODE, D3DCULL_NONE);
  device->lpVtbl->SetFVF(device, D3DFVF_XYZB1);
  CheckHr("apply PIXEL capture", block->lpVtbl->Apply(block), D3D_OK);
  Check("PIXEL capture updates pixel state",
        device->lpVtbl->GetRenderState(device, D3DRS_ALPHAREF, &value) == D3D_OK &&
            value == 6);
  Check("PIXEL capture leaves vertex state",
        device->lpVtbl->GetRenderState(device, D3DRS_CULLMODE, &value) == D3D_OK &&
            value == D3DCULL_NONE);
  Check("PIXEL capture leaves FVF",
        device->lpVtbl->GetFVF(device, &fvf) == D3D_OK && fvf == D3DFVF_XYZB1);
  block->lpVtbl->Release(block);

  device->lpVtbl->SetRenderState(device, D3DRS_CULLMODE, D3DCULL_CW);
  device->lpVtbl->SetFVF(device, D3DFVF_XYZ);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 9);
  CheckHr("create VERTEX capture block",
          device->lpVtbl->CreateStateBlock(device, D3DSBT_VERTEXSTATE, &block), D3D_OK);
  device->lpVtbl->SetRenderState(device, D3DRS_CULLMODE, D3DCULL_CCW);
  device->lpVtbl->SetFVF(device, D3DFVF_XYZRHW);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 10);
  CheckHr("capture VERTEX", block->lpVtbl->Capture(block), D3D_OK);
  device->lpVtbl->SetRenderState(device, D3DRS_CULLMODE, D3DCULL_NONE);
  device->lpVtbl->SetFVF(device, D3DFVF_XYZB1);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 11);
  CheckHr("apply VERTEX capture", block->lpVtbl->Apply(block), D3D_OK);
  Check("VERTEX capture updates vertex state",
        device->lpVtbl->GetRenderState(device, D3DRS_CULLMODE, &value) == D3D_OK &&
            value == D3DCULL_CCW);
  Check("VERTEX capture updates FVF",
        device->lpVtbl->GetFVF(device, &fvf) == D3D_OK && fvf == D3DFVF_XYZRHW);
  Check("VERTEX capture leaves pixel state",
        device->lpVtbl->GetRenderState(device, D3DRS_ALPHAREF, &value) == D3D_OK &&
            value == 11);
  block->lpVtbl->Release(block);
}

static void TestLights(void) {
  D3DLIGHT9 light, actual;
  IDirect3DStateBlock9* block = 0;
  BOOL enabled = FALSE;

  memset(&light, 0, sizeof light);
  light.Type = D3DLIGHT_POINT;
  light.Diffuse.r = 0.25f;
  CheckHr("set light 0", device->lpVtbl->SetLight(device, 0, &light), D3D_OK);
  CheckHr("enable light 0", device->lpVtbl->LightEnable(device, 0, TRUE), D3D_OK);
  CheckHr("create light block",
          device->lpVtbl->CreateStateBlock(device, D3DSBT_VERTEXSTATE, &block), D3D_OK);
  light.Type = D3DLIGHT_SPOT;
  light.Diffuse.b = 0.75f;
  CheckHr("set new light 2", device->lpVtbl->SetLight(device, 2, &light), D3D_OK);
  CheckHr("enable new light 2", device->lpVtbl->LightEnable(device, 2, TRUE), D3D_OK);
  light.Type = D3DLIGHT_POINT;
  light.Diffuse.r = 0.35f;
  CheckHr("change light 0", device->lpVtbl->SetLight(device, 0, &light), D3D_OK);
  CheckHr("disable light 0", device->lpVtbl->LightEnable(device, 0, FALSE), D3D_OK);
  CheckHr("capture lights", block->lpVtbl->Capture(block), D3D_OK);
  light.Type = D3DLIGHT_DIRECTIONAL;
  light.Diffuse.r = 0.9f;
  device->lpVtbl->SetLight(device, 0, &light);
  device->lpVtbl->SetLight(device, 2, &light);
  device->lpVtbl->LightEnable(device, 0, TRUE);
  device->lpVtbl->LightEnable(device, 2, FALSE);
  CheckHr("apply lights", block->lpVtbl->Apply(block), D3D_OK);
  Check("captured light 0 value",
        device->lpVtbl->GetLight(device, 0, &actual) == D3D_OK &&
            actual.Type == D3DLIGHT_POINT && actual.Diffuse.r == 0.35f);
  Check("captured light 0 enable",
        device->lpVtbl->GetLightEnable(device, 0, &enabled) == D3D_OK && !enabled);
  Check("light created after block is untouched",
        device->lpVtbl->GetLight(device, 2, &actual) == D3D_OK &&
            actual.Type == D3DLIGHT_DIRECTIONAL && actual.Diffuse.r == 0.9f);
  Check("light enable created after block is untouched",
        device->lpVtbl->GetLightEnable(device, 2, &enabled) == D3D_OK && !enabled);
  block->lpVtbl->Release(block);

  CheckHr("create block before light 7",
          device->lpVtbl->CreateStateBlock(device, D3DSBT_VERTEXSTATE, &block), D3D_OK);
  light.Type = D3DLIGHT_POINT;
  light.Diffuse.r = 0.6f;
  device->lpVtbl->SetLight(device, 7, &light);
  device->lpVtbl->LightEnable(device, 7, TRUE);
  CheckHr("capture should not add light 7", block->lpVtbl->Capture(block), D3D_OK);
  light.Diffuse.r = 0.7f;
  device->lpVtbl->SetLight(device, 7, &light);
  device->lpVtbl->LightEnable(device, 7, FALSE);
  CheckHr("apply should not add light 7", block->lpVtbl->Apply(block), D3D_OK);
  Check("light 7 value untouched",
        device->lpVtbl->GetLight(device, 7, &actual) == D3D_OK &&
            actual.Diffuse.r == 0.7f);
  Check("light 7 enable untouched",
        device->lpVtbl->GetLightEnable(device, 7, &enabled) == D3D_OK && !enabled);
  block->lpVtbl->Release(block);
  device->lpVtbl->LightEnable(device, 0, FALSE);
  device->lpVtbl->LightEnable(device, 2, FALSE);
  device->lpVtbl->LightEnable(device, 7, FALSE);
}

static void TestStream(IDirect3DVertexBuffer9* first, IDirect3DVertexBuffer9* second) {
  IDirect3DStateBlock9* block = 0;
  IDirect3DVertexBuffer9* got = 0;
  UINT offset = 0, stride = 0, freq = 0;

  device->lpVtbl->SetStreamSource(device, 0, first, 4, 20);
  device->lpVtbl->SetStreamSourceFreq(device, 0, 2);
  CheckHr("create stream block",
          device->lpVtbl->CreateStateBlock(device, D3DSBT_VERTEXSTATE, &block), D3D_OK);
  device->lpVtbl->SetStreamSource(device, 0, second, 8, 24);
  device->lpVtbl->SetStreamSourceFreq(device, 0, 3);
  CheckHr("apply stream block", block->lpVtbl->Apply(block), D3D_OK);
  device->lpVtbl->GetStreamSource(device, 0, &got, &offset, &stride);
  device->lpVtbl->GetStreamSourceFreq(device, 0, &freq);
  Check("VERTEX block restores stream frequency only", freq == 2);
  Check("VERTEX block leaves the stream buffer", got == second);
  Check("VERTEX block leaves stream offset/stride", offset == 8 && stride == 24);
  if (got) got->lpVtbl->Release(got);
  block->lpVtbl->Release(block);
}

static int MakeObjects(IDirect3DTexture9** first, IDirect3DTexture9** second,
                       IDirect3DVertexBuffer9** vb0, IDirect3DVertexBuffer9** vb1,
                       IDirect3DVertexShader9** vs, IDirect3DPixelShader9** ps) {
  static const char kVs[] = "vs_2_0\ndcl_position v0\nmov oPos, v0\n";
  static const char kPs[] = "ps_2_0\nmov oC0, c0\n";
  ID3DXBuffer* code = 0;
  ID3DXBuffer* errors = 0;
  if (FAILED(device->lpVtbl->CreateTexture(device, 4, 4, 1, 0, D3DFMT_A8R8G8B8,
                                           D3DPOOL_MANAGED, first, 0)) ||
      FAILED(device->lpVtbl->CreateTexture(device, 4, 4, 1, 0, D3DFMT_A8R8G8B8,
                                           D3DPOOL_MANAGED, second, 0)) ||
      FAILED(device->lpVtbl->CreateVertexBuffer(device, 64, 0, D3DFVF_XYZ,
                                                D3DPOOL_MANAGED, vb0, 0)) ||
      FAILED(device->lpVtbl->CreateVertexBuffer(device, 64, 0, D3DFVF_XYZ,
                                                D3DPOOL_MANAGED, vb1, 0)))
    return 0;
  if (FAILED(D3DXAssembleShader(kVs, (UINT)strlen(kVs), 0, 0, 0, &code, &errors)))
    return 0;
  HRESULT hr = device->lpVtbl->CreateVertexShader(
      device, (const DWORD*)code->lpVtbl->GetBufferPointer(code), vs);
  code->lpVtbl->Release(code);
  if (FAILED(hr)) return 0;
  code = 0;
  if (FAILED(D3DXAssembleShader(kPs, (UINT)strlen(kPs), 0, 0, 0, &code, &errors)))
    return 0;
  hr = device->lpVtbl->CreatePixelShader(
      device, (const DWORD*)code->lpVtbl->GetBufferPointer(code), ps);
  code->lpVtbl->Release(code);
  return SUCCEEDED(hr);
}

static void TestShaderSampler(IDirect3DTexture9* texture,
                              IDirect3DVertexShader9* vs, IDirect3DPixelShader9* ps) {
  IDirect3DStateBlock9* block = 0;
  IDirect3DPixelShader9* got_ps = 0;
  IDirect3DVertexShader9* got_vs = 0;
  IDirect3DBaseTexture9* bound = 0;
  float constants[4] = {1, 2, 3, 4}, value[4] = {0};
  DWORD state = 0, fvf = 0;

  constants[0] = 1;
  device->lpVtbl->SetPixelShader(device, ps);
  device->lpVtbl->SetSamplerState(device, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
  device->lpVtbl->SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_ADD);
  device->lpVtbl->SetPixelShaderConstantF(device, 2, constants, 1);
  device->lpVtbl->SetTexture(device, 0, (IDirect3DBaseTexture9*)texture);
  CheckHr("create shader PIXEL block",
          device->lpVtbl->CreateStateBlock(device, D3DSBT_PIXELSTATE, &block), D3D_OK);
  device->lpVtbl->SetPixelShader(device, 0);
  device->lpVtbl->SetSamplerState(device, 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
  device->lpVtbl->SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_MODULATE);
  constants[0] = 9;
  device->lpVtbl->SetPixelShaderConstantF(device, 2, constants, 1);
  device->lpVtbl->SetTexture(device, 0, 0);
  CheckHr("apply shader PIXEL block", block->lpVtbl->Apply(block), D3D_OK);
  Check("PIXEL block restores pixel shader",
        device->lpVtbl->GetPixelShader(device, &got_ps) == D3D_OK && got_ps == ps);
  if (got_ps) got_ps->lpVtbl->Release(got_ps);
  Check("PIXEL block restores sampler state",
        device->lpVtbl->GetSamplerState(device, 0, D3DSAMP_MINFILTER, &state) == D3D_OK &&
            state == D3DTEXF_POINT);
  Check("PIXEL block restores texture stage state",
        device->lpVtbl->GetTextureStageState(device, 0, D3DTSS_COLOROP, &state) == D3D_OK &&
            state == D3DTOP_ADD);
  Check("PIXEL block restores pixel constants",
        device->lpVtbl->GetPixelShaderConstantF(device, 2, value, 1) == D3D_OK &&
            value[0] == 1.0f);
  Check("PIXEL block does not capture texture bindings",
        device->lpVtbl->GetTexture(device, 0, &bound) == D3D_OK && !bound);
  if (bound) bound->lpVtbl->Release(bound);
  block->lpVtbl->Release(block);

  constants[0] = 1;
  device->lpVtbl->SetVertexShader(device, vs);
  device->lpVtbl->SetFVF(device, D3DFVF_XYZ);
  device->lpVtbl->SetVertexShaderConstantF(device, 2, constants, 1);
  CheckHr("create shader VERTEX block",
          device->lpVtbl->CreateStateBlock(device, D3DSBT_VERTEXSTATE, &block), D3D_OK);
  device->lpVtbl->SetVertexShader(device, 0);
  device->lpVtbl->SetFVF(device, D3DFVF_XYZRHW);
  constants[0] = 9;
  device->lpVtbl->SetVertexShaderConstantF(device, 2, constants, 1);
  CheckHr("apply shader VERTEX block", block->lpVtbl->Apply(block), D3D_OK);
  Check("VERTEX block restores vertex shader",
        device->lpVtbl->GetVertexShader(device, &got_vs) == D3D_OK && got_vs == vs);
  if (got_vs) got_vs->lpVtbl->Release(got_vs);
  Check("VERTEX block restores FVF",
        device->lpVtbl->GetFVF(device, &fvf) == D3D_OK && fvf == D3DFVF_XYZ);
  Check("VERTEX block restores vertex constants",
        device->lpVtbl->GetVertexShaderConstantF(device, 2, value, 1) == D3D_OK &&
            value[0] == 1.0f);
  block->lpVtbl->Release(block);

  constants[0] = 1;
  CheckHr("empty float constant write at register limit",
          device->lpVtbl->SetVertexShaderConstantF(device, 256, 0, 0), D3D_OK);
  CheckHr("empty float constant read at register limit",
          device->lpVtbl->GetVertexShaderConstantF(device, 256, 0, 0), D3D_OK);
  CheckHr("begin shader recording", device->lpVtbl->BeginStateBlock(device), D3D_OK);
  CheckHr("record empty float constant write at register limit",
          device->lpVtbl->SetVertexShaderConstantF(device, 256, 0, 0), D3D_OK);
  device->lpVtbl->SetPixelShader(device, ps);
  device->lpVtbl->SetVertexShader(device, vs);
  device->lpVtbl->SetSamplerState(device, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
  device->lpVtbl->SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_ADD);
  device->lpVtbl->SetPixelShaderConstantF(device, 2, constants, 1);
  device->lpVtbl->SetTexture(device, 0, (IDirect3DBaseTexture9*)texture);
  CheckHr("end shader recording", device->lpVtbl->EndStateBlock(device, &block), D3D_OK);
  device->lpVtbl->SetPixelShader(device, 0);
  device->lpVtbl->SetVertexShader(device, 0);
  device->lpVtbl->SetSamplerState(device, 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
  device->lpVtbl->SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_MODULATE);
  constants[0] = 9;
  device->lpVtbl->SetPixelShaderConstantF(device, 2, constants, 1);
  device->lpVtbl->SetTexture(device, 0, 0);
  CheckHr("apply shader recording", block->lpVtbl->Apply(block), D3D_OK);
  Check("recorded block restores pixel shader",
        device->lpVtbl->GetPixelShader(device, &got_ps) == D3D_OK && got_ps == ps);
  if (got_ps) got_ps->lpVtbl->Release(got_ps);
  Check("recorded block restores vertex shader",
        device->lpVtbl->GetVertexShader(device, &got_vs) == D3D_OK && got_vs == vs);
  if (got_vs) got_vs->lpVtbl->Release(got_vs);
  Check("recorded block restores sampler state",
        device->lpVtbl->GetSamplerState(device, 0, D3DSAMP_MINFILTER, &state) == D3D_OK &&
            state == D3DTEXF_POINT);
  Check("recorded block restores texture stage state",
        device->lpVtbl->GetTextureStageState(device, 0, D3DTSS_COLOROP, &state) == D3D_OK &&
            state == D3DTOP_ADD);
  Check("recorded block restores pixel constants",
        device->lpVtbl->GetPixelShaderConstantF(device, 2, value, 1) == D3D_OK &&
            value[0] == 1.0f);
  Check("recorded block restores texture",
        device->lpVtbl->GetTexture(device, 0, &bound) == D3D_OK &&
            bound == (IDirect3DBaseTexture9*)texture);
  if (bound) bound->lpVtbl->Release(bound);
  block->lpVtbl->Release(block);
  device->lpVtbl->SetTexture(device, 0, 0);
  device->lpVtbl->SetPixelShader(device, 0);
  device->lpVtbl->SetVertexShader(device, 0);
  device->lpVtbl->SetFVF(device, 0);
}

static void TestRecordedCapture(void) {
  IDirect3DStateBlock9* block = 0;
  DWORD value = 0;

  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 0x30);
  device->lpVtbl->SetRenderState(device, D3DRS_CULLMODE, D3DCULL_CW);
  device->lpVtbl->SetRenderState(device, D3DRS_AMBIENT, 0x1111);
  CheckHr("begin recorded capture", device->lpVtbl->BeginStateBlock(device), D3D_OK);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 0x31);
  CheckHr("end recorded capture", device->lpVtbl->EndStateBlock(device, &block), D3D_OK);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 0x40);
  device->lpVtbl->SetRenderState(device, D3DRS_CULLMODE, D3DCULL_CCW);
  device->lpVtbl->SetRenderState(device, D3DRS_AMBIENT, 0x2222);
  CheckHr("capture recorded block", block->lpVtbl->Capture(block), D3D_OK);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 0x41);
  device->lpVtbl->SetRenderState(device, D3DRS_CULLMODE, D3DCULL_NONE);
  device->lpVtbl->SetRenderState(device, D3DRS_AMBIENT, 0x3333);
  CheckHr("apply captured recording", block->lpVtbl->Apply(block), D3D_OK);
  Check("recorded Capture refreshes its state",
        device->lpVtbl->GetRenderState(device, D3DRS_ALPHAREF, &value) == D3D_OK &&
            value == 0x40);
  Check("recorded Capture keeps its mask (cull)",
        device->lpVtbl->GetRenderState(device, D3DRS_CULLMODE, &value) == D3D_OK &&
            value == D3DCULL_NONE);
  Check("recorded Capture keeps its mask (ambient)",
        device->lpVtbl->GetRenderState(device, D3DRS_AMBIENT, &value) == D3D_OK &&
            value == 0x3333);
  block->lpVtbl->Release(block);
}

static void TestRecordedLightFields(void) {
  IDirect3DStateBlock9* block = 0;
  D3DLIGHT9 light, actual;
  BOOL enabled = FALSE;

  memset(&light, 0, sizeof light);
  light.Type = D3DLIGHT_POINT;
  light.Diffuse.r = 0.4f;
  device->lpVtbl->SetLight(device, 3, &light);
  device->lpVtbl->LightEnable(device, 3, TRUE);
  CheckHr("begin light recording", device->lpVtbl->BeginStateBlock(device), D3D_OK);
  light.Diffuse.r = 0.5f;
  device->lpVtbl->SetLight(device, 3, &light);
  CheckHr("end light recording", device->lpVtbl->EndStateBlock(device, &block), D3D_OK);
  light.Type = D3DLIGHT_DIRECTIONAL;
  light.Diffuse.r = 0.9f;
  device->lpVtbl->SetLight(device, 3, &light);
  CheckHr("apply light-value recording", block->lpVtbl->Apply(block), D3D_OK);
  Check("SetLight recording restores its value",
        device->lpVtbl->GetLight(device, 3, &actual) == D3D_OK &&
            actual.Type == D3DLIGHT_POINT && actual.Diffuse.r == 0.5f);
  Check("SetLight recording leaves LightEnable alone",
        device->lpVtbl->GetLightEnable(device, 3, &enabled) == D3D_OK && enabled);
  block->lpVtbl->Release(block);

  CheckHr("begin enable recording", device->lpVtbl->BeginStateBlock(device), D3D_OK);
  device->lpVtbl->LightEnable(device, 3, FALSE);
  CheckHr("end enable recording", device->lpVtbl->EndStateBlock(device, &block), D3D_OK);
  light.Type = D3DLIGHT_POINT;
  light.Diffuse.r = 0.9f;
  device->lpVtbl->SetLight(device, 3, &light);
  device->lpVtbl->LightEnable(device, 3, TRUE);
  CheckHr("apply enable recording", block->lpVtbl->Apply(block), D3D_OK);
  Check("LightEnable recording restores enable",
        device->lpVtbl->GetLightEnable(device, 3, &enabled) == D3D_OK && !enabled);
  Check("LightEnable recording leaves the light value alone",
        device->lpVtbl->GetLight(device, 3, &actual) == D3D_OK &&
            actual.Type == D3DLIGHT_POINT && actual.Diffuse.r == 0.9f);
  block->lpVtbl->Release(block);
  device->lpVtbl->LightEnable(device, 3, FALSE);
}

static void TestStreamCapture(IDirect3DVertexBuffer9* first,
                              IDirect3DVertexBuffer9* second) {
  IDirect3DStateBlock9* block = 0;
  IDirect3DVertexBuffer9* got = 0;
  UINT offset = 0, stride = 0, freq = 0;

  device->lpVtbl->SetStreamSource(device, 0, first, 4, 20);
  device->lpVtbl->SetStreamSourceFreq(device, 0, 2);
  CheckHr("create stream capture block",
          device->lpVtbl->CreateStateBlock(device, D3DSBT_ALL, &block), D3D_OK);
  device->lpVtbl->SetStreamSource(device, 0, second, 8, 24);
  device->lpVtbl->SetStreamSourceFreq(device, 0, 3);
  CheckHr("capture stream block", block->lpVtbl->Capture(block), D3D_OK);
  device->lpVtbl->SetStreamSource(device, 0, second, 12, 28);
  device->lpVtbl->SetStreamSourceFreq(device, 0, 4);
  CheckHr("apply stream capture", block->lpVtbl->Apply(block), D3D_OK);
  device->lpVtbl->GetStreamSource(device, 0, &got, &offset, &stride);
  device->lpVtbl->GetStreamSourceFreq(device, 0, &freq);
  Check("ALL Capture updates the stream buffer", got == second);
  Check("ALL Capture leaves the stream offset", offset == 4);
  Check("ALL Capture updates the stream stride", stride == 24);
  Check("ALL Capture updates the stream frequency", freq == 3);
  if (got) got->lpVtbl->Release(got);
  block->lpVtbl->Release(block);

  // A recorded block starts with no stream. Capture refreshes the buffer,
  // stride and frequency from the device but keeps the recorded offset.
  device->lpVtbl->SetStreamSource(device, 0, first, 4, 20);
  device->lpVtbl->SetStreamSourceFreq(device, 0, 2);
  CheckHr("begin stream recording", device->lpVtbl->BeginStateBlock(device), D3D_OK);
  device->lpVtbl->SetStreamSource(device, 0, second, 8, 24);
  device->lpVtbl->SetStreamSourceFreq(device, 0, 3);
  CheckHr("end stream recording", device->lpVtbl->EndStateBlock(device, &block), D3D_OK);
  CheckHr("capture recorded stream", block->lpVtbl->Capture(block), D3D_OK);
  device->lpVtbl->SetStreamSource(device, 0, second, 12, 28);
  device->lpVtbl->SetStreamSourceFreq(device, 0, 4);
  CheckHr("apply recorded stream", block->lpVtbl->Apply(block), D3D_OK);
  device->lpVtbl->GetStreamSource(device, 0, &got, &offset, &stride);
  device->lpVtbl->GetStreamSourceFreq(device, 0, &freq);
  Check("recorded Capture updates the stream buffer", got == first);
  Check("recorded Capture keeps the recorded offset", offset == 8);
  Check("recorded Capture updates the stream stride", stride == 20);
  Check("recorded Capture updates the stream frequency", freq == 2);
  if (got) got->lpVtbl->Release(got);
  block->lpVtbl->Release(block);
}

static void TestReset(void) {
  IDirect3DStateBlock9* block = 0;
  D3DPRESENT_PARAMETERS pp = {0};
  DWORD value = 0;

  CheckHr("create block before Reset",
          device->lpVtbl->CreateStateBlock(device, D3DSBT_ALL, &block), D3D_OK);
  CheckHr("Reset with a live block", device->lpVtbl->Reset(device, &pp),
          D3DERR_INVALIDCALL);
  block->lpVtbl->Release(block);

  pp.Windowed = TRUE;
  pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
  pp.BackBufferFormat = D3DFMT_X8R8G8B8;
  pp.BackBufferWidth = 64;
  pp.BackBufferHeight = 64;
  pp.BackBufferCount = 1;
  pp.hDeviceWindow = window;
  pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
  // A failed Reset leaves the device in its not-reset state; Reset with the
  // block released recovers it.
  CheckHr("Reset after releasing the block", device->lpVtbl->Reset(device, &pp), D3D_OK);
  device->lpVtbl->SetRenderState(device, D3DRS_ALPHAREF, 77);
  CheckHr("Reset without state blocks", device->lpVtbl->Reset(device, &pp), D3D_OK);
  Check("Reset clears render state",
        device->lpVtbl->GetRenderState(device, D3DRS_ALPHAREF, &value) == D3D_OK &&
            value == 0);
}

int main(void) {
  WNDCLASSA wc = {0};
  wc.lpfnWndProc = DefWindowProcA;
  wc.hInstance = GetModuleHandleA(0);
  wc.lpszClassName = "native_d3d9_stateblock_oracle";
  RegisterClassA(&wc);
  window = CreateWindowExA(0, wc.lpszClassName, "D3D9 state-block oracle",
                           WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, 0, 0,
                           wc.hInstance, 0);
  IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
  if (!d3d) {
    printf("Direct3DCreate9 failed\n");
    return 2;
  }
  D3DPRESENT_PARAMETERS pp = {0};
  pp.Windowed = TRUE;
  pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
  pp.BackBufferFormat = D3DFMT_X8R8G8B8;
  pp.BackBufferWidth = 64;
  pp.BackBufferHeight = 64;
  pp.BackBufferCount = 1;
  pp.hDeviceWindow = window;
  pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
  HRESULT hr = d3d->lpVtbl->CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL,
                                         window, D3DCREATE_SOFTWARE_VERTEXPROCESSING,
                                         &pp, &device);
  printf("CreateDevice: %s\n", HrName(hr));
  if (FAILED(hr)) return 3;

  IDirect3DTexture9 *first = 0, *second = 0;
  IDirect3DVertexBuffer9 *vb0 = 0, *vb1 = 0;
  IDirect3DVertexShader9* vs = 0;
  IDirect3DPixelShader9* ps = 0;
  if (!MakeObjects(&first, &second, &vb0, &vb1, &vs, &ps)) {
    printf("object creation failed\n");
    return 4;
  }
  TestRecording(first);
  TestRecordedCapture();
  TestCapture(first, second);
  TestLights();
  TestRecordedLightFields();
  TestStream(vb0, vb1);
  TestStreamCapture(vb0, vb1);
  TestShaderSampler(first, vs, ps);
  TestReset();

  if (first) first->lpVtbl->Release(first);
  if (second) second->lpVtbl->Release(second);
  if (vb0) vb0->lpVtbl->Release(vb0);
  if (vb1) vb1->lpVtbl->Release(vb1);
  if (vs) vs->lpVtbl->Release(vs);
  if (ps) ps->lpVtbl->Release(ps);
  device->lpVtbl->Release(device);
  d3d->lpVtbl->Release(d3d);
  DestroyWindow(window);
  printf("native d3d9 state-block oracle: %s\n", failures ? "FAILED" : "passed");
  return failures ? 1 : 0;
}
