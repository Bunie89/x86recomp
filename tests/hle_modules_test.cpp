// HLE companion loading and registry concurrency (runtime/hle/hle_modules.h):
// one load per host module, callers wait for registration, failures are
// remembered, a re-entrant load reports progress instead of deadlocking,
// handler pointers stay valid while another module initialises, and the
// handler/declared/data registries survive concurrent readers and writers.
//
// The loader and init callbacks are controlled by gates, not timing: the
// tests hold a loader or init inside a known state until every competing
// caller has reached the wait, then release it.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "runtime/hle/hle_modules.h"

namespace {

using recomp::hle::detail::CompanionHostFor;
using recomp::hle::detail::CompanionModules;
using recomp::hle::detail::DataDef;
using recomp::hle::detail::DataExports;
using recomp::hle::detail::DeclaredExportSet;
using recomp::hle::detail::KeyedRegistry;
using recomp::hle::detail::LoadFailure;
using recomp::hle::detail::LoadResult;
using recomp::hle::detail::LoadState;
using recomp::hle::detail::ProvidedDlls;

int g_failures = 0;

void Check(bool ok, const char* what) {
  if (!ok) {
    std::printf("FAIL: %s\n", what);
    g_failures++;
  }
}

class Gate {
 public:
  void Wait() {
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait(lock, [this] { return open_; });
  }
  void Open() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      open_ = true;
    }
    cv_.notify_all();
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool open_ = false;
};

bool WaitFor(const std::function<bool()>& predicate, int timeout_ms = 5000) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms);
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::yield();
  }
  return true;
}

struct TestDef {
  int nargs = 0;
};

// DataDef::init is a plain function pointer (as in the runtime), so the
// data-export test keeps its hooks here rather than in a capturing lambda.
DataExports* g_data_for_init = nullptr;
std::atomic<int>* g_init_calls = nullptr;
std::atomic<int>* g_init_reentries = nullptr;
Gate* g_init_entered = nullptr;
Gate* g_release_init = nullptr;
uint64_t g_reentrant_address = 0;

void InitB(uint64_t) {
  ++*g_init_calls;
  g_init_entered->Open();
  g_release_init->Wait();
}

void InitC(uint64_t address) {
  g_reentrant_address =
      g_data_for_init->Address({"data.dll", "C"}, 0x1000, 0x10000);
  if (g_reentrant_address == address) ++*g_init_reentries;
}

void TestProvidedDlls() {
  const auto& provided = ProvidedDlls();
  Check(provided.size() >= 20, "the provided DLL table keeps the original names");
  Check(provided.size() <= 64, "the provided DLL table fits the module region");
  std::set<std::string> names;
  for (const auto& dll : provided) {
    const std::string name = dll.name;
    const bool normalized =
        std::all_of(name.begin(), name.end(), [](unsigned char c) {
          return std::islower(c) || std::isdigit(c) || c == '.' || c == '_';
        }) &&
        name.ends_with(".dll");
    if (!normalized) {
      std::printf("FAIL: provided DLL name is not normalized: %s\n", dll.name);
      ++g_failures;
    }
    if (!names.insert(name).second) {
      std::printf("FAIL: duplicate provided DLL name: %s\n", dll.name);
      ++g_failures;
    }
    if (dll.host) {
      const std::string host = dll.host;
      Check(host.starts_with("librecomp_") && host.ends_with(".dll"),
            "companion host names are binary names");
      Check(CompanionHostFor(name) == dll.host,
            "guest DLL maps back to its companion host");
    } else {
      Check(CompanionHostFor(name) == nullptr,
            "runtime-only DLL has no companion mapping");
    }
  }
  // Pseudo handles are the table index, so the original twenty names must
  // stay in place.
  Check(std::string(provided[0].name) == "kernel32.dll",
        "kernel32 keeps the first module handle");
  Check(std::string(provided[19].name) == "xinput1_3.dll",
        "the original twenty names keep their handles");
  for (const char* name :
       {"d3d8.dll", "dinput.dll", "dinput8.dll", "dsound.dll", "xlive.dll", "xinput1_4.dll",
        "xinput9_1_0.dll", "ucrtbase.dll", "msvcp140.dll", "vcruntime140.dll",
        "ws2_32.dll", "shell32.dll", "shlwapi.dll", "wininet.dll", "wintrust.dll",
        "crypt32.dll", "powrprof.dll", "oleaut32.dll", "vcruntime140_1.dll",
        "wmvcore.dll", "sdl2.dll", "galaxy64.dll"})
    Check(names.count(name) == 1, "the audited DLL is in the provided table");
  Check(CompanionHostFor("not-a-real.dll") == nullptr,
        "unknown DLLs have no companion");
}

