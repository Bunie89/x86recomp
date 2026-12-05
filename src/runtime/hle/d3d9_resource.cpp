// d3d9 resources: IDirect3DSurface9, IDirect3DTexture9,
// IDirect3DCubeTexture9, vertex and index buffers, vertex declarations,
// shaders and queries, and the device methods that create and bind them.
//
// Texture levels keep a lock shadow in guest memory (allocated on first
// lock) and upload the locked rectangle on unlock. Vertex and index data
// live in guest memory; draws read them from there. Surfaces of a texture
// share its reference count, as in D3D9: AddRef/Release on them go to the
// texture. The device holds a reference to everything bound to it.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>
#include <cstdio>
#include <cstring>

#include "runtime/guest_alloc.h"
#include "runtime/hle/d3d9_impl.h"
#include "runtime/hle/hle.h"
#include "runtime/hle/kernel32_state.h"
#include "runtime/hle/shared_heap.h"
#include "runtime/log.h"
#include "runtime/platform.h"

namespace recomp::d3d9 {

// ---- vertex and index buffers the GPU reads in place
//
// One heap of guest memory for the process (<ID>_GPU_HEAP_MB; default
// SharedHeap::kDefault32, kDefault64 for a 64-bit guest; 0 turns it off),
// committed whole and mapped into each graphics device that can read
// memory in place. The GPU reads a buffer while the game may already be
// filling it for a later frame, so a Lock that would write memory a frame
// not yet finished may still read (no NOOVERWRITE) gives the buffer a new
// block, as D3D9 drivers rename DISCARDed buffers (the old contents copied
// over without DISCARD); old blocks, and those of buffers released, are
// freed once the GPU has finished their last frame (shared_heap.h). When
// the heap is full, new buffers and texture levels go to the process heap,
// and the device copies what it draws from them.

namespace {

// Never destroyed: a device the guest leaks goes at exit, after the
// statics, and still gives its blocks back.
SharedHeap& Shared() {
  static SharedHeap& s = *new SharedHeap;
  return s;
}

// The heap knows a device by its D3D9 Device: unlike its gfx::Device,
// destroyed before Forget runs, no other device can have that address
// until Forget is over (SharedHeapUser).

// A block of the shared heap device `d` (with a gfx) will read, or 0 if
// it is full.
gaddr SharedAlloc(const Device* d, uint32_t size, bool zero) {
  SharedHeap& s = Shared();
  const gaddr p = s.Alloc(d, d->gfx->CompletedSerial(), size, zero);
  if (!p && s) {
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true))
      WarnF("d3d9: the shared buffer heap (%llu MB) is full\n",
            (unsigned long long)(s.size() >> 20));
  }
  return p;
}

// Gives back a block device `d` read last in its frame `serial` (`d`
// null or without a gfx any more: nobody reads it).
void Retire(const Device* d, gaddr mem, uint64_t serial) {
  if (d && d->gfx)
    Shared().Retire(d, d->gfx->CompletedSerial(), mem, serial);
  else
    Shared().Retire(nullptr, 0, mem, serial);
}

// A new block for writes to shared block `mem`, which device `d` reads until
// its frame `serial` is over: in the shared heap, or the process heap when
// that is full (SharedHeap::Rename). With neither, 0, said once: the
// caller writes the old block and frames in flight may draw what it
// writes. Waiting for the GPU instead cannot be done here: `serial` may be
// the frame being recorded, which the device submits only at Present.
SharedHeap::Renamed RenameShared(const Device* d, gaddr mem, uint32_t size, uint64_t serial,
                                 bool keep) {
  const SharedHeap::Renamed n =
      Shared().Rename(d, d->gfx->CompletedSerial(), mem, size, serial, keep, ProcessHeap());
  if (!n.mem) {
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true))
      WarnF("d3d9: no memory for a new copy of a %u byte block the GPU still reads: written in "
            "place\n", size);
  }
  return n;
}

// Guest memory the resources hold, for MemoryReport: bytes and blocks of
// texture levels by pool (D3DPOOL) and of vertex and index buffers, each
// in the shared heap ([1]) or the process heap ([0]).
struct MemCounts {
  std::atomic<int64_t> level_bytes[4][2] = {}, levels[4] = {};
  std::atomic<int64_t> buffer_bytes[2] = {}, buffers{0};
  std::atomic<int64_t> surface_bytes{0};
};
MemCounts g_mem;

void CountLevel(uint32_t pool, bool shared, int64_t bytes) {
  g_mem.level_bytes[pool & 3][shared] += bytes;
  g_mem.levels[pool & 3] += bytes < 0 ? -1 : 1;
}

void CountBuffer(bool shared, int64_t bytes) {
  g_mem.buffer_bytes[shared] += bytes;
  g_mem.buffers += bytes < 0 ? -1 : 1;
}

}  // namespace

void MemoryReport() {
  static const double every_s = [] {
    const char* e = Env("MEM_REPORT");
    return e ? std::atof(e) : 0.0;
  }();
  if (every_s <= 0) return;
  static uint64_t next = 0;
  const uint64_t now = platform::MonotonicNs();
  if (now < next) return;
  next = now + uint64_t(every_s * 1e9);
  auto mb = [](int64_t b) { return double(b) / (1 << 20); };
  const SharedHeap::Stats sh = Shared().GetStats();
  static const char* const kPool[4] = {"DEFAULT", "MANAGED", "SYSTEMMEM", "SCRATCH"};
  std::string levels;
  int64_t level_total = 0;
  for (int p = 0; p < 4; p++) {
    const int64_t sh = g_mem.level_bytes[p][1], pr = g_mem.level_bytes[p][0];
    level_total += sh + pr;
    if (!g_mem.levels[p]) continue;
    char b[128];
    std::snprintf(b, sizeof b, " %s %.1f + %.1f (%lld levels)", kPool[p], mb(sh), mb(pr),
                  (long long)g_mem.levels[p].load());
    levels += b;
  }
  WarnF("mem: %s\n", GuestMemoryText().c_str());
  WarnF("mem: d3d9 in the guest, MB: texture levels %.1f (shared heap + process heap:%s); "
        "vertex and index buffers %.1f + %.1f (%lld); offscreen surfaces %.1f; shared heap %.1f of "
        "%.0f used (%.1f at most so far; largest free block %.1f; %.1f in %llu blocks waiting for the "
        "GPU)\n",
        mb(level_total), levels.empty() ? " none" : levels.c_str(), mb(g_mem.buffer_bytes[1]),
        mb(g_mem.buffer_bytes[0]), (long long)g_mem.buffers.load(), mb(g_mem.surface_bytes),
        mb(int64_t(sh.used)), mb(int64_t(Shared().size())), mb(int64_t(sh.peak)),
        mb(int64_t(sh.largest_free)),
        mb(int64_t(sh.waiting_bytes)), (unsigned long long)sh.waiting);
}


