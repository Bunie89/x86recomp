#pragma once
// Thread-safe state behind HLE import resolution: host companion loading,
// handler/data definitions and declared export tables.
//
// This is header-only so tests exercise exactly the classes the runtime
// uses. Nothing here touches guest memory; hle.cpp supplies the addresses
// and the Windows loader call.
//
// Locking rules:
//   - No registry lock is held across LoadLibraryW. A companion DLL's
//     static initialisers call Registrar/DataExport/Exports, which take
//     those locks; holding one while loading would deadlock under the
//     Windows loader lock.
//   - A dedicated load gate serializes managed OS loads and publication.
//     No per-entry or registry lock spans the loader call. A loader
//     callback cannot wait for or initiate an unsettled load.
//   - Constructor registrations are staged until a successful OS load.
//   - Published definitions are immutable and are never erased, so a
//     pointer returned by Find stays valid for the process lifetime.
//   - Lock order is outer container -> per-entry (CompanionModules,
//     DataExports). Registries are leaves.

#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace recomp::hle::detail {

using ExportKey = std::pair<std::string, std::string>;

// The host module that provides a guest DLL's handlers, if any. Several
// guest names may share one host module (d3d9 and d3dx9_35 are the same
// implementation library). The argument is already normalised by
// NormaliseDll; this table's keys are lower case.
inline const char* CompanionHostFor(const std::string& dll) {
  static const std::map<std::string, const char*> hosts = {
      {"wmvcore.dll", "librecomp_wmvcore.dll"},
      {"binkw32.dll", "librecomp_bink.dll"},
      {"mss32.dll", "librecomp_mss32.dll"},
      {"dsound.dll", "librecomp_dsound.dll"},
      {"d3d9.dll", "librecomp_d3d9.dll"},
      {"d3dx9_35.dll", "librecomp_d3d9.dll"},
      {"d3dx9_42.dll", "librecomp_d3d9.dll"},
      {"d3d8.dll", "librecomp_d3d8.dll"},
      {"ddraw.dll", "librecomp_d3d7.dll"},
      {"opengl32.dll", "librecomp_opengl.dll"},
      {"xinput1_3.dll", "librecomp_xinput.dll"},
      {"xinput1_4.dll", "librecomp_xinput.dll"},
      {"xinput9_1_0.dll", "librecomp_xinput.dll"},
      {"dinput8.dll", "librecomp_dinput8.dll"},
      {"ucrtbase.dll", "librecomp_ucrt.dll"},
      {"msvcp140.dll", "librecomp_ucrt.dll"},
      {"vcruntime140.dll", "librecomp_ucrt.dll"},
      {"dbghelp.dll", "librecomp_dbghelp.dll"},
      {"xlive.dll", "librecomp_xlive.dll"},
      {"sdl2.dll", "librecomp_sdl2.dll"},
      {"galaxy64.dll", "librecomp_online.dll"},
  };
  auto it = hosts.find(dll);
  return it == hosts.end() ? nullptr : it->second;
}

enum class LoadState {
  kUnloaded,
  kLoading,
  kLoaded,
  kFailed,
};

enum class LoadResult {
  kLoaded,
  kFailed,
  kNoCompanion,
  kInProgress,  // a loader callback must not initiate or wait for another load
};

struct LoadFailure {
  unsigned long code = 0;
  std::string detail;
};

inline bool Callable(LoadResult result) {
  return result == LoadResult::kLoaded || result == LoadResult::kNoCompanion;
}

// Static initializers run on the LoadLibrary caller's thread. Stage their
// registry insertions until the OS reports success (including dependencies).
// Startup/static-linked registrations outside a managed load publish as before.
class RegistrationBatch {
 public:
  RegistrationBatch() : previous_(current_) { current_ = this; }
  RegistrationBatch(const RegistrationBatch&) = delete;
  RegistrationBatch& operator=(const RegistrationBatch&) = delete;
  ~RegistrationBatch() { current_ = previous_; }

  static void PublishOrStage(std::function<void()> publish) {
    if (current_) current_->pending_.push_back(std::move(publish));
    else publish();
  }

  // Called only after LoadLibrary returns a live, retained module handle.
  void Commit() {
    current_ = previous_;
    for (auto& publish : pending_) publish();
    pending_.clear();
  }

 private:
  inline static thread_local RegistrationBatch* current_ = nullptr;
  RegistrationBatch* previous_;
  std::vector<std::function<void()>> pending_;
};