void TestCompanionMapping() {
  const char* d3d9 = CompanionHostFor("d3d9.dll");
  const char* d3dx35 = CompanionHostFor("d3dx9_35.dll");
  const char* d3dx42 = CompanionHostFor("d3dx9_42.dll");
  Check(d3d9 && d3dx35 && d3dx42, "D3D9 guest names have a companion");
  Check(d3d9 && d3dx35 && d3dx42 && std::string(d3d9) == d3dx35 &&
            std::string(d3d9) == d3dx42,
        "d3d9/d3dx9_35/d3dx9_42 share one host companion");
  const char* xinput3 = CompanionHostFor("xinput1_3.dll");
  const char* xinput4 = CompanionHostFor("xinput1_4.dll");
  Check(xinput3 && xinput4 && std::string(xinput3) == xinput4,
        "XInput guest names share one host companion");
  const char* ucrt = CompanionHostFor("ucrtbase.dll");
  const char* vcruntime = CompanionHostFor("vcruntime140.dll");
  Check(ucrt && vcruntime && std::string(ucrt) == vcruntime,
        "UCRT guest names share one host companion");
  Check(CompanionHostFor("kernel32.dll") == nullptr,
        "in-runtime DLLs have no companion");
  Check(CompanionHostFor("not-a-real.dll") == nullptr,
        "unknown DLLs have no companion");
}

void TestConcurrentLoad() {
  CompanionModules modules;
  KeyedRegistry<TestDef> handlers;
  const std::string host = "librecomp_hle_test_shared.dll";
  constexpr int kThreads = 8;

  std::atomic<int> loader_calls{0};
  std::atomic<int> ready{0};
  std::atomic<int> loaded{0};
  std::atomic<int> bad{0};
  Gate start, loader_entered, release_loader;

  auto loader = [&](LoadFailure&) {
    ++loader_calls;
    loader_entered.Open();
    release_loader.Wait();
    handlers.Insert({"hletest.dll", "Probe"}, TestDef{7});
    return true;
  };

  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; i++) {
    threads.emplace_back([&] {
      ++ready;
      start.Wait();
      LoadFailure failure;
      if (modules.Load(host, loader, &failure) == LoadResult::kLoaded)
        ++loaded;
      else
        ++bad;
    });
  }
  Check(WaitFor([&] { return ready == kThreads; }), "all loader threads started");
  start.Open();
  Check(WaitFor([&] { return modules.State(host) == LoadState::kLoading; }),
        "one thread is inside the companion loader");
  Check(WaitFor([&] { return modules.Waiters(host) == kThreads - 1; }),
        "every other caller waits for registration");
  Check(loader_calls == 1, "the loader runs once while others wait");
  Check(handlers.Find({"hletest.dll", "Probe"}) == nullptr,
        "handler is not published before registration finishes");
  release_loader.Open();
  for (std::thread& thread : threads) thread.join();

  Check(loader_calls == 1, "one load for concurrent callers");
  Check(loaded == kThreads && bad == 0, "all callers observe the loaded module");
  Check(modules.State(host) == LoadState::kLoaded, "module state is loaded");
  Check(modules.Waiters(host) == 0, "no waiters remain");
  const TestDef* def = handlers.Find({"hletest.dll", "Probe"});
  Check(def && def->nargs == 7, "handler registration is visible after the load");

  for (int i = 0; i < 1000; i++) modules.Load(host, loader);
  Check(loader_calls == 1, "resolved imports do not load the module again");
}