namespace {

using namespace guest;

constexpr GUID kIID_IUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIID_IDirect3DResource9 = {0x05EEC05D, 0x8F7D, 0x4362, {0xB9, 0x99, 0xD1, 0xBA, 0xF3, 0x57, 0xC7, 0x04}};
constexpr GUID kIID_IDirect3DSurface9 = {0x0CFBAF3A, 0x9FF6, 0x429A, {0x99, 0xB3, 0xA2, 0x79, 0x6A, 0xF8, 0xB8, 0x9B}};
constexpr GUID kIID_IDirect3DBaseTexture9 = {0x580CA87E, 0x1D3C, 0x4D54, {0x99, 0x1D, 0xB7, 0xD3, 0xE3, 0xC2, 0x98, 0xCE}};
constexpr GUID kIID_IDirect3DTexture9 = {0x85C31227, 0x3DE5, 0x4F00, {0x9B, 0x3A, 0xF1, 0x1A, 0xC3, 0x8C, 0x18, 0xB5}};
constexpr GUID kIID_IDirect3DCubeTexture9 = {0xFFF32F81, 0xD953, 0x473A, {0x92, 0x23, 0x93, 0xD6, 0x52, 0xAB, 0xA9, 0x3F}};
constexpr GUID kIID_IDirect3DVertexBuffer9 = {0xB64BB1B5, 0xFD70, 0x4DF6, {0xBF, 0x91, 0x19, 0xD0, 0xA1, 0x24, 0x55, 0xE3}};
constexpr GUID kIID_IDirect3DIndexBuffer9 = {0x7C9DD65E, 0xD3F7, 0x4529, {0xAC, 0xEE, 0x78, 0x58, 0x30, 0xAC, 0xDE, 0x35}};

// D3DQUERYTYPE
constexpr uint32_t D3DQUERYTYPE_EVENT = 8;
constexpr uint32_t D3DISSUE_END = 0x1;
constexpr uint32_t D3DISSUE_BEGIN = 0x2;

uint32_t SurfaceVtable() {
  return com::Vtable(
      "d3d9.dll", "IDirect3DSurface9",
      {"QueryInterface", "AddRef", "Release", "GetDevice", "SetPrivateData",
       "GetPrivateData", "FreePrivateData", "SetPriority", "GetPriority",
       "PreLoad", "GetType", "GetContainer", "GetDesc", "LockRect",
       "UnlockRect", "GetDC", "ReleaseDC"});
}

uint32_t TextureVtable() {
  return com::Vtable(
      "d3d9.dll", "IDirect3DTexture9",
      {"QueryInterface", "AddRef", "Release", "GetDevice", "SetPrivateData",
       "GetPrivateData", "FreePrivateData", "SetPriority", "GetPriority",
       "PreLoad", "GetType", "SetLOD", "GetLOD", "GetLevelCount",
       "SetAutoGenFilterType", "GetAutoGenFilterType", "GenerateMipSubLevels",
       "GetLevelDesc", "GetSurfaceLevel", "LockRect", "UnlockRect",
       "AddDirtyRect"});
}

uint32_t CubeTextureVtable() {
  return com::Vtable(
      "d3d9.dll", "IDirect3DCubeTexture9",
      {"QueryInterface", "AddRef", "Release", "GetDevice", "SetPrivateData",
       "GetPrivateData", "FreePrivateData", "SetPriority", "GetPriority",
       "PreLoad", "GetType", "SetLOD", "GetLOD", "GetLevelCount",
       "SetAutoGenFilterType", "GetAutoGenFilterType", "GenerateMipSubLevels",
       "GetLevelDesc", "GetCubeMapSurface", "LockRect", "UnlockRect",
       "AddDirtyRect"});
}

uint32_t BufferVtable(bool index) {
  return com::Vtable(
      "d3d9.dll", index ? "IDirect3DIndexBuffer9" : "IDirect3DVertexBuffer9",
      {"QueryInterface", "AddRef", "Release", "GetDevice", "SetPrivateData",
       "GetPrivateData", "FreePrivateData", "SetPriority", "GetPriority",
       "PreLoad", "GetType", "Lock", "Unlock", "GetDesc"});
}

uint32_t VertexDeclVtable() {
  return com::Vtable("d3d9.dll", "IDirect3DVertexDeclaration9",
                     {"QueryInterface", "AddRef", "Release", "GetDevice",
                      "GetDeclaration"});
}

uint32_t ShaderVtable(bool pixel) {
  return com::Vtable("d3d9.dll",
                     pixel ? "IDirect3DPixelShader9" : "IDirect3DVertexShader9",
                     {"QueryInterface", "AddRef", "Release", "GetDevice",
                      "GetFunction"});
}

uint32_t QueryVtable() {
  return com::Vtable("d3d9.dll", "IDirect3DQuery9",
                     {"QueryInterface", "AddRef", "Release", "GetDevice",
                      "GetType", "GetDataSize", "Issue", "GetData"});
}

template <typename T>
T* Obj(Ctx& c, const char* iface) {
  T* o = com::As<T>(hle::Arg(c, 0));
  if (!o) FatalF("%s call on unknown object %08X", iface, uint32_t(hle::Arg(c, 0)));
  return o;
}

Surface* Surf(Ctx& c) { return Obj<Surface>(c, "IDirect3DSurface9"); }
Texture* Tex(Ctx& c) { return Obj<Texture>(c, "IDirect3D{Cube}Texture9"); }
Buffer* Buf(Ctx& c) { return Obj<Buffer>(c, "IDirect3D{Vertex,Index}Buffer9"); }

uint32_t GetDeviceOf(Ctx& c, uint32_t device) {
  com::AddRef(device);
  Wr32(hle::Arg(c, 1), device);
  return D3D_OK;
}

// The memory of a texture level's lock shadow, allocated on first use. A
// texture with a GPU side gets it from the shared heap when the device
// reads that in place: its uploads then copy nothing on the CPU (the game
// fills a level once, at load). SYSTEMMEM textures, staging a game
// refills again and again, keep their own memory: a lock there while the
// GPU still copies would mean copying the level to rename it.
uint32_t LevelMem(Texture& t, Texture::Level& l) {
  if (l.mem) return l.mem;
  Device* d = com::As<Device>(t.device);
  static const bool on = [] {  // <ID>_TEX_SHARED=0: the process heap (comparisons)
    const char* e = Env("TEX_SHARED");
    return !e || *e != '0';
  }();
  if (on && t.tex && d && d->shared_buffers) {
    l.mem = uint32_t(SharedAlloc(d, l.size, true));
    l.shared = l.mem != 0;
  }
  if (!l.mem) l.mem = HeapAllocProcess(l.size, true);
  if (l.mem) CountLevel(t.pool, l.shared, l.size);
  return l.mem;
}

// A shared level about to be written while the GPU may still be copying
// an upload from it: a new block with the same contents, the old one freed
// once that frame has finished (as BufferLock renames buffers); in the
// process heap if the shared one is full.
bool RenameLevelIfInUse(Texture& t, Texture::Level& l) {
  Device* d = com::As<Device>(t.device);
  if (!l.shared || !d || !d->gfx || l.gpu_use <= d->gfx->CompletedSerial()) return true;
  const SharedHeap::Renamed n = RenameShared(d, l.mem, l.size, l.gpu_use, true);
  if (!n.mem) return false;
  if (!n.shared) {  // the process heap from now on
    CountLevel(t.pool, true, -int64_t(l.size));
    CountLevel(t.pool, false, l.size);
    l.shared = false;
  }
  l.mem = uint32_t(n.mem);
  l.gpu_use = 0;
  return true;
}

// Uploads `r` of a level from its lock shadow.
void UploadLevel(Texture& t, uint32_t face, uint32_t level, gfx::Rect r) {
  Texture::Level& l = t.At(face, level);
  uint32_t off;
  if (gfx::IsCompressed(t.fmt)) {
    r.left &= ~3;
    r.top &= ~3;
    off = uint32_t(r.top / 4) * l.pitch + uint32_t(r.left / 4) * gfx::RowPitch(t.fmt, 4);
  } else {
    off = uint32_t(r.top) * l.pitch + uint32_t(r.left) * gfx::BitsPerPixel(t.fmt) / 8;
  }
  gfx::Device* g = DeviceOf(t.device)->gfx.get();
  if (t.cube)
    g->UpdateCubeTexture(t.tex, int(face), int(level), r, GPtr(l.mem + off), l.pitch);
  else
    g->UpdateTexture(t.tex, int(level), r, GPtr(l.mem + off), l.pitch);
  if (l.shared) l.gpu_use = g->FrameSerial();  // the GPU reads it until then
}

// Validate before allocation, renaming or offset arithmetic. Compressed
// rectangles cover whole blocks, except at the texture's outer edge.
bool LockRectValid(const gfx::Rect& r, uint32_t w, uint32_t h, gfx::Format f) {
  if (r.left < 0 || r.top < 0 || r.left >= r.right || r.top >= r.bottom ||
      uint32_t(r.right) > w || uint32_t(r.bottom) > h)
    return false;
  if (!gfx::IsCompressed(f)) return true;
  return r.left % 4 == 0 && r.top % 4 == 0 && (r.right % 4 == 0 || uint32_t(r.right) == w) &&
         (r.bottom % 4 == 0 || uint32_t(r.bottom) == h);
}

// Locks a level of texture memory: rect (null = all), pitch and pointer.
uint32_t LockLevel(Texture& t, uint32_t face, uint32_t level, uint32_t out, uint32_t rect,
                   uint32_t flags) {
  if (!out || level >= t.levels || face >= t.Faces()) return D3DERR_INVALIDCALL;
  Texture::Level& l = t.At(face, level);
  if (l.locked) return D3DERR_INVALIDCALL;
  if ((t.usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) && t.pool == D3DPOOL_DEFAULT)
    return D3DERR_INVALIDCALL;  // GPU-only
  gfx::Rect r{0, 0, int32_t(l.w), int32_t(l.h)};
  if (rect) r = *G<gfx::Rect>(rect);
  if (!LockRectValid(r, l.w, l.h, t.fmt)) return D3DERR_INVALIDCALL;
  if (!LevelMem(t, l)) {
    // The guest is out of address space. The documentation lists only
    // INVALIDCALL; a caller that checks FAILED sees this alike, and one
    // that does not gets a null pointer, not one into page 0's neighbours.
    *G<D3DLOCKED_RECT>(out) = {0, 0};
    return E_OUTOFMEMORY;
  }
  // NO_DIRTY_UPDATE suppresses dirty-region tracking, not writes to memory.
  if (!(flags & D3DLOCK_READONLY) && !RenameLevelIfInUse(t, l)) {
    *G<D3DLOCKED_RECT>(out) = {0, 0};
    return E_OUTOFMEMORY;
  }
  uint32_t off;
  if (gfx::IsCompressed(t.fmt))
    off = uint32_t(r.top / 4) * l.pitch + uint32_t(r.left / 4) * gfx::RowPitch(t.fmt, 4);
  else
    off = uint32_t(r.top) * l.pitch + uint32_t(r.left) * gfx::BitsPerPixel(t.fmt) / 8;
  l.locked = true;
  l.locked_rect = r;
  l.lock_readonly = (flags & D3DLOCK_READONLY) != 0;
  *G<D3DLOCKED_RECT>(out) = {INT(l.pitch), l.mem + off};
  return D3D_OK;
}

// Dev aid: <ID>_TEX_AUDIT=WxH (or *) reports the bytes a game supplies for a
// texture level, at Fill or Unlock time: rectangle, pitch, total bytes, how
// many are nonzero, and an FNV-1a hash. Game-agnostic: it names no asset.
void AuditTextureBytes(const Texture& t, uint32_t level, int32_t left, int32_t top,
                       int32_t right, int32_t bottom, const uint8_t* data,
                       uint32_t pitch, const char* what) {
  static const char* want = Env("TEX_AUDIT");
  if (!want || !*want) return;
  char dims[32];
  std::snprintf(dims, sizeof dims, "%ux%u", t.width, t.height);
  if (std::strcmp(want, "*") != 0 && std::strcmp(want, dims) != 0) return;
  const uint32_t w = uint32_t(right - left), h = uint32_t(bottom - top);
  const uint32_t row = gfx::RowPitch(t.fmt, w), rows = gfx::RowCount(t.fmt, h);
  uint64_t nonzero = 0, hash = 1469598103934665603ull;
  for (uint32_t y = 0; y < rows; y++) {
    const uint8_t* p = data + size_t(y) * pitch;
    for (uint32_t x = 0; x < row; x++) {
      nonzero += p[x] != 0;
      hash = (hash ^ p[x]) * 1099511628211ull;
    }
  }
  const uint64_t ms = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count());
  std::fprintf(stderr,
               "d3d9: texaudit t=%llu %s %ux%u fmt %X lvl %u rect %d,%d-%d,%d pitch %u "
               "bytes %llu nonzero %llu fnv %016llx\n",
               (unsigned long long)ms, what, t.width, t.height, t.format, level, left,
               top, right, bottom, pitch, (unsigned long long)(uint64_t(rows) * row),
               (unsigned long long)nonzero, (unsigned long long)hash);
}

uint32_t UnlockLevel(Texture& t, uint32_t face, uint32_t level) {
  if (level >= t.levels || face >= t.Faces() || !t.At(face, level).locked)
    return D3DERR_INVALIDCALL;
  Texture::Level& l = t.At(face, level);
  if (!l.lock_readonly && l.locked_rect.right > l.locked_rect.left &&
      l.locked_rect.bottom > l.locked_rect.top) {
    // The guest wrote through the pointer LockLevel returned, so the data
    // starts at the rectangle's offset into the level.
    const gfx::Rect& r = l.locked_rect;
    uint32_t off;
    if (gfx::IsCompressed(t.fmt))
      off = uint32_t(r.top / 4) * l.pitch + uint32_t(r.left / 4) * gfx::RowPitch(t.fmt, 4);
    else
      off = uint32_t(r.top) * l.pitch + uint32_t(r.left) * gfx::BitsPerPixel(t.fmt) / 8;
    AuditTextureBytes(t, level, r.left, r.top, r.right, r.bottom,
                      GPtr(l.mem + off), l.pitch, "unlock");
  }
  l.locked = false;
  if (t.tex && !l.lock_readonly) UploadLevel(t, face, level, l.locked_rect);
  return D3D_OK;
}

// The surface for a texture level, created on first use.
Surface& LevelSurface(Texture& t, uint32_t face, uint32_t level) {
  Texture::Level& l = t.At(face, level);
  if (!l.surface) {
    auto s = std::make_shared<Surface>();
    s->kind = Surface::Kind::TextureLevel;
    s->device = t.device;
    s->desc = {t.format, D3DRTYPE_SURFACE, t.usage, t.pool, 0, 0, l.w, l.h};
    s->texture = &t;
    s->container = t.guest;
    s->face = int(face);
    s->level = int(level);
    l.surface = s;
    com::Publish(s, SurfaceVtable());
  }
  return *l.surface;
}

// Vertex declaration elements up to and including D3DDECL_END.
std::vector<D3DVERTEXELEMENT9> ReadDecl(uint32_t va) {
  std::vector<D3DVERTEXELEMENT9> e;
  for (;; va += sizeof(D3DVERTEXELEMENT9)) {
    e.push_back(*G<D3DVERTEXELEMENT9>(va));
    if (e.back().Stream == 0xFF) break;  // D3DDECL_END
    if (e.size() > 64) FatalF("d3d9: vertex declaration without D3DDECL_END");
  }
  return e;
}

// A shader function up to and including the END token, stepped over
// instruction by instruction (hlsl::ReadBytecode).
std::vector<uint32_t> ReadFunction(uint32_t va) {
  std::vector<uint32_t> t = hlsl::ReadBytecode([va](size_t i) { return Rd32(va + 4 * uint32_t(i)); }, 1u << 20);
  if (t.empty()) FatalF("d3d9: shader function without END");
  return t;
}

}  // namespace

std::vector<uint32_t> TranslatedFunction(const hlsl::Program& p) {
  std::vector<uint8_t> data = hlsl::Serialize(p);
  uint32_t words = 2 + uint32_t((data.size() + 3) / 4);  // tag, byte count, data
  if (words > 0x7FFF) FatalF("d3dx9: translated shader of %zu bytes is too big for a comment", data.size());
  std::vector<uint32_t> t;
  t.push_back((p.stage == hlsl::Stage::Pixel ? 0xFFFF0000u : 0xFFFE0000u) | p.major << 8 | p.minor);
  t.push_back(words << 16 | 0xFFFE);  // D3DSIO_COMMENT
  t.push_back(kTranslatedTag);
  t.push_back(uint32_t(data.size()));
  size_t at = t.size();
  t.resize(at + words - 2, 0);
  std::memcpy(t.data() + at, data.data(), data.size());
  t.push_back(0x0000FFFF);  // D3DSIO_END
  return t;
}

std::shared_ptr<const hlsl::Program> ReadTranslated(const std::vector<uint32_t>& tokens) {
  if (tokens.size() < 5 || (tokens[1] & 0xFFFF) != 0xFFFE || tokens[2] != kTranslatedTag)
    return nullptr;
  uint32_t words = (tokens[1] >> 16) & 0x7FFF, size = tokens[3];
  if (words < 2 || 2 + words > tokens.size() || size > 4 * (words - 2)) return nullptr;
  auto p = std::make_shared<hlsl::Program>();
  if (!hlsl::Deserialize(reinterpret_cast<const uint8_t*>(tokens.data() + 4), size, p.get()))
    FatalF("d3d9: a translated shader that does not deserialise");
  return p;
}