// One load state per host module, shared by every guest DLL name that maps
// to it. The loader is called exactly once on success or failure; callers
// that arrive while it runs wait for registration to finish before they
// search the handler registry.
class CompanionModules {
 public:
  using Loader = std::function<bool(LoadFailure&)>;

  LoadResult Load(const std::string& host, const Loader& loader,
                  LoadFailure* failure = nullptr) {
    Entry* entry = EntryFor(host);
    std::unique_lock<std::mutex> lock(entry->mu);
    for (;;) {
      switch (entry->state) {
        case LoadState::kLoaded:
          return LoadResult::kLoaded;
        case LoadState::kFailed:
          if (failure) *failure = entry->failure;
          return LoadResult::kFailed;
        case LoadState::kUnloaded:
          // Loading another DLL from a static initializer is unsupported.
          if (inside_loader_) return LoadResult::kInProgress;
          entry->state = LoadState::kLoading;
          entry->owner = std::this_thread::get_id();
          break;
        case LoadState::kLoading:
          // A different thread could be waiting for the OS loader lock
          // that this initializer holds. Refuse all unsettled nested loads.
          if (inside_loader_ || entry->owner == std::this_thread::get_id())
            return LoadResult::kInProgress;
          entry->waiters++;
          entry->cv.wait(lock,
                         [entry] { return entry->state != LoadState::kLoading; });
          entry->waiters--;
          continue;
      }
      break;
    }
    lock.unlock();

    LoadFailure load_failure;
    bool ok = false;
    try {
      struct LoaderScope {
        LoaderScope() { inside_loader_ = true; }
        ~LoaderScope() { inside_loader_ = false; }
      } scope;
      // Serialize managed OS loads and registration publication, including
      // implicit dependencies. No registry or entry lock is held. Nested
      // unsettled requests return above before acquiring this gate.
      std::lock_guard<std::mutex> load_gate(load_gate_);
      ok = loader(load_failure);
    } catch (const std::exception& e) {
      // Diagnostics must not prevent the terminal state from being set
      // if the loader itself threw due to allocation failure.
      try { load_failure.detail = std::string("loader threw: ") + e.what(); }
      catch (...) {}
    } catch (...) {
      try { load_failure.detail = "loader threw an unknown exception"; }
      catch (...) {}
    }

    lock.lock();
    entry->state = ok ? LoadState::kLoaded : LoadState::kFailed;
    entry->failure = std::move(load_failure);
    entry->owner = std::thread::id{};
    lock.unlock();
    entry->cv.notify_all();
    if (!ok && failure) *failure = entry->failure;
    return ok ? LoadResult::kLoaded : LoadResult::kFailed;
  }

  LoadState State(const std::string& host) const {
    std::lock_guard<std::mutex> outer(mu_);
    auto it = entries_.find(host);
    if (it == entries_.end()) return LoadState::kUnloaded;
    std::lock_guard<std::mutex> inner(it->second->mu);
    return it->second->state;
  }

  // Number of callers waiting for this host's loader to finish. Used by
  // the concurrency test to prove they really waited; also useful in a
  // hang dump.
  size_t Waiters(const std::string& host) const {
    std::lock_guard<std::mutex> outer(mu_);
    auto it = entries_.find(host);
    if (it == entries_.end()) return 0;
    std::lock_guard<std::mutex> inner(it->second->mu);
    return it->second->waiters;
  }

 private:
  struct Entry {
    mutable std::mutex mu;
    std::condition_variable cv;
    LoadState state = LoadState::kUnloaded;
    std::thread::id owner;
    size_t waiters = 0;
    LoadFailure failure;
  };

  Entry* EntryFor(const std::string& host) {
    std::lock_guard<std::mutex> lock(mu_);
    auto& entry = entries_[host];
    if (!entry) entry = std::make_unique<Entry>();
    return entry.get();
  }

  inline static thread_local bool inside_loader_ = false;
  std::mutex load_gate_;
  mutable std::mutex mu_;
  std::map<std::string, std::unique_ptr<Entry>> entries_;
};

// A definition table whose entries are published once and never changed.
// Find may return a pointer after releasing the lock: map nodes are
// stable and no operation erases or assigns an existing value, so the
// pointer and its contents remain valid for the process lifetime.
//
// A plain mutex, not std::shared_mutex: the MinGW/UCRT winpthreads rwlock
// deadlocks with mixed readers and writers (hle_modules_test reproduces it
// within minutes, and a minimal map test within seconds), while these
// registries are not on the resolved-call fast path.
template <typename T>
class KeyedRegistry {
 public:
  // False if the key was already present; the first definition wins.
  bool Insert(ExportKey key, T value) {
    std::lock_guard<std::mutex> lock(mu_);
    auto [it, inserted] = values_.try_emplace(std::move(key), std::move(value));
    (void)it;
    return inserted;
  }