void TestSharedCompanionNames() {
  CompanionModules modules;
  const char* d3d9 = CompanionHostFor("d3d9.dll");
  const char* d3dx35 = CompanionHostFor("d3dx9_35.dll");
  Check(d3d9 && d3dx35 && std::string(d3d9) == d3dx35,
        "shared host mapping is usable by the state machine");
  if (!d3d9 || !d3dx35) return;

  const std::string host = d3d9;
  std::atomic<int> loader_calls{0};
  std::atomic<int> ready{0};
  std::atomic<int> loaded{0};
  std::atomic<int> bad{0};
  Gate start, release_loader;

  auto loader = [&](LoadFailure&) {
    ++loader_calls;
    release_loader.Wait();
    return true;
  };

  // Alternate the two guest names, as two game threads importing through
  // d3d9.dll and d3dx9_35.dll would.
  std::vector<std::thread> threads;
  for (int i = 0; i < 8; i++) {
    const char* guest = (i & 1) ? "d3dx9_35.dll" : "d3d9.dll";
    threads.emplace_back([&, guest] {
      ++ready;
      start.Wait();
      LoadFailure failure;
      const char* mapped = CompanionHostFor(guest);
      if (mapped &&
          modules.Load(mapped, loader, &failure) == LoadResult::kLoaded)
        ++loaded;
      else
        ++bad;
    });
  }
  Check(WaitFor([&] { return ready == 8; }), "shared-companion threads started");
  start.Open();
  Check(WaitFor([&] { return modules.Waiters(host) == 7; }),
        "both guest names wait on the same host entry");
  Check(loader_calls == 1, "one host module load for both guest names");
  release_loader.Open();
  for (std::thread& thread : threads) thread.join();
  Check(loaded == 8 && bad == 0, "both guest names observe the loaded host");
}

void TestFailedLoad() {
  CompanionModules modules;
  const std::string host = "librecomp_hle_test_missing.dll";
  constexpr int kThreads = 6;

  std::atomic<int> loader_calls{0};
  std::atomic<int> ready{0};
  std::atomic<int> failed{0};
  std::atomic<int> bad{0};
  Gate start, loader_entered, release_loader;

  auto loader = [&](LoadFailure& failure) {
    ++loader_calls;
    loader_entered.Open();
    release_loader.Wait();
    failure.code = 1234;
    failure.detail = "test module is missing";
    return false;
  };

  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; i++) {
    threads.emplace_back([&] {
      ++ready;
      start.Wait();
      LoadFailure failure;
      const LoadResult result = modules.Load(host, loader, &failure);
      if (result == LoadResult::kFailed && failure.code == 1234 &&
          failure.detail == "test module is missing")
        ++failed;
      else
        ++bad;
    });
  }
  Check(WaitFor([&] { return ready == kThreads; }), "failure threads started");
  start.Open();
  Check(WaitFor([&] { return modules.Waiters(host) == kThreads - 1; }),
        "callers wait while a failing load runs");
  release_loader.Open();
  for (std::thread& thread : threads) thread.join();
  Check(loader_calls == 1, "a failed module is loaded only once");
  Check(failed == kThreads && bad == 0, "every caller sees the same failure");
  Check(modules.State(host) == LoadState::kFailed, "module state is failed");

  LoadFailure again;
  Check(modules.Load(host, loader, &again) == LoadResult::kFailed,
        "a failed module stays failed");
  Check(again.code == 1234 && again.detail == "test module is missing",
        "the stored failure is reported again");
  Check(loader_calls == 1, "a failed module is not retried");
}

void TestReentrantLoad() {
  CompanionModules modules;
  std::atomic<int> outer_calls{0};
  std::atomic<int> inner_calls{0};
  std::atomic<int> same_calls{0};

  std::function<bool(LoadFailure&)> outer_loader;
  auto inner_loader = [&](LoadFailure&) {
    ++inner_calls;
    return true;
  };
  outer_loader = [&](LoadFailure&) {
    ++outer_calls;
    // A new companion must not be loaded under the OS loader lock.
    Check(modules.Load("librecomp_hle_test_inner.dll", inner_loader) ==
              LoadResult::kInProgress,
          "nested load of another companion is refused");
    // Asking for the module that is currently initialising must report
    // progress, not wait for itself.
    ++same_calls;
    Check(modules.Load("librecomp_hle_test_outer.dll", outer_loader) ==
              LoadResult::kInProgress,
          "re-entrant load of the same companion reports progress");
    return true;
  };

  Check(modules.Load("librecomp_hle_test_outer.dll", outer_loader) ==
            LoadResult::kLoaded,
        "outer companion loads after the re-entrant probe");
  Check(outer_calls == 1 && inner_calls == 0 && same_calls == 1,
        "a re-entrant probe does not run another loader");
  Check(modules.Load("librecomp_hle_test_inner.dll", inner_loader) ==
            LoadResult::kLoaded,
        "the deferred module can be loaded normally later");
  Check(modules.State("librecomp_hle_test_outer.dll") == LoadState::kLoaded,
        "outer module is loaded");
  Check(modules.State("librecomp_hle_test_inner.dll") == LoadState::kLoaded,
        "nested module is loaded");
}