Surface::~Surface() {
  Device* d = com::As<Device>(device);
  if (d && depth) d->gfx->DestroyDepth(depth);
  if (d && tex) d->gfx->DestroyTexture(tex);
  if (mem) {
    g_mem.surface_bytes -= int64_t(HeapSizeProcess(mem));
    HeapFreeProcess(mem);
  }
}

Shader::~Shader() {
  Device* d = com::As<Device>(device);
  if (d && id) d->gfx->DestroyShader(id);
}

Texture::~Texture() {
  Device* d = com::As<Device>(device);
  if (d && tex) d->gfx->DestroyTexture(tex);
  for (Level& l : lv) {
    if (l.mem) CountLevel(pool, l.shared, -int64_t(l.size));
    if (l.mem && l.shared) {
      Retire(d, l.mem, l.gpu_use);
    } else if (l.mem) {
      HeapFreeProcess(l.mem);
    }
    // Shutdown walks the published objects in address order and can
    // release this level surface before its texture. Release it only
    // while it is still registered, so the owner's cleanup does not
    // release the same guest block twice.
    if (l.surface) com::ReleaseIfPublished(*l.surface);
  }
}

void SetUpSharedBuffers(Device& d) {
  if (!d.gfx->SharesMemory()) return;
  SharedHeap& s = Shared();
  const char* e = Env("GPU_HEAP_MB");
  const uint64_t mb = e ? std::strtoull(e, nullptr, 10)
                        : (g_proc->x64 ? SharedHeap::kDefault64 : SharedHeap::kDefault32) >> 20;
  if (!mb) return;
  if (!s.Init(g_proc->vm, mb << 20)) {  // (the heap of an earlier device, if there is one)
    WarnF("d3d9: no room for a %llu MB shared buffer heap\n", (unsigned long long)mb);
    return;
  }
  d.shared_buffers = d.gfx->MapSharedMemory(GPtr(s.base()), s.size());
  if (d.shared_buffers) d.heap_user.user = &d;
  if (d.shared_buffers)
    std::fprintf(stderr, "d3d9: vertex and index buffers in %llu MB the GPU reads in place\n",
                 (unsigned long long)(s.size() >> 20));
}

SharedHeapUser::~SharedHeapUser() {
  if (user) Shared().Forget(user);  // (a device that never mapped the heap: nothing)
}

Buffer::~Buffer() {
  if (!mem) return;
  CountBuffer(shared, -int64_t(length));
  if (!shared) {
    HeapFreeProcess(mem);
    return;
  }
  Device* d = com::As<Device>(device);
  Retire(d, mem, last_use);
}

uint32_t NewTexture(Device& d, uint32_t device, bool cube, uint32_t w, uint32_t h,
                    uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool,
                    uint32_t* out) {
  *out = 0;
  // D3DFMT_NULL is a render-target texture with no colour storage; the
  // backend still needs an attachment so the depth-only pass keeps its
  // render area. It is never sampled.
  const bool null_color = fmt == D3DFMT_NULL &&
                          usage == D3DUSAGE_RENDERTARGET &&
                          pool == D3DPOOL_DEFAULT && !cube;
  gfx::Format f = fmt == D3DFMT_NULL ? FormatFromD3D(D3DFMT_A8R8G8B8)
                                     : FormatFromD3D(fmt);
  const bool intz = fmt == D3DFMT_INTZ && (usage & D3DUSAGE_DEPTHSTENCIL) &&
                    pool == D3DPOOL_DEFAULT && !cube;
  if (intz) levels = 1;
  if ((usage & D3DUSAGE_RENDERTARGET) && !IsRenderTargetFormat(fmt))
    return D3DERR_NOTAVAILABLE;
  if (!w || !h || f == gfx::Format::Unknown ||
      (fmt == D3DFMT_NULL && !null_color) ||
      (IsDepthFormat(f) && !intz) ||
      ((usage & D3DUSAGE_RENDERTARGET) && (pool != D3DPOOL_DEFAULT || cube))) {
    WarnF("d3d9: Create%sTexture %ux%u fmt %X usage %X pool %u: not supported\n",
          cube ? "Cube" : "", w, h, fmt, usage, pool);
    return D3DERR_INVALIDCALL;
  }
  uint32_t full = 1;
  for (uint32_t s = std::max(w, h); s > 1; s >>= 1) full++;
  if (!levels || levels > full) levels = full;
  if (usage & D3DUSAGE_AUTOGENMIPMAP) levels = 1;  // the app sees one level
  auto t = std::make_shared<Texture>();
  t->device = device;
  t->cube = cube;
  t->width = w;
  t->height = h;
  t->levels = levels;
  t->usage = usage;
  t->format = fmt;
  t->pool = pool;
  t->fmt = f;
  for (uint32_t face = 0; face < t->Faces(); face++)
    for (uint32_t i = 0; i < levels; i++) {
      Texture::Level l;
      l.w = std::max(1u, w >> i);
      l.h = std::max(1u, h >> i);
      l.pitch = gfx::RowPitch(f, l.w);
      l.size = l.pitch * gfx::RowCount(f, l.h);
      t->lv.push_back(l);
    }
  if (intz) {
    t->tex = d.gfx->CreateDepthTexture(int(w), int(h), &t->depth);
    if (!t->tex) return 0x8876017C;  // D3DERR_OUTOFVIDEOMEMORY
  } else if (pool != D3DPOOL_SYSTEMMEM && pool != D3DPOOL_SCRATCH) {
    if (f == gfx::Format::G16R16 && !(cube ? RG16Caps().cube : RG16Caps().texture))
      return D3DERR_NOTAVAILABLE;
    t->tex = cube ? d.gfx->CreateCubeTexture(int(w), int(levels), f)
                  : d.gfx->CreateTexture(int(w), int(h), int(levels), f,
                                         (usage & D3DUSAGE_RENDERTARGET) != 0);
    if (!t->tex) return 0x8876017C;  // D3DERR_OUTOFVIDEOMEMORY
  }
  *out = com::Publish(t, cube ? CubeTextureVtable() : TextureVtable());
  RECOMP_TRACE("  Create%sTexture %ux%u x%u fmt %X usage %X pool %u -> %08X\n",
               cube ? "Cube" : "", w, h, levels, fmt, usage, pool, *out);
  return D3D_OK;
}

bool FillLevel(Texture& t, uint32_t face, uint32_t level, const uint8_t* src,
               uint32_t pitch) {
  Texture::Level& l = t.At(face, level);
  AuditTextureBytes(t, level, 0, 0, int32_t(l.w), int32_t(l.h), src, pitch, "fill");
  if (!LevelMem(t, l) || !RenameLevelIfInUse(t, l)) return false;
  uint32_t row = gfx::RowPitch(t.fmt, l.w), rows = gfx::RowCount(t.fmt, l.h);
  for (uint32_t y = 0; y < rows; y++)
    std::memcpy(GPtr(l.mem + y * l.pitch), src + size_t(y) * pitch, row);
  if (t.tex) UploadLevel(t, face, level, {0, 0, int32_t(l.w), int32_t(l.h)});
  return true;
}

// Common destination path for D3DX surface uploads. The caller supplies
// tightly packed, independently owned source rows in the destination format.
uint32_t WriteSurfacePixels(Surface& dst, const gfx::Rect& r, const uint8_t* src,
                            uint32_t pitch) {
  const gfx::Format fmt = FormatFromD3D(dst.desc.Format);
  if (fmt == gfx::Format::Unknown || IsDepthFormat(fmt) ||
      !LockRectValid(r, dst.desc.Width, dst.desc.Height, fmt)) return D3DERR_INVALIDCALL;
  const uint32_t row = gfx::RowPitch(fmt, r.right - r.left);
  const uint32_t rows = gfx::RowCount(fmt, r.bottom - r.top);
  const uint32_t block = gfx::IsCompressed(fmt) ? 4 : 1;
  const uint32_t unit = gfx::RowPitch(fmt, block);
  if (!src || pitch < row) return D3DERR_INVALIDCALL;
  if (dst.kind == Surface::Kind::TextureLevel && dst.texture) {
    Texture& t = *dst.texture;
    auto& l = t.At(dst.face, dst.level);
    if (l.locked) return D3DERR_INVALIDCALL;
    AuditTextureBytes(t, dst.level, r.left, r.top, r.right, r.bottom,
                      src, pitch, "d3dx-upload");
    if (!l.mem && t.tex && (t.usage & D3DUSAGE_RENDERTARGET)) {
      auto* g = DeviceOf(t.device)->gfx.get();
      if (t.cube) g->UpdateCubeTexture(t.tex, dst.face, dst.level, r, src, pitch);
      else g->UpdateTexture(t.tex, dst.level, r, src, pitch);
      return D3D_OK;
    }
    if (!LevelMem(t, l) || !RenameLevelIfInUse(t, l)) return E_OUTOFMEMORY;
    uint8_t* out = GPtr(l.mem + uint32_t(r.top) / block * l.pitch +
                        uint32_t(r.left) / block * unit);
    for (uint32_t y = 0; y < rows; ++y)
      std::memcpy(out + size_t(y) * l.pitch, src + size_t(y) * pitch, row);
    if (t.tex) UploadLevel(t, dst.face, dst.level, r);
  } else if (dst.kind == Surface::Kind::Offscreen) {
    if (dst.locked) return D3DERR_INVALIDCALL;
    if (!dst.mem) return E_OUTOFMEMORY;
    uint8_t* out = GPtr(dst.mem + uint32_t(r.top) / block * dst.pitch +
                        uint32_t(r.left) / block * unit);
    for (uint32_t y = 0; y < rows; ++y)
      std::memcpy(out + size_t(y) * dst.pitch, src + size_t(y) * pitch, row);
  } else if (dst.kind == Surface::Kind::RenderTarget && dst.tex && !gfx::IsCompressed(fmt)) {
    DeviceOf(dst.device)->gfx->UpdateTexture(dst.tex, 0, r, src, pitch);
  } else {
    return D3DERR_INVALIDCALL;
  }
  return D3D_OK;
}

// UpdateTexture: matching SYSTEMMEM levels to DEFAULT levels. Dirty
// rectangles are not tracked yet; upload complete initialized levels.
// Keep existing destination shadows coherent and allocate shadows for
// dynamic textures, which may be locked after the upload.
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::UpdateTexture", D3DDev9_UpdateTexture, 3) {
  Texture* src = com::As<Texture>(hle::Arg(c, 1));
  Texture* dst = com::As<Texture>(hle::Arg(c, 2));
  if (!src || !dst || src->device != hle::Arg(c, 0) || dst->device != hle::Arg(c, 0) ||
      src->cube != dst->cube || src->format != dst->format || !dst->tex ||
      src->pool != D3DPOOL_SYSTEMMEM || dst->pool != D3DPOOL_DEFAULT ||
      (dst->usage & D3DUSAGE_DEPTHSTENCIL) || src->levels < dst->levels ||
      (src->usage & D3DUSAGE_AUTOGENMIPMAP))
    return D3DERR_INVALIDCALL;
  // Match the destination top-level dimensions, not just the number
  // of levels: truncated chains can have the same top-level size.
  uint32_t extra = 0;
  while (extra < src->levels &&
         (src->At(0, extra).w != dst->width || src->At(0, extra).h != dst->height))
    ++extra;
  const uint32_t levels = dst->levels;
  if (extra >= src->levels || levels > src->levels - extra) return D3DERR_INVALIDCALL;
  for (uint32_t face = 0; face < dst->Faces(); ++face)
    for (uint32_t level = 0; level < levels; ++level) {
      const auto& s = src->At(face, level + extra);
      const auto& d = dst->At(face, level);
      if (s.locked || d.locked || s.w != d.w || s.h != d.h) return D3DERR_INVALIDCALL;
    }
  // Allocate/rename all required shadows before any GPU uploads.
  for (uint32_t face = 0; face < dst->Faces(); ++face)
    for (uint32_t level = 0; level < levels; ++level) {
      auto& d = dst->At(face, level);
      const auto& s = src->At(face, level + extra);
      if (!s.mem) continue;  // no initialized source pixels
      if ((d.mem || (dst->usage & D3DUSAGE_DYNAMIC)) &&
          (!LevelMem(*dst, d) || !RenameLevelIfInUse(*dst, d))) return E_OUTOFMEMORY;
    }
  gfx::Device* g = DeviceOf(dst->device)->gfx.get();
  for (uint32_t face = 0; face < dst->Faces(); ++face)
    for (uint32_t level = 0; level < levels; ++level) {
      const auto& s = src->At(face, level + extra);
      auto& d = dst->At(face, level);
      if (!s.mem) continue;
      const gfx::Rect r{0, 0, int32_t(d.w), int32_t(d.h)};
      if (d.mem) {
        const uint32_t row = gfx::RowPitch(dst->fmt, d.w);
        for (uint32_t y = 0; y < gfx::RowCount(dst->fmt, d.h); ++y)
          std::memcpy(GPtr(d.mem + y * d.pitch), GPtr(s.mem + y * s.pitch), row);
        UploadLevel(*dst, face, level, r);
      } else if (dst->cube) {
        g->UpdateCubeTexture(dst->tex, int(face), int(level), r, GPtr(s.mem), s.pitch);
      } else {
        g->UpdateTexture(dst->tex, int(level), r, GPtr(s.mem), s.pitch);
      }
    }
  return D3D_OK;
}

