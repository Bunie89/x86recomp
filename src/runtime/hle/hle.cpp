#include "runtime/hle/hle.h"
#include "runtime/platform.h"

#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <atomic>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <typeinfo>
#include <vector>

#include "runtime/hle/com.h"
#include "runtime/hle/hle_modules.h"
#include "runtime/hle/win32.h"
#include "runtime/log.h"
#include "runtime/watchdog.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace recomp::hle {

thread_local int t_hle_depth = 0;

namespace {

// Handler definitions, published once when a companion module's static
// initialisers run. Entries are immutable after publication: CallThunk
// caches a pointer to one in its slot, so replacing the value in place
// would race with every resolved call through that thunk.
detail::KeyedRegistry<Def>& Handlers() {
  static detail::KeyedRegistry<Def> r;
  return r;
}

// Real export tables of provided DLLs whose games fetch every entry point
// up front (see Exports in hle.h).
detail::DeclaredExportSet& DeclaredExports() {
  static detail::DeclaredExportSet e;
  return e;
}

detail::DataExports& DataExportTable() {
  static detail::DataExports e;
  return e;
}

const Def* FindHandler(const std::string& dll, const std::string& name) {
  return Handlers().Find({dll, name});
}

struct Slot {
  std::string dll, name;
  // nullptr: unimplemented. Set atomically: a Windows HLE module may still
  // be loaded on the first call (EnsureCompanion below).
  std::atomic<const Def*> def{nullptr};
  // DirectDraw/Direct3D 7 entry points run under one process-wide lock,
  // like DirectDraw with DDSCL_MULTITHREADED (which the game requests):
  // its worker thread uploads textures while the main thread renders,
  // and neither our ddraw state nor the d3d9 device is reentrant.
  bool graphics;
};

std::mutex g_slots_mu;  // serialises AddSlot
std::deque<Slot> g_slots;  // under g_slots_mu; stable refs

// How often an import had to go through companion loading (see
// CompanionLoadRequests). Resolved calls skip this entirely.
std::atomic<uint64_t> g_companion_load_requests{0};

// CallThunk's view of g_slots, read without a lock (it runs on every
// import call): index = (thunk - kThunkBase) / kThunkStride. AddSlot
// stores each pointer with release once its Slot is complete.
constexpr size_t kMaxSlots = kDataExportOffset / kThunkStride;
std::atomic<const Slot*> g_slot_table[kMaxSlots];

// The thunk region of this process's mode.
gaddr ThunkBase() { return g_proc->x64 ? kThunkBase64 : kThunkBase; }
gaddr ModuleRegion() { return g_proc->x64 ? kModuleRegion64 : kModuleRegion; }

gaddr AddSlot(const std::string& dll, const std::string& name) {
  std::lock_guard<std::mutex> l(g_slots_mu);
  for (size_t i = 0; i < g_slots.size(); i++)
    if (g_slots[i].dll == dll && g_slots[i].name == name)
      return ThunkBase() + uint32_t(i) * kThunkStride;
  if (g_slots.size() >= kMaxSlots) FatalF("thunk region exhausted");
  gaddr thunk = ThunkBase() + uint32_t(g_slots.size()) * kThunkStride;
  // A published definition is complete: a companion stages registration
  // until its OS load commits, so Find cannot see a module that is still
  // initializing. Seeding here also keeps a game's own static HLE handler
  // (for a DLL that also has a shared companion) from being replaced by a
  // failed companion load on its first call.
  const Def* def = FindHandler(dll, name);
  g_slots.emplace_back();
  Slot& slot = g_slots.back();
  slot.dll = dll;
  slot.name = name;
  slot.def.store(def, std::memory_order_relaxed);
  slot.graphics = dll == "ddraw.dll";
  g_slot_table[g_slots.size() - 1].store(&g_slots.back(),
                                         std::memory_order_release);
  return thunk;
}

// The guest address of a data export (allocated and initialised on first
// use), or 0 if dll!name is not one.
gaddr DataAddress(const std::string& dll, const std::string& name) {
  bool exhausted = false;
  gaddr a = 0;
  // An initializer failure is permanent for this export and reaches every
  // caller (DataExports rethrows it). Report it as a fatal error naming the
  // export instead of letting a C++ exception escape through PE binding or
  // GetProcAddress, where nothing explains which export failed.
  try {
    a = DataExportTable().Address(
        {dll, name}, ThunkBase() + kDataExportOffset,
        ThunkBase() + kThunkRegionSize - 0x1000, &exhausted);
  } catch (const std::exception& e) {
    FatalF("data export %s!%s: initialization failed: %s", dll.c_str(),
           name.c_str(), e.what());
  } catch (...) {
    FatalF("data export %s!%s: initialization failed: unknown exception",
           dll.c_str(), name.c_str());
  }
  if (exhausted) FatalF("data export region exhausted");
  return a;
}

}  // namespace

