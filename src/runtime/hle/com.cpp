#include "runtime/hle/com.h"

#include <cstring>
#include <map>
#include <mutex>

#include "runtime/hle/hle.h"
#include "runtime/hle/hle_modules.h"
#include "runtime/hle/kernel32_state.h"
#include "runtime/log.h"

namespace recomp::com {

namespace {

constexpr uint32_t kMagic = 0x4D4F4352;  // 'RCOM'

std::recursive_mutex g_mu;
std::map<std::string, uint32_t> g_vtables;
std::map<uint32_t, std::shared_ptr<Object>> g_objects;  // by guest pointer
std::vector<std::pair<guest::GUID, CreateFn>> g_classes;

// Published objects by slot (the guest block's +12), read without the
// lock; slots are reused after their object is released.
constexpr uint32_t kSlots = 1u << 20;
std::atomic<Object*> g_slot[kSlots];
std::vector<uint32_t> g_free_slots;
uint32_t g_next_slot = 1;  // 0: none

}  // namespace

std::atomic<uint32_t> g_generation{0};

uint32_t Vtable(const char* dll, const char* iface,
                const std::vector<const char*>& methods) {
  std::lock_guard<std::recursive_mutex> l(g_mu);
  auto it = g_vtables.find(iface);
  if (it != g_vtables.end()) return it->second;
  uint32_t vt = HeapAllocProcess(uint32_t(methods.size() * 4), false);
  for (size_t i = 0; i < methods.size(); i++)
    Wr32(vt + 4 * uint32_t(i),
         hle::ThunkFor(dll, std::string(iface) + "::" + methods[i]));
  g_vtables[iface] = vt;
  return vt;
}

uint32_t VtableClone(const char* dll, const char* iface, uint32_t base,
                     uint32_t method_count, uint32_t index, const char* handler) {
  std::lock_guard<std::recursive_mutex> l(g_mu);
  const std::string key = std::string(iface) + "::" + handler;
  auto it = g_vtables.find(key);
  if (it != g_vtables.end()) return it->second;
  if (!base || index >= method_count) return 0;
  uint32_t vt = HeapAllocProcess(method_count * 4, false);
  for (uint32_t i = 0; i < method_count; i++)
    Wr32(vt + 4 * i,
         i == index ? hle::ThunkFor(dll, handler) : Rd32(base + 4 * i));
  g_vtables[key] = vt;
  return vt;
}

uint32_t Publish(std::shared_ptr<Object> obj, uint32_t vtable) {
  uint32_t p = HeapAllocProcess(16, true);
  Wr32(p, vtable);
  Wr32(p + 4, kMagic);
  Wr32(p + 8, p);
  obj->guest = p;
  std::lock_guard<std::recursive_mutex> l(g_mu);
  uint32_t slot = 0;
  if (!g_free_slots.empty()) {
    slot = g_free_slots.back();
    g_free_slots.pop_back();
  } else if (g_next_slot < kSlots) {
    slot = g_next_slot++;
  }
  Wr32(p + 12, slot);
  if (slot) g_slot[slot].store(obj.get(), std::memory_order_release);
  g_objects[p] = std::move(obj);
  return p;
}

Object* Find(uint32_t guest) {
  if (!guest || !g_proc->mem.IsCommitted(guest) || Rd32(guest + 4) != kMagic) return nullptr;
  const uint32_t slot = Rd32(guest + 12);
  if (!slot || slot >= kSlots) return Lookup(guest).get();  // published without a slot
  Object* o = g_slot[slot].load(std::memory_order_acquire);
  return o && o->guest == guest ? o : nullptr;
}

std::shared_ptr<Object> Lookup(uint32_t guest) {
  std::lock_guard<std::recursive_mutex> l(g_mu);
  auto it = g_objects.find(guest);
  return it == g_objects.end() ? nullptr : it->second;
}

uint32_t AddRef(uint32_t guest) {
  std::lock_guard<std::recursive_mutex> l(g_mu);
  // The slot first: bindings add and drop references on every draw.
  if (Object* o = Find(guest)) return ++o->refs;
  auto it = g_objects.find(guest);
  if (it == g_objects.end()) FatalF("AddRef on unknown COM object %08X", guest);
  return ++it->second->refs;
}

bool TryAddRef(const Object& object) {
  std::lock_guard l(g_mu);
  auto it = g_objects.find(object.guest);
  if (it == g_objects.end() || it->second.get() != &object) return false;
  ++it->second->refs;
  return true;
}

static uint32_t ReleaseImpl(uint32_t guest, const Object* expected) {
  std::shared_ptr<Object> dead;
  uint32_t left;
  {
    std::lock_guard<std::recursive_mutex> l(g_mu);
    if (expected) {
      auto it = g_objects.find(guest);
      if (it == g_objects.end() || it->second.get() != expected) return 0;
    }
    // Not the last: no table change. Counted down only from above 1, as
    // ReleaseHeld may count at the same time.
    if (Object* o = Find(guest)) {
      uint32_t r = o->refs.load(std::memory_order_relaxed);
      while (r > 1)
        if (o->refs.compare_exchange_weak(r, r - 1, std::memory_order_acq_rel)) return r - 1;
    }
    auto it = g_objects.find(guest);
    if (it == g_objects.end()) FatalF("Release on unknown COM object %08X", guest);
    left = --it->second->refs;
    if (!left) {
      dead = it->second;
      g_objects.erase(it);
      const uint32_t slot = Rd32(guest + 12);
      if (slot && slot < kSlots && g_slot[slot].load() == dead.get()) {
        g_slot[slot].store(nullptr, std::memory_order_release);
        g_free_slots.push_back(slot);
      }
      g_generation.fetch_add(1, std::memory_order_acq_rel);
      // Poison the guest block so a use-after-release is caught.
      Wr32(guest, 0);
      Wr32(guest + 4, 0);
      HeapFreeProcess(guest);
    }
  }
  return left;  // `dead` destroys the host object outside the lock
}

uint32_t Release(uint32_t guest) { return ReleaseImpl(guest, nullptr); }

void ReleaseIfPublished(const Object& object) {
  ReleaseImpl(object.guest, &object);
}

void ReleaseHeld(Object* o) {
  uint32_t r = o->refs.load(std::memory_order_relaxed);
  while (r > 1)
    if (o->refs.compare_exchange_weak(r, r - 1, std::memory_order_acq_rel)) return;
  Release(o->guest);
}

void Shutdown() {
  std::lock_guard<std::recursive_mutex> l(g_mu);
  // Unbinding can remove entries, so do not iterate the live map while
  // invoking the hooks. Each owned binding still keeps its target published.
  std::vector<uint32_t> published;
  published.reserve(g_objects.size());
  for (const auto& entry : g_objects) published.push_back(entry.first);
  for (uint32_t guest : published)
    if (auto object = Lookup(guest)) object->PrepareForShutdown();

  // Through Release, so a parent (a texture level's surface) releases its
  // children as it goes. References a binding held go too.
  while (!g_objects.empty()) {
    const uint32_t guest = g_objects.rbegin()->first;
    while (g_objects.count(guest)) Release(guest);
  }
  for (auto& s : g_slot) s.store(nullptr, std::memory_order_release);
  g_free_slots.clear();
  g_next_slot = 1;
  g_vtables.clear();
  g_generation.fetch_add(1, std::memory_order_acq_rel);
}

guest::GUID ReadGuid(uint32_t va) {
  guest::GUID g;
  std::memcpy(&g, GPtr(va), sizeof g);
  return g;
}

bool GuidEq(uint32_t guest_guid, const guest::GUID& g) {
  return guest_guid && std::memcmp(GPtr(guest_guid), &g, sizeof g) == 0;
}

void RegisterCoClass(const guest::GUID& clsid, CreateFn create) {
  // Factories also contain pointers into companion modules. Apply the
  // same publication barrier as HLE handlers, including implicit loads.
  hle::detail::RegistrationBatch::PublishOrStage([clsid, create] {
    std::lock_guard<std::recursive_mutex> l(g_mu);
    g_classes.emplace_back(clsid, create);
  });
}

CreateFn FindCoClass(uint32_t clsid) {
  std::lock_guard<std::recursive_mutex> l(g_mu);
  for (const auto& [g, create] : g_classes)
    if (GuidEq(clsid, g)) return create;
  return nullptr;
}

uint32_t AllocBstr(const std::u16string& s) {
  const uint32_t bytes = uint32_t(s.size() * 2);
  const uint32_t p = HeapAllocProcess(4 + bytes + 2, false);
  Wr32(p, bytes);
  std::memcpy(GPtr(p + 4), s.data(), bytes);
  Wr16(p + 4 + bytes, 0);
  return p + 4;
}

void FreeBstr(uint32_t bstr) {
  if (bstr) HeapFreeProcess(bstr - 4);
}

}  // namespace recomp::com