// Copies a SYSTEMMEM texture level or offscreen surface to a DEFAULT
// texture level. Preserve existing lock shadows and rename in-flight
// shared storage before modifying it.
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::UpdateSurface", D3DDev9_UpdateSurface, 5) {
  auto* src = com::As<Surface>(hle::Arg(c, 1));
  auto* dst = com::As<Surface>(hle::Arg(c, 3));
  if (!src || !dst || src->device != hle::Arg(c, 0) || dst->device != hle::Arg(c, 0) ||
      src->desc.Pool != D3DPOOL_SYSTEMMEM || dst->desc.Pool != D3DPOOL_DEFAULT ||
      src->desc.Format != dst->desc.Format ||
      (dst->desc.Usage & D3DUSAGE_DEPTHSTENCIL) ||
      (dst->texture ? !dst->texture->tex :
       dst->kind != Surface::Kind::Offscreen && dst->kind != Surface::Kind::RenderTarget) ||
      (src->kind != Surface::Kind::Offscreen && !src->texture))
    return D3DERR_INVALIDCALL;

  Texture::Level* from = src->texture ? &src->texture->At(src->face, src->level) : nullptr;
  Texture::Level* to = dst->texture ? &dst->texture->At(dst->face, dst->level) : nullptr;
  if ((from ? from->locked : src->locked) || (to ? to->locked : dst->locked))
    return D3DERR_INVALIDCALL;
  const gfx::Format fmt = FormatFromD3D(dst->desc.Format);
  if (fmt == gfx::Format::Unknown || IsDepthFormat(fmt)) return D3DERR_INVALIDCALL;
  gfx::Rect area{0, 0, int32_t(src->desc.Width), int32_t(src->desc.Height)};
  if (const uint32_t rect = hle::Arg(c, 2)) area = *G<gfx::Rect>(rect);
  if (!LockRectValid(area, src->desc.Width, src->desc.Height, fmt))
    return D3DERR_INVALIDCALL;
  const int width = area.right - area.left, height = area.bottom - area.top;
  const uint32_t point = hle::Arg(c, 4);
  const int x = point ? int32_t(Rd32(point)) : 0;
  const int y = point ? int32_t(Rd32(point + 4)) : 0;
  if (x < 0 || y < 0 || uint64_t(x) + width > dst->desc.Width || uint64_t(y) + height > dst->desc.Height ||
      uint64_t(x) + width > INT32_MAX || uint64_t(y) + height > INT32_MAX)
    return D3DERR_INVALIDCALL;
  const gfx::Rect dest{x, y, x + width, y + height};
  if (!LockRectValid(dest, dst->desc.Width, dst->desc.Height, fmt)) return D3DERR_INVALIDCALL;

  const uint32_t memory = from ? LevelMem(*src->texture, *from) : src->mem;
  if (!memory) return E_OUTOFMEMORY;
  const uint32_t pitch = from ? from->pitch : src->pitch;
  const uint32_t block = gfx::IsCompressed(fmt) ? 4 : 1;
  const uint32_t block_bytes = gfx::RowPitch(fmt, block);
  const uint8_t* input = GPtr(memory + area.top / block * pitch +
                              area.left / block * block_bytes);
  if (dst->texture)
    AuditTextureBytes(*dst->texture, dst->level, dest.left, dest.top, dest.right, dest.bottom, input, pitch,
                      "surface");
  if (!to) {
    if (dst->kind == Surface::Kind::RenderTarget) {
      if (!dst->tex) return D3DERR_INVALIDCALL;
      DeviceOf(dst->device)->gfx->UpdateTexture(dst->tex, 0, dest, input, pitch);
    } else {
      if (!dst->mem) return E_OUTOFMEMORY;
      uint8_t* output = GPtr(dst->mem + y / block * dst->pitch + x / block * block_bytes);
      const uint32_t row_bytes = gfx::RowPitch(fmt, width);
      for (uint32_t row = 0; row < gfx::RowCount(fmt, height); ++row)
        std::memcpy(output + size_t(row) * dst->pitch, input + size_t(row) * pitch, row_bytes);
    }
    return D3D_OK;
  }
  if (!to->mem && (dst->texture->usage & D3DUSAGE_DYNAMIC) &&
      !LevelMem(*dst->texture, *to)) return E_OUTOFMEMORY;
  if (!to->mem) {
    // As in UpdateTexture, do not allocate a shadow for a GPU-only upload.
    // The backend consumes/copies SYSTEMMEM input during the call.
    auto* g = DeviceOf(dst->device)->gfx.get();
    if (dst->texture->cube)
      g->UpdateCubeTexture(dst->texture->tex, dst->face, dst->level, dest, input, pitch);
    else
      g->UpdateTexture(dst->texture->tex, dst->level, dest, input, pitch);
    return D3D_OK;
  }
  if (!RenameLevelIfInUse(*dst->texture, *to)) return E_OUTOFMEMORY;
  uint8_t* output = GPtr(to->mem + y / block * to->pitch + x / block * block_bytes);
  const uint32_t row_bytes = gfx::RowPitch(fmt, width);
  const uint32_t rows = gfx::RowCount(fmt, height);
  for (uint32_t row = 0; row < rows; row++)
    std::memcpy(output + size_t(row) * to->pitch, input + size_t(row) * pitch, row_bytes);
  UploadLevel(*dst->texture, dst->face, dst->level, dest);
  return D3D_OK;
}

uint32_t NewSurface(Device& d, uint32_t device, Surface::Kind kind, uint32_t w,
                    uint32_t h, uint32_t fmt, uint32_t usage, uint32_t pool,
                    std::shared_ptr<Surface>* keep) {
  auto s = std::make_shared<Surface>();
  s->kind = kind;
  s->device = device;
  s->desc = {fmt, D3DRTYPE_SURFACE, usage, pool, 0, 0, w, h};
  // A NULL target stores no colour; give the backend a real attachment so the
  // depth-only pass keeps its render area, and never read its contents.
  gfx::Format f = fmt == D3DFMT_NULL ? FormatFromD3D(D3DFMT_A8R8G8B8)
                                     : FormatFromD3D(fmt);
  switch (kind) {
    case Surface::Kind::DepthStencil:
      s->depth = d.gfx->CreateDepth(int(w), int(h), f);
      break;
    case Surface::Kind::RenderTarget:
      s->tex = d.gfx->CreateTexture(int(w), int(h), 1, f, true);
      break;
    case Surface::Kind::Offscreen:
      s->pitch = gfx::RowPitch(f, w);
      s->mem = HeapAllocProcess(s->pitch * gfx::RowCount(f, h), true);
      if (!s->mem) return 0;  // out of address space
      g_mem.surface_bytes += int64_t(s->pitch) * gfx::RowCount(f, h);
      break;
    default:
      break;
  }
  if (!keep && ((kind == Surface::Kind::RenderTarget && !s->tex) ||
                (kind == Surface::Kind::DepthStencil && !s->depth))) return 0;
  if (keep) *keep = s;
  return com::Publish(s, SurfaceVtable());
}

uint32_t SurfaceRefTarget(uint32_t surface) {
  Surface* s = com::As<Surface>(surface);
  return s && s->container ? s->container : surface;
}

void BindTargets(Device& d) {
  Surface* z = d.depth_stencil.obj;
  gfx::ColorTarget color[4] = {};
  for (int i = 0; i < 4; i++) {
    Surface* rt = d.render_targets[i].obj;
    if (!rt) break;
    if (rt->kind == Surface::Kind::RenderTarget) color[i].tex = rt->tex;
    if (rt->kind == Surface::Kind::TextureLevel) {
      if (rt->texture->cube)
        FatalF("d3d9: render target %d is a cube face (not supported)", i);
      color[i] = {rt->texture->tex, int(rt->level)};
    }
    if (i > 0 && !color[i].tex)
      FatalF("d3d9: render target %d is a %s surface", i,
             rt->kind == Surface::Kind::BackBuffer ? "back buffer" : "non-target");
  }
  // A depth surface is the device's own or level 0 of an INTZ texture.
  const gfx::DepthId depth =
      !z ? 0 : z->kind == Surface::Kind::TextureLevel ? z->texture->depth : z->depth;
  d.gfx->SetRenderTargets(color, depth);
  // A backend may give a new target its whole size as the viewport and the
  // scissor rectangle (D3D9's SetRenderTarget does): the next draw sends both
  // again, as otherwise only their changes are sent.
  d.synced = false;
}

}  // namespace recomp::d3d9

namespace recomp::hle {
namespace {

using namespace d3d9;
using namespace guest;

Device* Dev(Ctx& c) { return DeviceOf(Arg(c, 0)); }

// ---- IDirect3DDevice9: creating resources -----------------------------------------

// (Width, Height, Levels, Usage, Format, Pool, ppTexture, pSharedHandle)
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::CreateTexture", D3DDev9_CreateTexture, 9) {
  uint32_t out;
  uint32_t hr = NewTexture(*Dev(c), Arg(c, 0), false, Arg(c, 1), Arg(c, 2), Arg(c, 3),
                           Arg(c, 4), Arg(c, 5), Arg(c, 6), &out);
  Wr32(Arg(c, 7), out);
  return hr;
}

// (EdgeLength, Levels, Usage, Format, Pool, ppCubeTexture, pSharedHandle)
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::CreateCubeTexture", D3DDev9_CreateCubeTexture, 8) {
  uint32_t out;
  uint32_t hr = NewTexture(*Dev(c), Arg(c, 0), true, Arg(c, 1), Arg(c, 1), Arg(c, 2),
                           Arg(c, 3), Arg(c, 4), Arg(c, 5), &out);
  Wr32(Arg(c, 6), out);
  return hr;
}

// (Width, Height, Depth, Levels, Usage, Format, Pool, ppVolumeTexture,
// pSharedHandle). The gfx layer has no 3D textures, so a volume texture
// cannot be honoured; report the resource as unavailable rather than
// publishing a partially implemented interface. Callers that can proceed
// without one handle the failure.
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::CreateVolumeTexture", D3DDev9_CreateVolumeTexture, 10) {
  Wr32(Arg(c, 8), 0);
  return D3DERR_NOTAVAILABLE;
}