Registrar::Registrar(const char* dll, const char* name, int nargs, Fn fn, bool x64) {
  const Def def{nargs, fn, x64};
  detail::RegistrationBatch::PublishOrStage([key = detail::ExportKey{dll, name}, def] {
    if (!Handlers().Insert(key, def)) {
      const Def* old = Handlers().Find(key);
      if (old && (old->nargs != def.nargs || old->fn != def.fn || old->x64 != def.x64))
        WarnF("hle: duplicate handler %s!%s with a different definition; keeping the first\n",
              key.first.c_str(), key.second.c_str());
    }
  });
}

DataExport::DataExport(const char* dll, const char* name, uint32_t size, void (*init)(gaddr)) {
  detail::RegistrationBatch::PublishOrStage(
      [key = detail::ExportKey{dll, name}, def = detail::DataDef{size, init}] {
        DataExportTable().Add(key, def);
      });
}

Exports::Exports(const char* dll, std::initializer_list<const char*> names) {
  for (const char* n : names)
    detail::RegistrationBatch::PublishOrStage([key = detail::ExportKey{dll, n}] {
      DeclaredExports().Add(key.first, key.second);
    });
}

std::string NormaliseDll(std::string dll) {
  dll = win32::Lower(dll);
  size_t slash = dll.find_last_of("\\/");
  if (slash != std::string::npos) dll = dll.substr(slash + 1);
  if (dll.find('.') == std::string::npos) dll += ".dll";
  // The UCRT's API sets (api-ms-win-crt-runtime-l1-1-0.dll, ...) are all
  // ucrtbase.dll, as Windows' API set map resolves them.
  if (dll.rfind("api-ms-win-crt-", 0) == 0) return "ucrtbase.dll";
  return dll;
}

bool ExportRegistered(const std::string& dll, const std::string& name) {
  const std::string n = NormaliseDll(dll);
  return FindHandler(n, name) || DataExportTable().Contains({n, name}) ||
         DeclaredExports().Contains(n, name);
}

uint64_t CompanionLoadRequests() {
  return g_companion_load_requests.load(std::memory_order_relaxed);
}

gaddr ImportThunk(const std::string& dll, const std::string& name) {
  std::string n = NormaliseDll(dll);
  if (gaddr data = DataAddress(n, name)) return data;
  if (!FindHandler(n, name))
    RECOMP_TRACE("hle: import %s!%s has no handler\n", n.c_str(), name.c_str());
  return AddSlot(n, name);
}

detail::CompanionModules& Companions() {
  static detail::CompanionModules modules;
  return modules;
}

size_t CompanionWaiters(const std::string& dll) {
  const char* host = detail::CompanionHostFor(NormaliseDll(dll));
  return host ? Companions().Waiters(host) : 0;
}

size_t CompanionLoadGateWaiters() {
  return Companions().GateWaiters();
}

// Loads the HLE module beside this executable, once per host module.
// Guest DLL names that share a host module wait on the same entry. The
// result distinguishes success, failure, no companion and a re-entrant
// call from the loading thread.
detail::LoadResult EnsureCompanion(const std::string& dll, detail::LoadFailure* failure) {
#if !defined(_WIN32)
  // Elsewhere the HLE modules are linked into the game and their
  // registrars have already run; there is nothing to load.
  (void)dll;
  (void)failure;
  return detail::LoadResult::kNoCompanion;
#else
  const char* host = detail::CompanionHostFor(dll);
  if (!host) return detail::LoadResult::kNoCompanion;
  // A settled host needs no loader request at all. Resolution checks the
  // published registries first; this guards the remaining declared-export
  // path so a successfully loaded companion is not counted as a new load.
  if (Companions().State(host) == detail::LoadState::kLoaded)
    return detail::LoadResult::kLoaded;
  g_companion_load_requests.fetch_add(1, std::memory_order_relaxed);
  return Companions().Load(host, [host](detail::LoadFailure& f) {
    std::wstring exe(MAX_PATH, L'\0');
    for (;;) {
      const DWORD n = GetModuleFileNameW(nullptr, exe.data(), DWORD(exe.size()));
      if (!n) {
        f.code = GetLastError();
        f.detail = "GetModuleFileNameW failed";
        return false;
      }
      if (n < exe.size()) {
        exe.resize(n);
        break;
      }
      if (exe.size() >= 32768) {
        f.code = ERROR_INSUFFICIENT_BUFFER;
        f.detail = "executable path is too long";
        return false;
      }
      exe.resize(exe.size() * 2);
    }
    std::filesystem::path path(exe);
    path = path.parent_path() / host;
    detail::RegistrationBatch registrations;
    if (LoadLibraryW(path.c_str())) {
      registrations.Commit();
      RECOMP_TRACE("hle: loaded companion %s\n", host);
      return true;
    }
    f.code = GetLastError();
    f.detail = path.string();
    WarnF("hle: cannot load companion %s (%s), error %lu\n", host,
          f.detail.c_str(), f.code);
    return false;
  }, failure);
#endif
}