  const T* Find(const ExportKey& key) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = values_.find(key);
    return it == values_.end() ? nullptr : &it->second;
  }

  bool Contains(const ExportKey& key) const { return Find(key) != nullptr; }

  size_t Size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return values_.size();
  }

 private:
  mutable std::mutex mu_;
  std::map<ExportKey, T> values_;
};

// The advertised export tables of provided DLLs, for games that resolve
// every entry point up front. Uses the same mutex choice as KeyedRegistry.
class DeclaredExportSet {
 public:
  void Add(const std::string& dll, const std::string& name) {
    std::lock_guard<std::mutex> lock(mu_);
    names_[dll].insert(name);
  }

  bool Contains(const std::string& dll, const std::string& name) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = names_.find(dll);
    return it != names_.end() && it->second.count(name) != 0;
  }

 private:
  mutable std::mutex mu_;
  std::map<std::string, std::set<std::string>> names_;
};

struct DataDef {
  uint32_t size = 0;
  void (*init)(uint64_t) = nullptr;
};

// Guest addresses for data exports, allocated on first use. Two callers
// asking for the same export get the same address; its init runs once and
// completes before either returns. Init runs without the allocation lock,
// so it may ask for another data export (or even this one, which returns
// the address being initialised rather than deadlocking).
class DataExports {
 public:
  void Add(const ExportKey& key, DataDef def) { definitions_.Insert(key, def); }

  bool Contains(const ExportKey& key) const { return definitions_.Contains(key); }

  // 0 means "not a data export" or "region exhausted"; `exhausted`
  // distinguishes them. `limit` is one past the last usable byte.
  uint64_t Address(const ExportKey& key, uint64_t base, uint64_t limit,
                   bool* exhausted = nullptr) {
    if (exhausted) *exhausted = false;
    const DataDef* def = definitions_.Find(key);
    if (!def) return 0;

    std::unique_lock<std::mutex> lock(mu_);
    auto it = placements_.find(key);
    if (it != placements_.end()) {
      Placement& p = it->second;
      if (!p.complete) {
        if (p.owner == std::this_thread::get_id()) return p.address;
        // An initializer cannot wait for a different thread's initializer:
        // their dependencies can be cyclic. Fail instead of deadlocking.
        if (inside_initializer_)
          throw std::runtime_error("cross-thread data export initialization dependency");
        p.waiters++;
        cv_.wait(lock, [&p] { return p.complete; });
        p.waiters--;
      }
      if (p.failure) std::rethrow_exception(p.failure);
      return p.address;
    }

    if (!next_) next_ = base;
    const uint64_t address = next_;
    const uint64_t bytes = def->size ? def->size : 1;
    if (address > limit || bytes > limit - address) {
      if (exhausted) *exhausted = true;
      return 0;
    }
    const uint64_t raw_end = address + bytes;
    const uint64_t end = (raw_end + 15) & ~uint64_t(15);
    if (raw_end < address || end < raw_end || end > limit) {
      if (exhausted) *exhausted = true;
      return 0;
    }
    next_ = end;

    Placement& p = placements_[key];
    p.address = address;
    p.owner = std::this_thread::get_id();
    lock.unlock();
    std::exception_ptr init_failure;
    try {
      struct InitScope {
        bool previous = inside_initializer_;
        InitScope() { inside_initializer_ = true; }
        ~InitScope() { inside_initializer_ = previous; }
      } scope;
      if (def->init) def->init(address);
    } catch (...) {
      init_failure = std::current_exception();
    }
    lock.lock();
    p.failure = init_failure;
    p.complete = true;
    p.owner = std::thread::id{};
    lock.unlock();
    cv_.notify_all();
    // A failure is permanent for this placement. Every caller observes
    // the same exception; nobody receives a partially initialized address.
    if (init_failure) std::rethrow_exception(init_failure);
    return address;
  }

  // For the concurrency test and hang diagnostics.
  size_t Waiters(const ExportKey& key) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = placements_.find(key);
    return it == placements_.end() ? 0 : it->second.waiters;
  }

 private:
  struct Placement {
    uint64_t address = 0;
    bool complete = false;
    std::exception_ptr failure;
    std::thread::id owner;
    size_t waiters = 0;
  };

  inline static thread_local bool inside_initializer_ = false;
  KeyedRegistry<DataDef> definitions_;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::map<ExportKey, Placement> placements_;
  uint64_t next_ = 0;
};

}  // namespace recomp::hle::detail