uint32_t CreateBuffer(Ctx& c, bool index) {
  // (Length, Usage, FVF or Format, Pool, ppBuffer, pSharedHandle)
  uint32_t length = Arg(c, 1), out = Arg(c, 5);
  if (!length) {
    Wr32(out, 0);
    return D3DERR_INVALIDCALL;
  }
  auto b = std::make_shared<Buffer>();
  b->device = Arg(c, 0);
  b->index = index;
  b->length = length;
  b->usage = Arg(c, 2);
  b->fvf_or_format = Arg(c, 3);
  b->pool = Arg(c, 4);
  Device* d = com::As<Device>(b->device);
  if (d && d->buffer_versions) b->contents.Track();
  if (d && d->shared_buffers) {
    b->mem = uint32_t(SharedAlloc(d, length, true));
    b->shared = b->mem != 0;
  }
  if (!b->mem) b->mem = HeapAllocProcess(length, true);
  if (!b->mem) {  // out of address space (a documented result)
    Wr32(out, 0);
    return E_OUTOFMEMORY;
  }
  CountBuffer(b->shared, length);
  Wr32(out, com::Publish(b, BufferVtable(index)));
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::CreateVertexBuffer", D3DDev9_CreateVertexBuffer, 7) {
  return CreateBuffer(c, false);
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::CreateIndexBuffer", D3DDev9_CreateIndexBuffer, 7) {
  return CreateBuffer(c, true);
}

// (Width, Height, Format, MultiSample, MultisampleQuality, Lockable,
// ppSurface, pSharedHandle)
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::CreateRenderTarget", D3DDev9_CreateRenderTarget, 9) {
  Device* d = Dev(c);
  uint32_t fmt = Arg(c, 3), out = Arg(c, 7);
  if (!IsRenderTargetFormat(fmt) || Arg(c, 4) != 0) {
    Wr32(out, 0);
    return D3DERR_INVALIDCALL;
  }
  const uint32_t surface = NewSurface(*d, Arg(c, 0), Surface::Kind::RenderTarget, Arg(c, 1),
                                      Arg(c, 2), fmt, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT,
                                      nullptr);
  Wr32(out, surface);
  return surface ? D3D_OK : E_OUTOFMEMORY;
}

// (Width, Height, Format, MultiSample, MultisampleQuality, Discard,
// ppSurface, pSharedHandle)
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::CreateDepthStencilSurface", D3DDev9_CreateDepthStencilSurface, 9) {
  Device* d = Dev(c);
  uint32_t fmt = Arg(c, 3), out = Arg(c, 7);
  if (fmt == D3DFMT_D32) { Wr32(out, 0); return D3DERR_NOTAVAILABLE; }
  if (!IsDepthFormat(FormatFromD3D(fmt)) || Arg(c, 4) != 0) {
    Wr32(out, 0);
    return D3DERR_INVALIDCALL;
  }
  const uint32_t surface = NewSurface(*d, Arg(c, 0), Surface::Kind::DepthStencil, Arg(c, 1),
                                      Arg(c, 2), fmt, D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT,
                                      nullptr);
  Wr32(out, surface);
  return surface ? D3D_OK : E_OUTOFMEMORY;
}

// (Width, Height, Format, Pool, ppSurface, pSharedHandle)
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::CreateOffscreenPlainSurface", D3DDev9_CreateOffscreenPlainSurface, 7) {
  Device* d = Dev(c);
  uint32_t fmt = Arg(c, 3), out = Arg(c, 5);
  gfx::Format f = FormatFromD3D(fmt);
  if (f == gfx::Format::Unknown || IsDepthFormat(f)) {
    Wr32(out, 0);
    return D3DERR_INVALIDCALL;
  }
  const uint32_t s = NewSurface(*d, Arg(c, 0), Surface::Kind::Offscreen, Arg(c, 1), Arg(c, 2),
                                fmt, 0, Arg(c, 4), nullptr);
  Wr32(out, s);
  return s ? D3D_OK : E_OUTOFMEMORY;  // no memory for its pixels
}

// (pVertexElements, ppDecl)
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::CreateVertexDeclaration", D3DDev9_CreateVertexDeclaration, 3) {
  auto v = std::make_shared<VertexDecl>();
  v->device = Arg(c, 0);
  v->elements = ReadDecl(Arg(c, 1));
  Wr32(Arg(c, 2), com::Publish(v, VertexDeclVtable()));
  return D3D_OK;
}

// <ID>_SHADER_DUMP=dir: shaders created from compiled bytecode are written
// to dir/<FNV-1a>.vso / .pso, as D3D9 tokens (recomp_hlslc reads them).
void DumpBytecode(const Shader& s) {
  const char* dir = Env("SHADER_DUMP");
  if (!dir || !*dir) return;
  uint64_t h = 1469598103934665603ull;
  for (uint32_t t : s.tokens)
    for (int i = 0; i < 4; i++) h = (h ^ ((t >> (8 * i)) & 0xFF)) * 1099511628211ull;
  char path[512];
  std::snprintf(path, sizeof path, "%s/%016llx.%s", dir, (unsigned long long)h,
                s.pixel ? "pso" : "vso");
  if (FILE* f = std::fopen(path, "wb")) {
    std::fwrite(s.tokens.data(), 4, s.tokens.size(), f);
    std::fclose(f);
  }
}

uint32_t CreateShader(Ctx& c, bool pixel) {
  // (pFunction, ppShader)
  if (!Arg(c, 1)) return D3DERR_INVALIDCALL;
  auto s = std::make_shared<Shader>();
  s->device = Arg(c, 0);
  s->pixel = pixel;
  s->tokens = ReadFunction(Arg(c, 1));
  if (const auto fix = recomp::Game().shader_tokens) fix(s->tokens);
  // Preserve the existing shader dump hash convention (including its
  // historical offset basis), so diagnostic filenames remain compatible.
  s->trace_hash = 1469598103934665603ull;
  for (uint32_t t : s->tokens)
    for (int i = 0; i < 4; ++i)
      s->trace_hash = (s->trace_hash ^ ((t >> (8 * i)) & 0xFF)) * 1099511628211ull;
  // A pixel shader that reads the traced shadow mask (the game's hook says
  // which), while shadows are traced.
  gfx::RayShadow shadow;
  const auto consumer = recomp::Game().ray_shadow_consumer;
  const bool shadowed = pixel && consumer && gfx::RayTracedShadows() && consumer(s->tokens, &shadow);
  // Likewise one that reads the traced reflections.
  gfx::RayReflection reflection;
  const auto reflector = recomp::Game().ray_reflection_consumer;
  const bool reflected = pixel && reflector && gfx::RayTracedReflections() && reflector(s->tokens, &reflection);
  // And one translated to trace its reflections itself (a forward shader).
  gfx::RayForwardReflection forward;
  const auto forwarder = recomp::Game().ray_forward_reflection_consumer;
  const bool forwarded =
      pixel && forwarder && gfx::RayTracedForwardReflections() && forwarder(s->tokens, &forward);
  // And one translated to trace its far light's shadow itself (lit where
  // the device cannot).
  gfx::RayForwardShadow fwd_shadow;
  const auto fwd_shadower = recomp::Game().ray_forward_shadow_consumer;
  const bool fwd_shadowed = pixel && fwd_shadower && gfx::RayTracedShadows() && fwd_shadower(s->tokens, &fwd_shadow);
  // And one that takes part in denoising the lit scene.
  gfx::RayDenoise denoise;
  const auto denoiser = recomp::Game().ray_denoise_consumer;
  const bool denoised = pixel && denoiser && Dev(c)->gfx->RayTracingOn() && denoiser(s->tokens, &denoise);
  // And one of the deferred lighting's, for the local lights the device
  // lights itself.
  gfx::RayLightVolume light_volume;
  const auto volumer = recomp::Game().ray_light_volume_consumer;
  const bool volumed = pixel && volumer && gfx::RayTracedShadows() && volumer(s->tokens, &light_volume);
  // And one that reads the ray-traced ambient occlusion.
  gfx::RayOcclusion occlusion;
  const auto occluder = recomp::Game().ray_occlusion_consumer;
  const bool occluded = pixel && occluder && gfx::RayTracedShadows() && occluder(s->tokens, &occlusion);
  s->program = ReadTranslated(s->tokens);
  if (!s->program) {
    // Compiled bytecode: translated here.
    DumpBytecode(*s);
    auto p = std::make_shared<hlsl::Program>();
    std::string err;
    hlsl::TranslateOptions o;
    o.coverage = Dev(c)->gfx->RayTracingOn();  // (alpha-cut geometry in the ray-traced scene)
    if (forwarded) {
      o.ray_reflection.sampler = int(forward.sampler);
      o.ray_reflection.origin = forward.origin_input;
      o.ray_reflection.registers[0] = forward.light_register;
      o.ray_reflection.registers[1] = forward.colour_register;
      o.ray_reflection.registers[2] = forward.ambient_registers[0];
      o.ray_reflection.registers[3] = forward.ambient_registers[1];
    }
    if (fwd_shadowed) {
      o.ray_shadow.sampler = int(fwd_shadow.sampler);
      o.ray_shadow.light_register = fwd_shadow.light_register;
    }
    if (!hlsl::TranslateBytecode(s->tokens.data(), s->tokens.size(), p.get(), &err, o))
      FatalF("d3d9: Create%sShader: %s (<ID>_SHADER_DUMP writes the tokens)",
             pixel ? "Pixel" : "Vertex", err.c_str());
    s->program = std::move(p);
  }
  if ((s->program->stage == hlsl::Stage::Pixel) != pixel)
    FatalF("d3d9: Create%sShader with a %s shader", pixel ? "Pixel" : "Vertex",
           pixel ? "vertex" : "pixel");
  s->id = Dev(c)->gfx->CreateShader(*s->program);
  if (shadowed && s->id) Dev(c)->gfx->SetRayShadow(s->id, shadow);
  if (reflected && s->id) Dev(c)->gfx->SetRayReflection(s->id, reflection);
  if (forwarded && s->id) Dev(c)->gfx->SetRayForwardReflection(s->id, forward);
  if (fwd_shadowed && s->id) Dev(c)->gfx->SetRayForwardShadow(s->id, fwd_shadow);
  if (denoised && s->id) Dev(c)->gfx->SetRayDenoise(s->id, denoise);
  if (volumed && s->id) Dev(c)->gfx->SetRayLightVolume(s->id, light_volume);
  if (occluded && s->id) Dev(c)->gfx->SetRayOcclusion(s->id, occlusion);
  Wr32(Arg(c, 2), com::Publish(s, ShaderVtable(pixel)));
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::CreateVertexShader", D3DDev9_CreateVertexShader, 3) {
  return CreateShader(c, false);
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::CreatePixelShader", D3DDev9_CreatePixelShader, 3) {
  return CreateShader(c, true);
}

// (Type, ppQuery): null ppQuery only asks whether the type is supported.
// EVENT is signalled at once; OCCLUSION reports every pixel visible, the
// conservative result that never culls an object (draws are not tracked).
constexpr uint32_t D3DQUERYTYPE_OCCLUSION = 9;

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::CreateQuery", D3DDev9_CreateQuery, 3) {
  uint32_t type = Arg(c, 1), out = Arg(c, 2);
  if (type != D3DQUERYTYPE_EVENT && type != D3DQUERYTYPE_OCCLUSION) {
    RECOMP_TRACE("  CreateQuery type %u: not available\n", type);
    if (out) Wr32(out, 0);
    return D3DERR_NOTAVAILABLE;
  }
  if (!out) return D3D_OK;
  auto q = std::make_shared<Query>();
  q->device = Arg(c, 0);
  q->type = type;
  Wr32(out, com::Publish(q, QueryVtable()));
  return D3D_OK;
}

// ---- IDirect3DDevice9: binding ------------------------------------------------------