bool WriteManifest(const std::string& path, std::string& error) {
  // Only data exports present before companion loading can bind when
  // runtime maps a PE's static imports.
  const auto early_data = DataExportTable().Keys();
  std::map<detail::ExportKey, const char*> exports;
  for (const auto& dll : detail::ProvidedDlls()) {
    if (dll.host) {
      detail::LoadFailure failure;
      if (EnsureCompanion(dll.name, &failure) == detail::LoadResult::kFailed) {
        // An absent optional companion contributes no handlers. If the
        // file exists but its dependencies are broken, fail generation.
        std::error_code ec;
        if (failure.code != 126 || std::filesystem::exists(failure.detail, ec) || ec) {
          error = std::string("could not load ") + dll.host + ": " + failure.detail;
          return false;
        }
      }
    }
    exports[{dll.name, ""}] = "provided-only";
  }
  for (const auto& key : DeclaredExports().Keys()) exports[key] = "declared";
  for (const auto& key : Handlers().Keys())
    exports[key] = Handlers().Find(key)->x64 ? "handler-x86-x64" : "handler-x86";
  for (const auto& key : DataExportTable().Keys())
    exports[key] = std::find(early_data.begin(), early_data.end(), key) != early_data.end()
                       ? "data" : "companion-data";
  std::ofstream out(path, std::ios::binary);
  out << "recomp-hle-manifest\t1\n";
  for (const auto& [key, status] : exports) {
    const char* host = detail::CompanionHostFor(key.first);
    out << key.first << '\t' << key.second << '\t' << status << '\t'
        << (host ? host : "") << '\n';
  }
  out.close();
  if (out) return true;
  error = "could not write " + path;
  return false;
}