void TestPublicationAndFailedLoad() {
  using recomp::hle::detail::RegistrationBatch;
  using recomp::hle::detail::Callable;
  CompanionModules modules;
  KeyedRegistry<TestDef> handlers;
  DeclaredExportSet exports;
  DataExports data;
  Gate staged, finish;
  std::atomic<int> bad{0};
  std::thread first([&] {
    const auto result = modules.Load("bad.dll", [&](LoadFailure&) {
      RegistrationBatch batch;
      RegistrationBatch::PublishOrStage([&] {
        handlers.Insert({"alias.dll", "Early"}, TestDef{99});
      });
      RegistrationBatch::PublishOrStage([&] { exports.Add("alias.dll", "Early"); });
      RegistrationBatch::PublishOrStage([&] {
        data.Add({"alias.dll", "Data"}, DataDef{16, nullptr});
      });
      staged.Open();
      finish.Wait();
      return false; // OS load failed; destroy the pending registrations
    });
    if (Callable(result)) ++bad;
  });
  staged.Wait();
  Check(!handlers.Find({"alias.dll", "Early"}) &&
        !exports.Contains("alias.dll", "Early") &&
        !data.Contains({"alias.dll", "Data"}),
        "early registrations are not visible before module initialization");
  std::thread waiter([&] {
    const auto result = modules.Load("bad.dll", [&](LoadFailure&) {
      ++bad;
      return true;
    });
    if (Callable(result) || handlers.Find({"alias.dll", "Early"})) ++bad;
  });
  Check(WaitFor([&] { return modules.Waiters("bad.dll") == 1; }),
        "failed-load caller waits for completion");
  finish.Open();
  first.join();
  waiter.join();
  Check(bad == 0 && !handlers.Find({"alias.dll", "Early"}) &&
        !exports.Contains("alias.dll", "Early") &&
        !data.Contains({"alias.dll", "Data"}),
        "failed load publishes no handler, declared or data exports");

  Check(modules.Load("good.dll", [&](LoadFailure&) {
    RegistrationBatch batch;
    RegistrationBatch::PublishOrStage([&] {
      handlers.Insert({"alias.dll", "Early"}, TestDef{7});
    });
    RegistrationBatch::PublishOrStage([&] { exports.Add("alias.dll", "Early"); });
    RegistrationBatch::PublishOrStage([&] {
      data.Add({"alias.dll", "Data"}, DataDef{16, nullptr});
    });
    if (handlers.Find({"alias.dll", "Early"})) return false;
    batch.Commit();
    return true;
  }) == LoadResult::kLoaded, "successful load commits registrations");
  const auto* def = handlers.Find({"alias.dll", "Early"});
  Check(def && def->nargs == 7 && exports.Contains("alias.dll", "Early") &&
        data.Contains({"alias.dll", "Data"}),
        "failed registration cannot poison a later successful dependency");
}

void TestCrossModuleWait() {
  CompanionModules modules;
  Gate a_entered, a_probe;
  std::atomic<int> bad{0};
  std::atomic<int> b_calls{0};
  auto b_loader = [&](LoadFailure&) { ++b_calls; return true; };
  std::thread a([&] {
    auto result = modules.Load("A.dll", [&](LoadFailure&) {
      a_entered.Open();
      a_probe.Wait();
      // B's owner is waiting on the managed load gate while A's
      // initializer would hold the Windows loader lock.
      if (modules.Load("B.dll", b_loader) != LoadResult::kInProgress)
        ++bad;
      if (modules.Load("C.dll", b_loader) != LoadResult::kInProgress)
        ++bad;
      return true;
    });
    if (result != LoadResult::kLoaded) ++bad;
  });
  a_entered.Wait();
  std::thread b([&] {
    if (modules.Load("B.dll", b_loader) != LoadResult::kLoaded) ++bad;
  });
  Check(WaitFor([&] { return modules.State("B.dll") == LoadState::kLoading; }),
        "second host is waiting for load gate");
  Check(WaitFor([&] { return modules.GateWaiters() >= 1; }),
        "second host is counted on the load gate");
  a_probe.Open();
  a.join();
  b.join();
  Check(bad == 0 && b_calls == 1, "cross-host initializer cannot deadlock");
  Check(modules.State("C.dll") == LoadState::kUnloaded,
        "refused nested load leaves module eligible for a later load");
}

