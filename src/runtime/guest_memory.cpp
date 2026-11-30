#include "runtime/guest_memory.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <cstdio>

namespace recomp {

namespace {

// Preferred host placement keeps base() stable across runs, which makes
// guest pointers in logs and core dumps easy to read. 64 GiB is free on
// Linux and Windows and clear of macOS's 4 GiB __PAGEZERO and main image.
// Any other address works too; lifted code reads the base at runtime.
constexpr uintptr_t kPreferredBase = 0x1000000000ull;
// Larger arenas (x64 guests) and their guard go above that.
constexpr uintptr_t kPreferredBaseLarge = 0x20000000000ull;

#if !defined(_WIN32)
constexpr int kReserveFlags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
#endif

}  // namespace

bool GuestMemory::Reserve(unsigned bits) {
#if defined(_WIN32)
  // A page is the commit/decommit unit (4 KiB); an allocation is reserved
  // in allocation-granularity units (64 KiB on x86-64). Guest pages map to
  // host pages one for one, so the bookkeeping below stays exact.
  SYSTEM_INFO si{};
  GetSystemInfo(&si);
  host_page_ = static_cast<size_t>(si.dwPageSize);
  const size_t granularity = static_cast<size_t>(si.dwAllocationGranularity);
  if (host_page_ < kPageSize || host_page_ % kPageSize ||
      granularity < host_page_ || granularity % host_page_) {
    std::fprintf(stderr,
                 "GuestMemory: unsupported host page size %zu or allocation "
                 "granularity %zu\n",
                 host_page_, granularity);
    return false;
  }

  const uint64_t size = 1ull << bits;
  const uint64_t span = bits > 32 ? 2 * size : size;  // with the guard
  const uint64_t reserve_size =
      (span + granularity - 1) & ~uint64_t(granularity - 1);
  void* hint = reinterpret_cast<void*>(bits > 32 ? kPreferredBaseLarge : kPreferredBase);
  void* p = VirtualAlloc(hint, reserve_size, MEM_RESERVE, PAGE_NOACCESS);
  if (!p) p = VirtualAlloc(nullptr, reserve_size, MEM_RESERVE, PAGE_NOACCESS);
  if (!p) {
    std::fprintf(stderr, "GuestMemory::Reserve VirtualAlloc failed (%lu)\n",
                 static_cast<unsigned long>(GetLastError()));
    return false;
  }
  base_ = static_cast<uint8_t*>(p);
  size_ = size;
  pages_.assign(size / kPageSize, 0);
  return true;
#else
  host_page_ = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  if (host_page_ < kPageSize || host_page_ % kPageSize) {
    std::fprintf(stderr, "GuestMemory: unsupported host page size %zu\n",
                 host_page_);
    return false;
  }

  const uint64_t size = 1ull << bits;
  const uint64_t span = bits > 32 ? 2 * size : size;  // with the guard
  void* hint = reinterpret_cast<void*>(bits > 32 ? kPreferredBaseLarge : kPreferredBase);
#ifdef MAP_FIXED_NOREPLACE
  void* p = mmap(hint, span, PROT_NONE, kReserveFlags | MAP_FIXED_NOREPLACE,
                 -1, 0);
  if (p == MAP_FAILED) p = mmap(nullptr, span, PROT_NONE, kReserveFlags, -1, 0);
#else
  // Without MAP_FIXED_NOREPLACE the hint is advisory; take what we get.
  void* p = mmap(hint, span, PROT_NONE, kReserveFlags, -1, 0);
#endif
  if (p == MAP_FAILED) {
    std::perror("GuestMemory::Reserve mmap");
    return false;
  }
  base_ = static_cast<uint8_t*>(p);
  size_ = size;
  pages_.assign(size / kPageSize, 0);
  return true;
#endif
}

void GuestMemory::HostRange(gaddr va, uint64_t size, uint64_t* start,
                            uint64_t* end) const {
  uint64_t mask = host_page_ - 1;
  *start = uint64_t(va) & ~mask;
  *end = (uint64_t(va) + size + mask) & ~mask;
}

bool GuestMemory::HostPageInUse(uint64_t host_off) const {
  for (uint64_t g = host_off / kPageSize, n = host_page_ / kPageSize; n--; g++)
    if (pages_[g] & kCommitted) return true;
  return false;
}

bool GuestMemory::Commit(gaddr va, uint64_t size, Prot prot) {
  if (!size) return true;
  if (!InRange(va, size)) return false;
  uint64_t s, e;
  HostRange(va, size, &s, &e);
  // Host pages are only ever "accessible" or not; guest protection is
  // bookkeeping. Freshly committed pages read as zero.
#if defined(_WIN32)
  if (!VirtualAlloc(base_ + s, e - s, MEM_COMMIT, PAGE_READWRITE)) {
    std::fprintf(stderr, "GuestMemory::Commit VirtualAlloc failed (%lu)\n",
                 static_cast<unsigned long>(GetLastError()));
    return false;
  }
#else
  if (mprotect(base_ + s, e - s, PROT_READ | PROT_WRITE) != 0) {
    std::perror("GuestMemory::Commit mprotect");
    return false;
  }
#endif
  uint64_t first = va / kPageSize, last = (uint64_t(va) + size - 1) / kPageSize;
  for (uint64_t g = first; g <= last; g++)
    pages_[g] = kCommitted | static_cast<uint8_t>(prot);
  return true;
}

bool GuestMemory::Protect(gaddr va, uint64_t size, Prot prot) {
  if (!size) return true;
  if (!InRange(va, size)) return false;
  uint64_t first = va / kPageSize, last = (uint64_t(va) + size - 1) / kPageSize;
  for (uint64_t g = first; g <= last; g++)
    if (!(pages_[g] & kCommitted)) return false;
  for (uint64_t g = first; g <= last; g++)
    pages_[g] = kCommitted | static_cast<uint8_t>(prot);
  return true;
}

void GuestMemory::Decommit(gaddr va, uint64_t size, bool zero) {
  if (!size || !InRange(va, size)) return;
  uint64_t first = va / kPageSize, last = (uint64_t(va) + size - 1) / kPageSize;
  for (uint64_t g = first; g <= last; g++) {
    if (zero && (pages_[g] & kCommitted))
      std::memset(base_ + g * kPageSize, 0, kPageSize);  // reads back as zero
    pages_[g] = 0;
  }
  // Return host pages no committed guest page still uses. POSIX remaps
  // them (not madvise: MADV_DONTNEED does not zero on macOS); Windows
  // decommits them back to the reservation.
  uint64_t s, e;
  HostRange(va, size, &s, &e);
  for (uint64_t h = s; h < e; h += host_page_) {
    if (HostPageInUse(h)) continue;
#if defined(_WIN32)
    // MEM_DECOMMIT returns the pages to the reservation; a later commit
    // zero-fills them like a fresh VirtualAlloc. Uncommitted pages in the
    // range are not an error.
    VirtualFree(base_ + h, host_page_, MEM_DECOMMIT);
#else
    mmap(base_ + h, host_page_, PROT_NONE, kReserveFlags | MAP_FIXED, -1, 0);
#endif
  }
}

bool GuestMemory::IsCommitted(gaddr va) const {
  return va < size_ && (pages_[va / kPageSize] & kCommitted);
}

Prot GuestMemory::QueryProt(gaddr va) const {
  return va < size_ ? static_cast<Prot>(pages_[va / kPageSize] & 0x7) : Prot::None;
}

}  // namespace recomp