void CallThunk(Ctx& c, gaddr thunk) {
  const bool x64 = g_proc->x64;
  const gaddr off = thunk - ThunkBase();
  size_t idx = off / kThunkStride;
  const Slot* s = nullptr;
  if (off % kThunkStride == 0 && idx < kMaxSlots)
    s = g_slot_table[idx].load(std::memory_order_acquire);
  const unsigned long long ret = x64 ? Rd64(c.rsp) : Rd32(c.esp);
  if (!s)
    FatalF("call to unknown thunk %08llX (return address %08llX)",
           (unsigned long long)thunk, ret);
  const Def* def = s->def.load(std::memory_order_acquire);
  if (!def) {
    // A definition may have been published after AddSlot created this slot
    // but before its first call: use it without consulting companion
    // loading. A game's own static HLE module can implement a guest DLL that
    // also has a shared companion, and that companion may be absent or fail.
    def = FindHandler(s->dll, s->name);
    if (!def) {
      // The companion may already be loaded (d3d9.dll and d3dx9_35.dll share
      // one), or another thread may be loading it now. Wait for its
      // registration to finish, then consult the registry again.
      detail::LoadFailure failure;
      const detail::LoadResult loaded = EnsureCompanion(s->dll, &failure);
      def = FindHandler(s->dll, s->name);
      if (def) {
        const_cast<Slot*>(s)->def.store(def, std::memory_order_release);
      } else if (loaded == detail::LoadResult::kFailed) {
        const char* host = detail::CompanionHostFor(s->dll);
        FatalF("unimplemented import %s!%s called (return address %08llX): companion %s "
               "failed to load (%s, error %lu)",
               s->dll.c_str(), s->name.c_str(), ret, host ? host : "?",
               failure.detail.empty() ? "no detail" : failure.detail.c_str(),
               failure.code);
      } else if (loaded == detail::LoadResult::kInProgress) {
        const char* host = detail::CompanionHostFor(s->dll);
        FatalF("unimplemented import %s!%s called (return address %08llX): companion %s is "
               "not ready (import called during module initialization)",
               s->dll.c_str(), s->name.c_str(), ret, host ? host : "?");
      }
    } else {
      const_cast<Slot*>(s)->def.store(def, std::memory_order_release);
    }
  }
  if (!def) {
    // A COM method ("Iface::Method"): which object the call was made on.
    std::string self;
    if (!x64 && s->name.find("::") != std::string::npos) {
      uint32_t p = Rd32(c.esp + 4);
      std::shared_ptr<com::Object> o = com::Lookup(p);
      char buf[160];
      if (o) {
        const com::Object& object = *o;
        std::snprintf(buf, sizeof buf, "; this %08X: a live %s, refs %u, vtable %08X", p,
                      typeid(object).name(), o->refs.load(), Rd32(p));
      } else {
        std::snprintf(buf, sizeof buf, "; this %08X: no live HLE object (vtable %08X)", p,
                      g_proc->mem.IsCommitted(p) ? Rd32(p) : 0u);
      }
      self = buf;
    }
    FatalF("unimplemented import %s!%s called (return address %08llX)%s",
           s->dll.c_str(), s->name.c_str(), ret, self.c_str());
  }
  if (x64 && !def->x64)
    FatalF("import %s!%s called from x64 code: its handler is not audited for "
           "x64 guests (HLE64) (return address %08llX)",
           s->dll.c_str(), s->name.c_str(), ret);
  const Def& d = *def;
  // <ID>_TRACE_FILTER=mss32 (substring of "dll!name") narrows the trace.
  static const char* filter = Env("TRACE_FILTER");
  const bool trace = g_trace && (!filter || (s->dll + "!" + s->name).find(filter) !=
                                                std::string::npos);
  if (trace) {
    std::string args;
    for (int i = 0; i < std::max(d.nargs, 0) && i < 8; i++) {
      char buf[24];
      std::snprintf(buf, sizeof buf, i ? ", %llX" : "%llX", (unsigned long long)Arg(c, i));
      args += buf;
    }
    TraceF("[%04X] %s!%s(%s) from %08llX\n", CurrentThread()->tid,
           s->dll.c_str(), s->name.c_str(), args.c_str(), ret);
  }
  // For hang dumps: which import this thread is inside (innermost). A
  // guest exception's unwind (GuestResume) may leave through the handler,
  // so this is undone on the way out either way.
  struct Inside {
    const char* saved_name = t_wd_hle_name;
    uint64_t saved_ret = t_wd_hle_ret;
    Inside(const char* name, uint64_t ret) {
      t_wd_hle_name = name;
      t_wd_hle_ret = ret;
      ++t_hle_depth;
    }
    ~Inside() {
      --t_hle_depth;
      t_wd_hle_name = saved_name;
      t_wd_hle_ret = saved_ret;
    }
  };
  // <ID>_HLE_SLOW=ms: calls that took longer are logged, with the time
  // spent waiting for the graphics lock.
  static const double slow_ms = [] {
    const char* e = Env("HLE_SLOW");
    return e ? std::atof(e) : 0.0;
  }();
  uint64_t t0 = slow_ms > 0 ? platform::MonotonicNs() : 0, t_locked = t0;
  uint64_t r;
  {
    Inside inside(s->name.c_str(), ret);
    static std::recursive_mutex graphics_mu;
    std::unique_lock<std::recursive_mutex> gl;
    if (s->graphics) gl = std::unique_lock<std::recursive_mutex>(graphics_mu);
    if (t0) t_locked = platform::MonotonicNs();
    r = d.fn(c);
  }
  if (t0) {
    const uint64_t t1 = platform::MonotonicNs();
    if (double(t1 - t0) / 1e6 > slow_ms)
      std::fprintf(stderr, "slow: thread %04X %s %.1f ms (graphics lock wait %.1f ms) from %08llX\n",
                   CurrentThread()->tid, s->name.c_str(), double(t1 - t0) / 1e6,
                   double(t_locked - t0) / 1e6, ret);
  }
  if (trace) TraceF("[%04X]   -> %llX\n", CurrentThread()->tid, (unsigned long long)r);
  if (x64) {
    c.rax = r;
    c.rsp += 8;  // the caller pops its own arguments
  } else {
    c.eax = uint32_t(r);
    c.esp += 4 + (d.nargs > 0 ? 4 * uint32_t(d.nargs) : 0);
  }
}