void TestResolvedDuringInitialization() {
  KeyedRegistry<TestDef> handlers;
  handlers.Insert({"a.dll", "A"}, TestDef{11});
  const TestDef* before = handlers.Find({"a.dll", "A"});
  Check(before && before->nargs == 11, "handler A is resolved before B loads");

  CompanionModules modules;
  std::atomic<bool> checked{false};
  auto loader = [&](LoadFailure&) {
    const TestDef* during = handlers.Find({"a.dll", "A"});
    if (during != before || !during || during->nargs != 11) {
      Check(false, "resolved handler pointer stays valid during another load");
      return false;
    }
    handlers.Insert({"b.dll", "B"}, TestDef{22});
    checked = true;
    return true;
  };
  Check(modules.Load("librecomp_hle_test_b.dll", loader) == LoadResult::kLoaded,
        "module B loads around the resolved handler");
  Check(checked, "module B's initialiser ran");
  Check(handlers.Find({"a.dll", "A"}) == before && before->nargs == 11,
        "handler A's pointer is unchanged after B's registration");
  const TestDef* b = handlers.Find({"b.dll", "B"});
  Check(b && b->nargs == 22, "handler B is registered");
}

void TestRegistryConcurrency() {
  KeyedRegistry<TestDef> handlers;
  constexpr int kWriters = 4;
  constexpr int kPerWriter = 2000;
  constexpr int kKeys = kWriters * kPerWriter;

  std::vector<std::string> names;
  names.reserve(kKeys);
  for (int i = 0; i < kKeys; i++) names.push_back("export-" + std::to_string(i));

  std::atomic<bool> stop{false};
  std::atomic<int> bad{0};
  std::vector<std::thread> readers;
  for (int i = 0; i < 4; i++) {
    readers.emplace_back([&] {
      uint64_t n = 0;
      while (!stop) {
        const int index = int((n++ * 7919) % kKeys);
        if (const TestDef* def = handlers.Find({"concurrent.dll", names[index]})) {
          if (def->nargs != index) ++bad;
        }
      }
    });
  }

  std::vector<std::thread> writers;
  for (int w = 0; w < kWriters; w++) {
    writers.emplace_back([&, w] {
      for (int i = 0; i < kPerWriter; i++) {
        const int index = w * kPerWriter + i;
        if (!handlers.Insert({"concurrent.dll", names[index]}, TestDef{index}))
          ++bad;
      }
    });
  }
  for (std::thread& thread : writers) thread.join();
  stop = true;
  for (std::thread& thread : readers) thread.join();

  Check(bad == 0, "concurrent lookups never see a wrong definition");
  Check(handlers.Size() == size_t(kKeys), "every concurrent insertion landed");
  for (int i = 0; i < kKeys; i++) {
    const TestDef* def = handlers.Find({"concurrent.dll", names[i]});
    if (!def || def->nargs != i) {
      Check(false, "definition survives after the writers stop");
      break;
    }
  }
  Check(!handlers.Insert({"concurrent.dll", names[0]}, TestDef{-1}),
        "duplicate registration is rejected");
  const TestDef* first = handlers.Find({"concurrent.dll", names[0]});
  Check(first && first->nargs == 0, "the first definition is never replaced");
}

void TestDeclaredExportsConcurrency() {
  DeclaredExportSet exports;
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; t++) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 500; i++) {
        exports.Add("gl.dll", "glExport" + std::to_string(t * 500 + i));
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  for (int i = 0; i < 2000; i++) {
    if (!exports.Contains("gl.dll", "glExport" + std::to_string(i))) {
      Check(false, "every declared export survives concurrent additions");
      return;
    }
  }
  Check(!exports.Contains("gl.dll", "notDeclared"), "unknown export is absent");
  Check(!exports.Contains("other.dll", "glExport0"), "other DLL is absent");
}