// (RenderTargetIndex, pRenderTarget): setting target 0 also resets the
// viewport and scissor rectangle to the whole target.
// Copies a render target into an equally sized system-memory surface.
// GetRenderTargetData has no source rectangle or scaling: the whole surface
// is read, in its native D3D9 memory layout.
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetRenderTargetData", D3DDev9_GetRenderTargetData, 3) {
  Device* d = Dev(c);
  Surface* src = com::As<Surface>(hle::Arg(c, 1));
  Surface* dst = com::As<Surface>(hle::Arg(c, 2));
  if (!src || !dst || src->device != hle::Arg(c, 0) || dst->device != hle::Arg(c, 0) ||
      src->desc.Format != dst->desc.Format || src->desc.Width != dst->desc.Width ||
      src->desc.Height != dst->desc.Height || dst->desc.Pool != D3DPOOL_SYSTEMMEM)
    return D3DERR_INVALIDCALL;

  const gfx::Format fmt = FormatFromD3D(src->desc.Format);
  if (fmt == gfx::Format::Unknown || IsDepthFormat(fmt) || gfx::IsCompressed(fmt) ||
      !gfx::BitsPerPixel(fmt))
    return D3DERR_INVALIDCALL;

  gfx::TextureId source = 0;
  int level = 0;
  if (src->kind == Surface::Kind::BackBuffer) {
    source = 0;
  } else if (src->kind == Surface::Kind::RenderTarget) {
    source = src->tex;
  } else if (src->kind == Surface::Kind::TextureLevel && src->texture &&
             src->texture->tex && !src->texture->cube &&
             (src->texture->usage & D3DUSAGE_RENDERTARGET)) {
    source = src->texture->tex;
    level = src->level;
  } else {
    return D3DERR_INVALIDCALL;
  }

  uint32_t memory = 0, pitch = 0;
  if (dst->kind == Surface::Kind::Offscreen) {
    if (dst->locked) return D3DERR_INVALIDCALL;
    memory = dst->mem;
    pitch = dst->pitch;
  } else if (dst->kind == Surface::Kind::TextureLevel && dst->texture &&
             dst->texture->pool == D3DPOOL_SYSTEMMEM) {
    Texture::Level& l = dst->texture->At(dst->face, dst->level);
    if (l.locked) return D3DERR_INVALIDCALL;
    if (!LevelMem(*dst->texture, l)) return E_OUTOFMEMORY;
    memory = l.mem;
    pitch = l.pitch;
  } else {
    return D3DERR_INVALIDCALL;
  }
  if (!memory || !pitch) return D3DERR_INVALIDCALL;

  const gfx::Rect area{0, 0, int32_t(src->desc.Width), int32_t(src->desc.Height)};
  d->gfx->ReadBackTexture(source, level, area, GPtr(memory), pitch, fmt);
  RECOMP_TRACE("  GetRenderTargetData %ux%u fmt %X -> %08X\n", src->desc.Width,
               src->desc.Height, src->desc.Format, dst->guest);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetRenderTarget", D3DDev9_SetRenderTarget, 3) {
  Device* d = Dev(c);
  uint32_t i = Arg(c, 1), surf = Arg(c, 2);
  if (i >= 4 || (i == 0 && !surf)) return D3DERR_INVALIDCALL;
  if (surf && !com::As<Surface>(surf)) FatalF("d3d9: SetRenderTarget: %08X is not a surface", surf);
  Bind(d->render_targets[i], surf);
  if (i == 0) {
    Surface* s = d->render_targets[0].obj;
    d->viewport = {0, 0, s->desc.Width, s->desc.Height, 0.0f, 1.0f};
    d->scissor = {0, 0, LONG(s->desc.Width), LONG(s->desc.Height)};
  }
  BindTargets(*d);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetDepthStencilSurface", D3DDev9_SetDepthStencilSurface, 2) {
  Device* d = Dev(c);
  Bind(d->depth_stencil, Arg(c, 1));
  BindTargets(*d);
  return D3D_OK;
}

// (Sampler, pTexture)
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetTexture", D3DDev9_SetTexture, 3) {
  int s = SamplerIndex(Arg(c, 1));
  if (s < 0) return D3DERR_INVALIDCALL;
  const Texture* t = com::As<Texture>(Arg(c, 2));
  if (t && t->format == D3DFMT_NULL) return D3DERR_INVALIDCALL;
  Device* d = Dev(c);
  if (d->recording) {
    RecordTexture(*d, uint32_t(s), Arg(c, 2));
    return D3D_OK;
  }
  Bind(d->textures[s], Arg(c, 2));
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetTexture", D3DDev9_GetTexture, 3) {
  int s = SamplerIndex(Arg(c, 1));
  if (s < 0) return D3DERR_INVALIDCALL;
  uint32_t t = Dev(c)->textures[s].guest;
  if (t) com::AddRef(t);
  Wr32(Arg(c, 2), t);
  return D3D_OK;
}

// (StreamNumber, pStreamData, OffsetInBytes, Stride)
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetStreamSource", D3DDev9_SetStreamSource, 5) {
  uint32_t n = Arg(c, 1);
  if (n >= 16) return D3DERR_INVALIDCALL;
  Device* d = Dev(c);
  if (d->recording) {
    RecordStreamSource(*d, n, Arg(c, 2), Arg(c, 3), Arg(c, 4));
    return D3D_OK;
  }
  Device::Stream& s = d->streams[n];
  Bind(s.buffer, Arg(c, 2));
  s.offset = Arg(c, 3);
  s.stride = Arg(c, 4);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetStreamSource", D3DDev9_GetStreamSource, 5) {
  uint32_t n = Arg(c, 1);
  if (n >= 16) return D3DERR_INVALIDCALL;
  const Device::Stream& s = Dev(c)->streams[n];
  if (s.buffer.guest) com::AddRef(s.buffer.guest);
  Wr32(Arg(c, 2), s.buffer.guest);
  Wr32(Arg(c, 3), s.offset);
  Wr32(Arg(c, 4), s.stride);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetStreamSourceFreq", D3DDev9_SetStreamSourceFreq, 3) {
  uint32_t n = Arg(c, 1);
  if (n >= 16) return D3DERR_INVALIDCALL;
  Device* d = Dev(c);
  if (d->recording) {
    RecordStreamSourceFreq(*d, n, Arg(c, 2));
    return D3D_OK;
  }
  d->streams[n].freq = Arg(c, 2);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetStreamSourceFreq", D3DDev9_GetStreamSourceFreq, 3) {
  uint32_t n = Arg(c, 1);
  if (n >= 16) return D3DERR_INVALIDCALL;
  Wr32(Arg(c, 2), Dev(c)->streams[n].freq);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetIndices", D3DDev9_SetIndices, 2) {
  Device* d = Dev(c);
  if (d->recording) {
    RecordIndices(*d, Arg(c, 1));
    return D3D_OK;
  }
  Bind(d->indices, Arg(c, 1));
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetIndices", D3DDev9_GetIndices, 2) {
  uint32_t b = Dev(c)->indices.guest;
  if (b) com::AddRef(b);
  Wr32(Arg(c, 1), b);
  return D3D_OK;
}

// A declaration replaces the FVF and the other way round (SetFVF).
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetVertexDeclaration", D3DDev9_SetVertexDeclaration, 2) {
  Device* d = Dev(c);
  if (d->recording) {
    RecordVertexDeclaration(*d, Arg(c, 1));
    return D3D_OK;
  }
  Bind(d->decl, Arg(c, 1));
  d->fvf = 0;
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetVertexDeclaration", D3DDev9_GetVertexDeclaration, 2) {
  uint32_t v = Dev(c)->decl.guest;
  if (v) com::AddRef(v);
  Wr32(Arg(c, 1), v);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetVertexShader", D3DDev9_SetVertexShader, 2) {
  Device* d = Dev(c);
  if (d->recording) {
    RecordVertexShader(*d, Arg(c, 1));
    return D3D_OK;
  }
  Bind(d->vs, Arg(c, 1));
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetVertexShader", D3DDev9_GetVertexShader, 2) {
  uint32_t v = Dev(c)->vs.guest;
  if (v) com::AddRef(v);
  Wr32(Arg(c, 1), v);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetPixelShader", D3DDev9_SetPixelShader, 2) {
  Device* d = Dev(c);
  if (d->recording) {
    RecordPixelShader(*d, Arg(c, 1));
    return D3D_OK;
  }
  Bind(d->ps, Arg(c, 1));
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetPixelShader", D3DDev9_GetPixelShader, 2) {
  uint32_t v = Dev(c)->ps.guest;
  if (v) com::AddRef(v);
  Wr32(Arg(c, 1), v);
  return D3D_OK;
}

// Shader constants: (StartRegister, pConstantData, Count) in units of
// float4 / int4 / BOOL. Float NaNs are kept as 0 (DXVK's float emulation
// does the same): D3D9 hardware multiplies them by 0 to 0, while here a
// NaN reaching a pixel spreads through everything computed from it.
template <typename T, size_t N, size_t W>
uint32_t SetConstants(Ctx& c, T (&regs)[N][W]) {
  uint32_t start = Arg(c, 1), count = Arg(c, 3);
  if (start > N || count > N - start) return D3DERR_INVALIDCALL;
  if (!count) return D3D_OK;
  std::memcpy(regs[start], GPtr(Arg(c, 2)), size_t(count) * sizeof(T) * W);
  if constexpr (std::is_same_v<T, float>) {
    uint32_t* u = reinterpret_cast<uint32_t*>(regs[start]);
    for (size_t i = 0; i < size_t(count) * W; i++)
      if ((u[i] & 0x7FFFFFFFu) > 0x7F800000u) u[i] = 0;
  }
  return D3D_OK;
}
template <typename T, size_t N, size_t W>
uint32_t GetConstants(Ctx& c, T (&regs)[N][W]) {
  uint32_t start = Arg(c, 1), count = Arg(c, 3);
  if (start > N || count > N - start) return D3DERR_INVALIDCALL;
  if (!count) return D3D_OK;
  std::memcpy(GPtr(Arg(c, 2)), regs[start], size_t(count) * sizeof(T) * W);
  return D3D_OK;
}
template <size_t N>
uint32_t SetBools(Ctx& c, BOOL (&regs)[N]) {
  uint32_t start = Arg(c, 1), count = Arg(c, 3);
  if (start > N || count > N - start) return D3DERR_INVALIDCALL;
  if (!count) return D3D_OK;
  std::memcpy(&regs[start], GPtr(Arg(c, 2)), size_t(count) * sizeof(BOOL));
  return D3D_OK;
}
template <size_t N>
uint32_t GetBools(Ctx& c, BOOL (&regs)[N]) {
  uint32_t start = Arg(c, 1), count = Arg(c, 3);
  if (start > N || count > N - start) return D3DERR_INVALIDCALL;
  if (!count) return D3D_OK;
  std::memcpy(GPtr(Arg(c, 2)), &regs[start], size_t(count) * sizeof(BOOL));
  return D3D_OK;
}

bool ValidConstantRange(Ctx& c, size_t count) {
  const uint32_t start = Arg(c, 1), n = Arg(c, 3);
  return start <= count && n <= count - start;
}

HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetVertexShaderConstantF", D3DDev9_SetVertexShaderConstantF, 4) {
  Device* d = Dev(c);
  if (!ValidConstantRange(c, std::size(d->vs_f))) return D3DERR_INVALIDCALL;
  if (d->recording) {
    RecordVertexFloatConstants(*d, Arg(c, 1), Arg(c, 3), GPtr(Arg(c, 2)));
    return D3D_OK;
  }
  ++d->vs_f_version;
  return SetConstants(c, d->vs_f);
}
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetVertexShaderConstantF", D3DDev9_GetVertexShaderConstantF, 4) { return GetConstants(c, Dev(c)->vs_f); }
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetVertexShaderConstantI", D3DDev9_SetVertexShaderConstantI, 4) {
  Device* d = Dev(c);
  if (!ValidConstantRange(c, std::size(d->vs_i))) return D3DERR_INVALIDCALL;
  if (d->recording) {
    RecordVertexIntConstants(*d, Arg(c, 1), Arg(c, 3), GPtr(Arg(c, 2)));
    return D3D_OK;
  }
  ++d->vs_ib_version;
  return SetConstants(c, d->vs_i);
}
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetVertexShaderConstantI", D3DDev9_GetVertexShaderConstantI, 4) { return GetConstants(c, Dev(c)->vs_i); }
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetVertexShaderConstantB", D3DDev9_SetVertexShaderConstantB, 4) {
  Device* d = Dev(c);
  if (!ValidConstantRange(c, std::size(d->vs_b))) return D3DERR_INVALIDCALL;
  if (d->recording) {
    RecordVertexBoolConstants(*d, Arg(c, 1), Arg(c, 3), GPtr(Arg(c, 2)));
    return D3D_OK;
  }
  ++d->vs_ib_version;
  return SetBools(c, d->vs_b);
}
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetVertexShaderConstantB", D3DDev9_GetVertexShaderConstantB, 4) { return GetBools(c, Dev(c)->vs_b); }
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetPixelShaderConstantF", D3DDev9_SetPixelShaderConstantF, 4) {
  Device* d = Dev(c);
  if (!ValidConstantRange(c, std::size(d->ps_f))) return D3DERR_INVALIDCALL;
  if (d->recording) {
    RecordPixelFloatConstants(*d, Arg(c, 1), Arg(c, 3), GPtr(Arg(c, 2)));
    return D3D_OK;
  }
  ++d->ps_f_version;
  return SetConstants(c, d->ps_f);
}
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetPixelShaderConstantF", D3DDev9_GetPixelShaderConstantF, 4) { return GetConstants(c, Dev(c)->ps_f); }
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetPixelShaderConstantI", D3DDev9_SetPixelShaderConstantI, 4) {
  Device* d = Dev(c);
  if (!ValidConstantRange(c, std::size(d->ps_i))) return D3DERR_INVALIDCALL;
  if (d->recording) {
    RecordPixelIntConstants(*d, Arg(c, 1), Arg(c, 3), GPtr(Arg(c, 2)));
    return D3D_OK;
  }
  ++d->ps_ib_version;
  return SetConstants(c, d->ps_i);
}
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetPixelShaderConstantI", D3DDev9_GetPixelShaderConstantI, 4) { return GetConstants(c, Dev(c)->ps_i); }
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::SetPixelShaderConstantB", D3DDev9_SetPixelShaderConstantB, 4) {
  Device* d = Dev(c);
  if (!ValidConstantRange(c, std::size(d->ps_b))) return D3DERR_INVALIDCALL;
  if (d->recording) {
    RecordPixelBoolConstants(*d, Arg(c, 1), Arg(c, 3), GPtr(Arg(c, 2)));
    return D3D_OK;
  }
  ++d->ps_ib_version;
  return SetBools(c, d->ps_b);
}
HLE_NAMED("d3d9.dll", "IDirect3DDevice9::GetPixelShaderConstantB", D3DDev9_GetPixelShaderConstantB, 4) { return GetBools(c, Dev(c)->ps_b); }