gaddr ModuleHandle(const std::string& dll) {
  std::string n = NormaliseDll(dll);
  const auto& provided = detail::ProvidedDlls();
  const size_t slots = kModuleRegionSize / 0x10000;
  if (provided.size() > slots)
    FatalF("provided DLL table has %zu entries; the module region holds %zu",
           provided.size(), slots);
  for (size_t i = 0; i < provided.size(); i++)
    if (n == provided[i].name) return ModuleRegion() + gaddr(i) * 0x10000;
  return 0;
}

gaddr ProcAddress(gaddr hmodule, const std::string& name) {
  const auto& provided = detail::ProvidedDlls();
  const gaddr region = ModuleRegion();
  const gaddr offset = hmodule - region;
  if (hmodule < region || offset % 0x10000 != 0 ||
      offset / 0x10000 >= provided.size())
    return 0;
  const std::string& dll = provided[size_t(offset / 0x10000)].name;

  // Published definitions are complete even if a companion failed or is
  // still loading: a game may provide its own static handler for a DLL that
  // also has a shared companion. Such a definition must not trigger another
  // loader request. Check data first because a data import binds to its
  // guest address, not a thunk.
  if (gaddr data = DataAddress(dll, name)) return data;
  if (FindHandler(dll, name)) return AddSlot(dll, name);

  // A declared export is only an advertisement: the declaration may come
  // from a static table while a companion supplies the real implementation.
  // Do not let it prevent the load. If the DLL has no companion, there is
  // nothing to load and the declaration is enough for GetProcAddress.
  const bool declared = DeclaredExports().Contains(dll, name);
  detail::LoadFailure failure;
  detail::LoadResult loaded = detail::LoadResult::kNoCompanion;
  if (detail::CompanionHostFor(dll)) {
    loaded = EnsureCompanion(dll, &failure);
    // Recheck everything after the load: the companion may have published a
    // handler, a data export or the declaration itself.
    if (gaddr data = DataAddress(dll, name)) return data;
    if (FindHandler(dll, name)) return AddSlot(dll, name);
    if (declared || DeclaredExports().Contains(dll, name))
      return AddSlot(dll, name);  // a real export; fatal if ever called
  } else if (declared) {
    return AddSlot(dll, name);  // a real export; fatal if ever called
  }

  if (loaded == detail::LoadResult::kFailed) {
    const char* host = detail::CompanionHostFor(dll);
    WarnF("GetProcAddress(%s, %s): companion %s failed to load (%s, error %lu), "
          "returning NULL\n",
          dll.c_str(), name.c_str(), host ? host : "?",
          failure.detail.empty() ? "no detail" : failure.detail.c_str(), failure.code);
  } else if (loaded == detail::LoadResult::kInProgress) {
    WarnF("GetProcAddress(%s, %s): companion not ready during module initialization, returning NULL\n",
          dll.c_str(), name.c_str());
  } else {
    WarnF("GetProcAddress(%s, %s): not implemented, returning NULL\n",
          dll.c_str(), name.c_str());
  }
  return 0;
}

gaddr ThunkFor(const std::string& dll, const std::string& name) {
  return AddSlot(dll, name);
}

// TEB LastErrorValue: +0x34 (32-bit), +0x68 (x64).
void SetLastError(uint32_t e) {
  Wr32(CurrentThread()->teb + (g_proc->x64 ? 0x68 : 0x34), e);
}

uint32_t CopyOut(gaddr buf, uint32_t size, const std::string& s) {
  if (s.size() + 1 > size) return uint32_t(s.size() + 1);
  PutStr(buf, s);
  return uint32_t(s.size());
}

uint32_t PutCounted(gaddr buf, uint32_t cap, const std::string& s, bool wide) {
  if (!cap) return uint32_t(s.size() + 1);
  if (s.size() + 1 > cap) {
    SetLastError(win32::kErrorInsufficientBuffer);
    return 0;
  }
  if (wide)
    PutWStr(buf, s);
  else
    PutStr(buf, s);
  return uint32_t(s.size() + 1);
}

}  // namespace recomp::hle