void TestLoadStress() {
  constexpr int kRounds = 50;
  constexpr int kThreads = 8;
  for (int round = 0; round < kRounds; round++) {
    CompanionModules modules;
    const std::string host = "stress-" + std::to_string(round) + ".dll";
    const bool succeeds = round % 4 != 0;
    std::atomic<int> loader_calls{0};
    std::atomic<int> ready{0};
    std::atomic<int> bad{0};
    Gate start;

    auto loader = [&](LoadFailure& failure) {
      ++loader_calls;
      std::this_thread::yield();
      if (!succeeds) {
        failure.code = unsigned(round);
        failure.detail = "stress failure";
      }
      return succeeds;
    };

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; i++) {
      threads.emplace_back([&] {
        ++ready;
        start.Wait();
        LoadFailure failure;
        const LoadResult result = modules.Load(host, loader, &failure);
        if (succeeds) {
          if (result != LoadResult::kLoaded) ++bad;
        } else {
          if (result != LoadResult::kFailed || failure.code != unsigned(round) ||
              failure.detail != "stress failure")
            ++bad;
        }
      });
    }
    Check(WaitFor([&] { return ready == kThreads; }), "stress threads started");
    start.Open();
    for (std::thread& thread : threads) thread.join();
    const LoadState expected = succeeds ? LoadState::kLoaded : LoadState::kFailed;
    if (loader_calls != 1 || bad != 0 || modules.State(host) != expected) {
      Check(false, "concurrent load stress round is consistent");
      return;
    }
  }
}

void InitFailure(uint64_t) {
  ++*g_init_calls;
  g_init_entered->Open();
  g_release_init->Wait();
  throw std::runtime_error("fixture init failed");
}

void TestFailedDataExport() {
  DataExports data;
  const recomp::hle::detail::ExportKey key{"data.dll", "Failed"};
  std::atomic<int> calls{0}, failures{0}, bad{0};
  Gate entered, release;
  g_init_calls = &calls;
  g_init_entered = &entered;
  g_release_init = &release;
  data.Add(key, DataDef{16, &InitFailure});
  auto resolve = [&] {
    try {
      data.Address(key, 0x1000, 0x10000);
      ++bad;
    } catch (const std::runtime_error& e) {
      if (std::string(e.what()) == "fixture init failed") ++failures;
      else ++bad;
    } catch (...) { ++bad; }
  };
  std::thread first(resolve);
  entered.Wait();
  std::thread second(resolve);
  Check(WaitFor([&] { return data.Waiters(key) == 1; }),
        "data failure waiter is blocked during initialization");
  release.Open();
  first.join();
  second.join();
  resolve();
  Check(calls == 1 && failures == 3 && bad == 0,
        "all waiters and later callers observe persistent init failure");
}

// If two initialization callbacks enter simultaneously and each depends
// on the other, returning a partial value or waiting indefinitely is wrong.
// Force both placements to exist before the callbacks make that request.
std::atomic<int>* g_cycle_entered = nullptr;
Gate* g_cycle_probe = nullptr;
Gate* g_cycle_hold = nullptr;
std::atomic<int>* g_cycle_attempts = nullptr;

void CycleProbe(const char* name) {
  ++*g_cycle_entered;
  g_cycle_probe->Wait();
  try {
    g_data_for_init->Address({"data.dll", name}, 0x1000, 0x10000);
  } catch (...) {
    ++*g_cycle_attempts;
    g_cycle_hold->Wait(); // both exports remain incomplete until both probe
    throw;
  }
  ++*g_cycle_attempts;
  g_cycle_hold->Wait();
}

void InitCycleA(uint64_t) { CycleProbe("B"); }
void InitCycleB(uint64_t) { CycleProbe("A"); }

void TestDataDependencyCycle() {
  DataExports data;
  Gate probe, hold;
  std::atomic<int> entered{0}, attempts{0}, failed{0};
  g_data_for_init = &data;
  g_cycle_entered = &entered;
  g_cycle_probe = &probe;
  g_cycle_hold = &hold;
  g_cycle_attempts = &attempts;
  data.Add({"data.dll", "A"}, DataDef{16, &InitCycleA});
  data.Add({"data.dll", "B"}, DataDef{16, &InitCycleB});
  auto resolve = [&](const char* key) {
    try {
      data.Address({"data.dll", key}, 0x1000, 0x10000);
    } catch (const std::runtime_error&) {
      ++failed;
    }
  };
  std::thread a(resolve, "A"), b(resolve, "B");
  Check(WaitFor([&] { return entered == 2; }), "both data initializers entered");
  probe.Open();
  Check(WaitFor([&] { return attempts == 2; }), "both cyclic dependencies refused");
  hold.Open();
  a.join();
  b.join();
  Check(failed == 2, "both initializers fail instead of deadlocking");
  resolve("A");
  resolve("B");
  Check(failed == 4, "both cyclic failures remain visible to later callers");
}