// ---- IDirect3DSurface9 -------------------------------------------------------------

uint32_t RefTarget(uint32_t self) { return SurfaceRefTarget(self); }

HLE_NAMED("d3d9.dll", "IDirect3DSurface9::QueryInterface", D3DSurf9_QueryInterface, 3) {
  if (com::GuidEq(Arg(c, 1), kIID_IDirect3DSurface9) ||
      com::GuidEq(Arg(c, 1), kIID_IDirect3DResource9) ||
      com::GuidEq(Arg(c, 1), kIID_IUnknown)) {
    com::AddRef(RefTarget(Arg(c, 0)));
    Wr32(Arg(c, 2), Arg(c, 0));
    return D3D_OK;
  }
  Wr32(Arg(c, 2), 0);
  return com::kE_NOINTERFACE;
}
HLE_NAMED("d3d9.dll", "IDirect3DSurface9::AddRef", D3DSurf9_AddRef, 1) { return com::AddRef(RefTarget(Arg(c, 0))); }
HLE_NAMED("d3d9.dll", "IDirect3DSurface9::Release", D3DSurf9_Release, 1) { return com::Release(RefTarget(Arg(c, 0))); }
HLE_NAMED("d3d9.dll", "IDirect3DSurface9::GetDevice", D3DSurf9_GetDevice, 2) { return GetDeviceOf(c, Surf(c)->device); }
HLE_NAMED("d3d9.dll", "IDirect3DSurface9::GetType", D3DSurf9_GetType, 1) { return D3DRTYPE_SURFACE; }
HLE_NAMED("d3d9.dll", "IDirect3DSurface9::SetPriority", D3DSurf9_SetPriority, 2) { return 0; }
HLE_NAMED("d3d9.dll", "IDirect3DSurface9::GetPriority", D3DSurf9_GetPriority, 1) { return 0; }
HLE_NAMED("d3d9.dll", "IDirect3DSurface9::PreLoad", D3DSurf9_PreLoad, 1) { return 0; }

HLE_NAMED("d3d9.dll", "IDirect3DSurface9::GetDesc", D3DSurf9_GetDesc, 2) {
  *G<D3DSURFACE_DESC>(Arg(c, 1)) = Surf(c)->desc;
  return D3D_OK;
}

// (riid, ppContainer): a texture level's texture (if asked for a texture
// interface), otherwise the device.
HLE_NAMED("d3d9.dll", "IDirect3DSurface9::GetContainer", D3DSurf9_GetContainer, 3) {
  Surface* s = Surf(c);
  uint32_t riid = Arg(c, 1), out = Arg(c, 2);
  if (s->container && (com::GuidEq(riid, s->texture->cube ? kIID_IDirect3DCubeTexture9
                                                           : kIID_IDirect3DTexture9) ||
                       com::GuidEq(riid, kIID_IDirect3DBaseTexture9) ||
                       com::GuidEq(riid, kIID_IDirect3DResource9))) {
    com::AddRef(s->container);
    Wr32(out, s->container);
    return D3D_OK;
  }
  if (!s->container) {
    com::AddRef(s->device);
    Wr32(out, s->device);
    return D3D_OK;
  }
  Wr32(out, 0);
  return com::kE_NOINTERFACE;
}

// (pLockedRect, pRect, Flags)
HLE_NAMED("d3d9.dll", "IDirect3DSurface9::LockRect", D3DSurf9_LockRect, 4) {
  Surface* s = Surf(c);
  if (s->kind == Surface::Kind::TextureLevel)
    return LockLevel(*s->texture, uint32_t(s->face), uint32_t(s->level), Arg(c, 1), Arg(c, 2),
                     Arg(c, 3));
  if (s->kind != Surface::Kind::Offscreen)
    FatalF("d3d9: LockRect of a %s surface not supported",
           s->kind == Surface::Kind::BackBuffer ? "back buffer" :
           s->kind == Surface::Kind::DepthStencil ? "depth stencil" : "render target");
  if (s->locked || !s->mem || !Arg(c, 1)) return D3DERR_INVALIDCALL;
  gfx::Format f = FormatFromD3D(s->desc.Format);
  gfx::Rect r{0, 0, int32_t(s->desc.Width), int32_t(s->desc.Height)};
  if (Arg(c, 2)) r = *G<gfx::Rect>(Arg(c, 2));
  if (!LockRectValid(r, s->desc.Width, s->desc.Height, f)) return D3DERR_INVALIDCALL;
  uint32_t off = gfx::IsCompressed(f)
                     ? uint32_t(r.top / 4) * s->pitch + uint32_t(r.left / 4) * gfx::RowPitch(f, 4)
                     : uint32_t(r.top) * s->pitch + uint32_t(r.left) * gfx::BitsPerPixel(f) / 8;
  s->locked = true;
  *G<D3DLOCKED_RECT>(Arg(c, 1)) = {INT(s->pitch), s->mem + off};
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DSurface9::UnlockRect", D3DSurf9_UnlockRect, 1) {
  Surface* s = Surf(c);
  if (s->kind == Surface::Kind::TextureLevel)
    return UnlockLevel(*s->texture, uint32_t(s->face), uint32_t(s->level));
  if (s->kind != Surface::Kind::Offscreen || !s->locked) return D3DERR_INVALIDCALL;
  s->locked = false;
  return D3D_OK;
}

// ---- IDirect3DTexture9 / IDirect3DCubeTexture9 ------------------------------------------

uint32_t TextureQueryInterface(Ctx& c) {
  Texture* t = Tex(c);
  if (com::GuidEq(Arg(c, 1), kIID_IDirect3DBaseTexture9) ||
      com::GuidEq(Arg(c, 1), kIID_IDirect3DResource9)) {
    com::AddRef(Arg(c, 0));
    Wr32(Arg(c, 2), Arg(c, 0));
    return D3D_OK;
  }
  return QueryInterfaceFor(c, t->cube ? kIID_IDirect3DCubeTexture9 : kIID_IDirect3DTexture9);
}

uint32_t SetPriority(Ctx& c) {
  Texture* t = Tex(c);
  uint32_t old = t->priority;
  t->priority = Arg(c, 1);
  return old;
}

// LOD: the most detailed level used (managed textures only); bookkeeping.
uint32_t SetLOD(Ctx& c) {
  Texture* t = Tex(c);
  uint32_t old = t->lod;
  if (t->pool == D3DPOOL_MANAGED) t->lod = std::min(uint32_t(Arg(c, 1)), t->levels - 1);
  return old;
}

uint32_t GetLevelDesc(Ctx& c) {
  Texture* t = Tex(c);
  uint32_t level = Arg(c, 1);
  if (level >= t->levels) return D3DERR_INVALIDCALL;
  const Texture::Level& l = t->At(0, level);
  *G<D3DSURFACE_DESC>(Arg(c, 2)) = {t->format, D3DRTYPE_SURFACE, t->usage, t->pool, 0, 0, l.w, l.h};
  return D3D_OK;
}

// (face, level, ppSurface): GetSurfaceLevel passes face 0.
uint32_t GetSurface(Ctx& c, uint32_t face, uint32_t level, uint32_t out) {
  Texture* t = Tex(c);
  if (level >= t->levels || face >= t->Faces()) {
    Wr32(out, 0);
    return D3DERR_INVALIDCALL;
  }
  Surface& s = LevelSurface(*t, face, level);
  com::AddRef(t->guest);
  Wr32(out, s.guest);
  return D3D_OK;
}

