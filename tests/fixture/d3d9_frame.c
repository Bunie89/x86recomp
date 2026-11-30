// 32-bit guest fixture: a Direct3D 9 device, a fixed-function textured-less
// quad and one Present, through the d3d9 HLE and the host's gfx device.
// The launcher checks the BMP that <ID>_SHOT_EVERY makes PresentFrame save.
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>

typedef struct {
  float x, y, z, w;
  DWORD color;
} Vertex;

void entry(void) {
  HWND window = CreateWindowExA(0, "static", "d3d9 frame", WS_POPUP, 0, 0, 64, 64,
                                0, 0, 0, 0);
  if (!window) ExitProcess(1);

  IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
  if (!d3d) ExitProcess(2);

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
  device->lpVtbl->SetFVF(device, D3DFVF_XYZRHW | D3DFVF_DIFFUSE);

  device->lpVtbl->BeginScene(device);
  device->lpVtbl->Clear(device, 0, 0, D3DCLEAR_TARGET, 0xFF203040, 1.0f, 0);
  // The quad covers (8, 8)-(56, 56); pixel (32, 32) is white, (2, 2) keeps
  // the clear colour.
  static const Vertex quad[6] = {
      {8.0f, 8.0f, 0.5f, 1.0f, 0xFFFFFFFFu},
      {56.0f, 8.0f, 0.5f, 1.0f, 0xFFFFFFFFu},
      {8.0f, 56.0f, 0.5f, 1.0f, 0xFFFFFFFFu},
      {56.0f, 8.0f, 0.5f, 1.0f, 0xFFFFFFFFu},
      {56.0f, 56.0f, 0.5f, 1.0f, 0xFFFFFFFFu},
      {8.0f, 56.0f, 0.5f, 1.0f, 0xFFFFFFFFu},
  };
  device->lpVtbl->DrawPrimitiveUP(device, D3DPT_TRIANGLELIST, 2, quad, sizeof(Vertex));
  device->lpVtbl->EndScene(device);
  device->lpVtbl->Present(device, 0, 0, 0, 0);

  ExitThread(42);
}