void TestDataExports() {
  DataExports data;
  constexpr int kThreads = 6;
  const recomp::hle::detail::ExportKey key_a{"data.dll", "A"};
  const recomp::hle::detail::ExportKey key_b{"data.dll", "B"};
  const recomp::hle::detail::ExportKey key_c{"data.dll", "C"};

  std::atomic<int> init_calls{0};
  std::atomic<int> init_reentries{0};
  std::atomic<int> ready{0};
  std::atomic<int> bad{0};
  Gate start, init_entered, release_init;

  g_data_for_init = &data;
  g_init_calls = &init_calls;
  g_init_reentries = &init_reentries;
  g_init_entered = &init_entered;
  g_release_init = &release_init;

  data.Add(key_a, DataDef{16, nullptr});
  data.Add(key_c, DataDef{8, &InitC});
  data.Add(key_b, DataDef{32, &InitB});

  std::vector<uint64_t> addresses(kThreads, 0);
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; i++) {
    threads.emplace_back([&, i] {
      ++ready;
      start.Wait();
      bool exhausted = true;
      addresses[i] = data.Address(key_b, 0x1000, 0x10000, &exhausted);
      if (!addresses[i] || exhausted) ++bad;
    });
  }
  Check(WaitFor([&] { return ready == kThreads; }), "data-export threads started");
  start.Open();
  Check(WaitFor([&] { return data.Waiters(key_b) == kThreads - 1; }),
        "data-export callers wait for the initialiser");
  Check(init_calls == 1, "data-export init runs once");
  release_init.Open();
  for (std::thread& thread : threads) thread.join();
  Check(bad == 0, "every data-export caller gets an address");
  for (int i = 1; i < kThreads; i++)
    Check(addresses[i] == addresses[0], "concurrent callers share one address");
  Check(addresses[0] % 16 == 0, "data exports are 16-byte aligned");

  bool exhausted = false;
  const uint64_t a = data.Address(key_a, 0x1000, 0x10000, &exhausted);
  const uint64_t c = data.Address(key_c, 0x1000, 0x10000, &exhausted);
  Check(a && c && !exhausted, "remaining data exports resolve");
  Check(a != addresses[0] && c != addresses[0] && a != c,
        "different data exports get different addresses");
  Check(a % 16 == 0 && c % 16 == 0, "all data exports are aligned");
  Check(init_reentries == 1, "re-entrant resolution of the same export does not deadlock");
  Check(g_reentrant_address == c,
        "re-entrant resolution returns the address being initialised");

  bool unknown_exhausted = true;
  Check(data.Address({"data.dll", "missing"}, 0x1000, 0x10000,
                     &unknown_exhausted) == 0 &&
            !unknown_exhausted,
        "an unknown name is not mistaken for exhaustion");

  DataExports too_small;
  too_small.Add({"data.dll", "Big"}, DataDef{0x20000, nullptr});
  bool too_small_exhausted = false;
  Check(too_small.Address({"data.dll", "Big"}, 0x1000, 0x10000,
                          &too_small_exhausted) == 0 &&
            too_small_exhausted,
        "an oversized data export reports exhaustion");
}

}  // namespace

int main() {
  TestProvidedDlls();
  TestCompanionMapping();
  TestConcurrentLoad();
  TestSharedCompanionNames();
  TestFailedLoad();
  TestReentrantLoad();
  TestPublicationAndFailedLoad();
  TestCrossModuleWait();
  TestResolvedDuringInitialization();
  TestRegistryConcurrency();
  TestDeclaredExportsConcurrency();
  TestLoadStress();
  TestDataExports();
  TestFailedDataExport();
  TestDataDependencyCycle();
  if (g_failures) {
    std::printf("%d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("hle_modules: all checks passed\n");
  return 0;
}