#define D3D9_TEXTURE_METHODS(Iface, Prefix, rtype)                                    \
  HLE_NAMED("d3d9.dll", Iface "::QueryInterface", Prefix##_QueryInterface, 3) {     \
    return TextureQueryInterface(c);                                                \
  }                                                                                 \
  HLE_NAMED("d3d9.dll", Iface "::AddRef", Prefix##_AddRef, 1) { return com::AddRef(Arg(c, 0)); } \
  HLE_NAMED("d3d9.dll", Iface "::Release", Prefix##_Release, 1) { return com::Release(Arg(c, 0)); } \
  HLE_NAMED("d3d9.dll", Iface "::GetDevice", Prefix##_GetDevice, 2) { return GetDeviceOf(c, Tex(c)->device); } \
  HLE_NAMED("d3d9.dll", Iface "::GetType", Prefix##_GetType, 1) { return rtype; }     \
  HLE_NAMED("d3d9.dll", Iface "::PreLoad", Prefix##_PreLoad, 1) { return 0; }        \
  HLE_NAMED("d3d9.dll", Iface "::GetLevelCount", Prefix##_GetLevelCount, 1) { return Tex(c)->levels; } \
  HLE_NAMED("d3d9.dll", Iface "::SetPriority", Prefix##_SetPriority, 2) { return SetPriority(c); } \
  HLE_NAMED("d3d9.dll", Iface "::GetPriority", Prefix##_GetPriority, 1) { return Tex(c)->priority; } \
  HLE_NAMED("d3d9.dll", Iface "::SetLOD", Prefix##_SetLOD, 2) { return SetLOD(c); }  \
  HLE_NAMED("d3d9.dll", Iface "::GetLOD", Prefix##_GetLOD, 1) { return Tex(c)->lod; } \
  HLE_NAMED("d3d9.dll", Iface "::SetAutoGenFilterType", Prefix##_SetAutoGenFilterType, 2) { \
    Tex(c)->autogen_filter = Arg(c, 1);                                             \
    return D3D_OK;                                                                  \
  }                                                                                 \
  HLE_NAMED("d3d9.dll", Iface "::GetAutoGenFilterType", Prefix##_GetAutoGenFilterType, 1) { \
    return Tex(c)->autogen_filter;                                                  \
  }                                                                                 \
  HLE_NAMED("d3d9.dll", Iface "::GetLevelDesc", Prefix##_GetLevelDesc, 3) { return GetLevelDesc(c); }

D3D9_TEXTURE_METHODS("IDirect3DTexture9", D3DTex9, D3DRTYPE_TEXTURE)
D3D9_TEXTURE_METHODS("IDirect3DCubeTexture9", D3DCube9, D3DRTYPE_CUBETEXTURE)

HLE_NAMED("d3d9.dll", "IDirect3DTexture9::GetSurfaceLevel", D3DTex9_GetSurfaceLevel, 3) {
  return GetSurface(c, 0, Arg(c, 1), Arg(c, 2));
}

// (Level, pLockedRect, pRect, Flags)
HLE_NAMED("d3d9.dll", "IDirect3DTexture9::LockRect", D3DTex9_LockRect, 5) {
  return LockLevel(*Tex(c), 0, Arg(c, 1), Arg(c, 2), Arg(c, 3), Arg(c, 4));
}

HLE_NAMED("d3d9.dll", "IDirect3DTexture9::UnlockRect", D3DTex9_UnlockRect, 2) {
  return UnlockLevel(*Tex(c), 0, Arg(c, 1));
}

// Locks upload what they cover on unlock, so there is nothing to mark.
HLE_NAMED("d3d9.dll", "IDirect3DTexture9::AddDirtyRect", D3DTex9_AddDirtyRect, 2) { return D3D_OK; }

// (FaceType, Level, ppCubeMapSurface)
HLE_NAMED("d3d9.dll", "IDirect3DCubeTexture9::GetCubeMapSurface", D3DCube9_GetCubeMapSurface, 4) {
  return GetSurface(c, Arg(c, 1), Arg(c, 2), Arg(c, 3));
}

// (FaceType, Level, pLockedRect, pRect, Flags)
HLE_NAMED("d3d9.dll", "IDirect3DCubeTexture9::LockRect", D3DCube9_LockRect, 6) {
  return LockLevel(*Tex(c), Arg(c, 1), Arg(c, 2), Arg(c, 3), Arg(c, 4), Arg(c, 5));
}

HLE_NAMED("d3d9.dll", "IDirect3DCubeTexture9::UnlockRect", D3DCube9_UnlockRect, 3) {
  return UnlockLevel(*Tex(c), Arg(c, 1), Arg(c, 2));
}

HLE_NAMED("d3d9.dll", "IDirect3DCubeTexture9::AddDirtyRect", D3DCube9_AddDirtyRect, 3) { return D3D_OK; }

// ---- IDirect3DVertexBuffer9 / IDirect3DIndexBuffer9 ------------------------------------

uint32_t BufferQueryInterface(Ctx& c) {
  Buffer* b = Buf(c);
  if (com::GuidEq(Arg(c, 1), kIID_IDirect3DResource9)) {
    com::AddRef(Arg(c, 0));
    Wr32(Arg(c, 2), Arg(c, 0));
    return D3D_OK;
  }
  return QueryInterfaceFor(c, b->index ? kIID_IDirect3DIndexBuffer9 : kIID_IDirect3DVertexBuffer9);
}

// (OffsetToLock, SizeToLock, ppbData, Flags): a pointer into the data.
uint32_t BufferLock(Ctx& c) {
  Buffer* b = Buf(c);
  uint32_t off = Arg(c, 1), size = Arg(c, 2), flags = Arg(c, 4);
  if (off > b->length || (size && size > b->length - off)) return D3DERR_INVALIDCALL;
  Device* d = com::As<Device>(b->device);
  if (b->shared && d && d->gfx && !(flags & (D3DLOCK_READONLY | D3DLOCK_NOOVERWRITE)) &&
      b->last_use > d->gfx->CompletedSerial()) {
    const SharedHeap::Renamed n = RenameShared(d, b->mem, b->length, b->last_use,
                                               !(flags & D3DLOCK_DISCARD));
    if (n.mem) {
      if (!n.shared) {  // the process heap from now on: draws copy it
        CountBuffer(true, -int64_t(b->length));
        CountBuffer(false, b->length);
        b->shared = false;
      }
      b->mem = uint32_t(n.mem);
      b->last_use = 0;
    }
  }
  // The contents may change (gfx::VertexStream::version, BufferContents).
  if (!(flags & D3DLOCK_READONLY) && d && d->buffer_versions) b->contents.WriteLock(d->gfx->FrameSerial());
  Wr32(Arg(c, 3), b->mem + off);
  return D3D_OK;
}

// What was written since the lock is there now (BufferContents::Unlock);
// nothing to do unless a device tracks buffer contents.
uint32_t BufferUnlock(Ctx& c) {
  if (!BufferContentsTracked().load(std::memory_order_relaxed)) return D3D_OK;
  Buf(c)->contents.Unlock();
  return D3D_OK;
}

#define D3D9_BUFFER_METHODS(Iface, Prefix, is_index)                                  \
  HLE_NAMED("d3d9.dll", Iface "::QueryInterface", Prefix##_QueryInterface, 3) {     \
    return BufferQueryInterface(c);                                                 \
  }                                                                                 \
  HLE_NAMED("d3d9.dll", Iface "::AddRef", Prefix##_AddRef, 1) { return com::AddRef(Arg(c, 0)); } \
  HLE_NAMED("d3d9.dll", Iface "::Release", Prefix##_Release, 1) { return com::Release(Arg(c, 0)); } \
  HLE_NAMED("d3d9.dll", Iface "::GetDevice", Prefix##_GetDevice, 2) { return GetDeviceOf(c, Buf(c)->device); } \
  HLE_NAMED("d3d9.dll", Iface "::GetType", Prefix##_GetType, 1) {                   \
    return is_index ? D3DRTYPE_INDEXBUFFER : D3DRTYPE_VERTEXBUFFER;                 \
  }                                                                                 \
  HLE_NAMED("d3d9.dll", Iface "::PreLoad", Prefix##_PreLoad, 1) { return 0; }        \
  HLE_NAMED("d3d9.dll", Iface "::SetPriority", Prefix##_SetPriority, 2) {           \
    Buffer* b = Buf(c);                                                             \
    uint32_t old = b->priority;                                                     \
    b->priority = Arg(c, 1);                                                        \
    return old;                                                                     \
  }                                                                                 \
  HLE_NAMED("d3d9.dll", Iface "::GetPriority", Prefix##_GetPriority, 1) { return Buf(c)->priority; } \
  HLE_NAMED("d3d9.dll", Iface "::Lock", Prefix##_Lock, 5) { return BufferLock(c); }  \
  HLE_NAMED("d3d9.dll", Iface "::Unlock", Prefix##_Unlock, 1) { return BufferUnlock(c); }

D3D9_BUFFER_METHODS("IDirect3DVertexBuffer9", D3DVB9, false)
D3D9_BUFFER_METHODS("IDirect3DIndexBuffer9", D3DIB9, true)

HLE_NAMED("d3d9.dll", "IDirect3DVertexBuffer9::GetDesc", D3DVB9_GetDesc, 2) {
  Buffer* b = Buf(c);
  *G<D3DVERTEXBUFFER_DESC>(Arg(c, 1)) = {0x64 /* D3DFMT_VERTEXDATA */, D3DRTYPE_VERTEXBUFFER,
                                         b->usage, b->pool, b->length, b->fvf_or_format};
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DIndexBuffer9::GetDesc", D3DIB9_GetDesc, 2) {
  Buffer* b = Buf(c);
  *G<D3DINDEXBUFFER_DESC>(Arg(c, 1)) = {b->fvf_or_format, D3DRTYPE_INDEXBUFFER, b->usage,
                                        b->pool, b->length};
  return D3D_OK;
}

// ---- vertex declarations, shaders, queries --------------------------------------------

HLE_NAMED("d3d9.dll", "IDirect3DVertexDeclaration9::AddRef", D3DDecl9_AddRef, 1) { return com::AddRef(Arg(c, 0)); }
HLE_NAMED("d3d9.dll", "IDirect3DVertexDeclaration9::Release", D3DDecl9_Release, 1) { return com::Release(Arg(c, 0)); }

// (pElement, pNumElements): the count includes D3DDECL_END.
HLE_NAMED("d3d9.dll", "IDirect3DVertexDeclaration9::GetDeclaration", D3DDecl9_GetDeclaration, 3) {
  VertexDecl* v = Obj<VertexDecl>(c, "IDirect3DVertexDeclaration9");
  uint32_t n = uint32_t(v->elements.size());
  if (Arg(c, 1))
    std::memcpy(GPtr(Arg(c, 1)), v->elements.data(), n * sizeof(D3DVERTEXELEMENT9));
  Wr32(Arg(c, 2), n);
  return D3D_OK;
}

uint32_t GetFunction(Ctx& c, const char* iface) {
  Shader* s = Obj<Shader>(c, iface);
  uint32_t size = uint32_t(s->tokens.size() * 4);
  if (Arg(c, 1)) {
    if (Rd32(Arg(c, 2)) < size) return D3DERR_INVALIDCALL;
    std::memcpy(GPtr(Arg(c, 1)), s->tokens.data(), size);
  }
  Wr32(Arg(c, 2), size);
  return D3D_OK;
}

HLE_NAMED("d3d9.dll", "IDirect3DVertexShader9::AddRef", D3DVS9_AddRef, 1) { return com::AddRef(Arg(c, 0)); }
HLE_NAMED("d3d9.dll", "IDirect3DVertexShader9::Release", D3DVS9_Release, 1) { return com::Release(Arg(c, 0)); }
HLE_NAMED("d3d9.dll", "IDirect3DVertexShader9::GetFunction", D3DVS9_GetFunction, 3) {
  return GetFunction(c, "IDirect3DVertexShader9");
}
HLE_NAMED("d3d9.dll", "IDirect3DPixelShader9::AddRef", D3DPS9_AddRef, 1) { return com::AddRef(Arg(c, 0)); }
HLE_NAMED("d3d9.dll", "IDirect3DPixelShader9::Release", D3DPS9_Release, 1) { return com::Release(Arg(c, 0)); }
HLE_NAMED("d3d9.dll", "IDirect3DPixelShader9::GetFunction", D3DPS9_GetFunction, 3) {
  return GetFunction(c, "IDirect3DPixelShader9");
}

HLE_NAMED("d3d9.dll", "IDirect3DQuery9::AddRef", D3DQuery9_AddRef, 1) { return com::AddRef(Arg(c, 0)); }
HLE_NAMED("d3d9.dll", "IDirect3DQuery9::Release", D3DQuery9_Release, 1) { return com::Release(Arg(c, 0)); }
HLE_NAMED("d3d9.dll", "IDirect3DQuery9::GetType", D3DQuery9_GetType, 1) {
  return Obj<Query>(c, "IDirect3DQuery9")->type;
}
HLE_NAMED("d3d9.dll", "IDirect3DQuery9::GetDataSize", D3DQuery9_GetDataSize, 1) {
  return sizeof(BOOL);  // EVENT and OCCLUSION are both one DWORD
}
HLE_NAMED("d3d9.dll", "IDirect3DQuery9::Issue", D3DQuery9_Issue, 2) {
  Query* q = Obj<Query>(c, "IDirect3DQuery9");
  const uint32_t flags = Arg(c, 1);
  if (flags == D3DISSUE_BEGIN) {
    // Occlusion queries bracket a range of draws; an event query has no begin.
    if (q->type != D3DQUERYTYPE_OCCLUSION) return D3DERR_INVALIDCALL;
    q->active = true;
    return D3D_OK;
  }
  if (flags == D3DISSUE_END) {
    q->active = false;
    q->result = 1;
    if (q->type == D3DQUERYTYPE_OCCLUSION) {
      const Device* d = DeviceOf(q->device);
      const uint64_t area = uint64_t(d->viewport.Width) * d->viewport.Height;
      q->result = uint32_t(std::min<uint64_t>(area ? area : 1, UINT32_MAX));
    }
    return D3D_OK;
  }
  return D3DERR_INVALIDCALL;
}
// Compatibility fallback: results are immediately available, not actual GPU
// completion or sample counts. Zero-size calls poll without writing memory.
// Newly created queries are idle/signaled; choose deterministic initial data.
HLE_NAMED("d3d9.dll", "IDirect3DQuery9::GetData", D3DQuery9_GetData, 4) {
  Query* q = Obj<Query>(c, "IDirect3DQuery9");
  const uint32_t data = Arg(c, 1), size = Arg(c, 2), flags = Arg(c, 3);
  if (q->active || (flags & ~1u) || (size && (!data || size < sizeof(DWORD))))
    return D3DERR_INVALIDCALL;
  if (size) Wr32(data, q->result);
  return D3D_OK;
}

}  // namespace
}  // namespace recomp::hle
