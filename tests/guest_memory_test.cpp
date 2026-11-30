// guest_memory_test: the guest arena's contract on the host backend
// (VirtualAlloc/VirtualFree on Windows, mmap/mprotect elsewhere).
//
// Checks reserve, commit, read/write, protection bookkeeping, host page
// granularity, and decommit/recommit zeroing, including neighbours that
// share a host page where host pages are larger than guest pages.

#include "runtime/guest_memory.h"

#include <cstdint>
#include <cstdio>

using namespace recomp;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                        \
  do {                                                                     \
    if (!(cond)) {                                                         \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                   #cond);                                                 \
      g_failures++;                                                        \
    }                                                                      \
  } while (0)

// The arena is reserved lazily, so testing a hole never touches the host.
bool AllZero(const GuestMemory& mem, gaddr va, uint64_t size) {
  for (uint64_t off = 0; off < size; off += sizeof(uint64_t))
    if (mem.read<uint64_t>(va + off) != 0) return false;
  return true;
}

}  // namespace

int main() {
  GuestMemory mem;
  CHECK(mem.Reserve(32));
  CHECK(mem.base() != nullptr);
  CHECK(mem.size() == (1ull << 32));
  CHECK(mem.host_page_size() >= GuestMemory::kPageSize);
  CHECK((mem.host_page_size() & (mem.host_page_size() - 1)) == 0);
  CHECK(reinterpret_cast<uintptr_t>(mem.base()) % mem.host_page_size() == 0);

  // The arena starts reserved and inaccessible.
  constexpr gaddr kBase = 0x00400000;
  CHECK(!mem.IsCommitted(kBase));
  CHECK(!mem.IsCommitted(kBase + 0xFFF));
  CHECK(mem.QueryProt(kBase) == Prot::None);

  // Commit is inclusive of every guest page the range touches, and fresh
  // pages read as zero. Read/write round-trips through guest addresses.
  CHECK(mem.Commit(kBase, 0x2000, Prot::RW));
  CHECK(mem.IsCommitted(kBase));
  CHECK(mem.IsCommitted(kBase + 0xFFF));
  CHECK(mem.IsCommitted(kBase + 0x1000));
  CHECK(mem.IsCommitted(kBase + 0x1FFF));
  CHECK(!mem.IsCommitted(kBase + 0x2000));
  CHECK(mem.QueryProt(kBase) == Prot::RW);
  CHECK(mem.QueryProt(kBase + 0x1000) == Prot::RW);
  CHECK(AllZero(mem, kBase, 0x2000));

  mem.write<uint32_t>(kBase + 0x100, 0xDEADBEEFu);
  CHECK(mem.read<uint32_t>(kBase + 0x100) == 0xDEADBEEFu);
  mem.write<uint64_t>(kBase + 0x1100, 0x1122334455667788ull);
  CHECK(mem.read<uint64_t>(kBase + 0x1100) == 0x1122334455667788ull);

  // An unaligned range commits the host pages it overlaps.
  CHECK(mem.Commit(kBase + 0x3000 + 0x800, 0x1000, Prot::R));
  CHECK(mem.IsCommitted(kBase + 0x3000));
  CHECK(mem.IsCommitted(kBase + 0x4000));
  CHECK(!mem.IsCommitted(kBase + 0x5000));
  CHECK(mem.QueryProt(kBase + 0x3000) == Prot::R);
  CHECK(mem.QueryProt(kBase + 0x4000) == Prot::R);

  // Re-committing committed pages changes protection but keeps their data.
  CHECK(mem.Commit(kBase, 0x1000, Prot::R));
  CHECK(mem.QueryProt(kBase) == Prot::R);
  CHECK(mem.read<uint32_t>(kBase + 0x100) == 0xDEADBEEFu);
  CHECK(mem.Protect(kBase, 0x1000, Prot::RW));
  CHECK(mem.QueryProt(kBase) == Prot::RW);
  CHECK(mem.read<uint32_t>(kBase + 0x100) == 0xDEADBEEFu);

  // Protect fails when any page in the range is uncommitted and leaves the
  // protection of the pages it covers unchanged.
  CHECK(!mem.Protect(kBase + 0x1000, 0x2000, Prot::R));
  CHECK(mem.QueryProt(kBase) == Prot::RW);
  CHECK(mem.QueryProt(kBase + 0x1000) == Prot::RW);
  CHECK(!mem.Protect(kBase + 0x2000, 0x1000, Prot::RW));

  // Decommit drops bookkeeping; the neighbouring page keeps its contents.
  mem.Decommit(kBase, 0x1000);
  CHECK(!mem.IsCommitted(kBase));
  CHECK(mem.QueryProt(kBase) == Prot::None);
  CHECK(mem.IsCommitted(kBase + 0x1000));
  CHECK(mem.read<uint64_t>(kBase + 0x1100) == 0x1122334455667788ull);

  // A recommitted page reads as zero (zero=true and zero=false paths).
  CHECK(mem.Commit(kBase, 0x1000, Prot::RW));
  CHECK(mem.read<uint32_t>(kBase + 0x100) == 0);

  mem.write<uint64_t>(kBase + 0x3000, 0x0123456789ABCDEFull);
  mem.Decommit(kBase + 0x3000, 0x1000, false);
  CHECK(!mem.IsCommitted(kBase + 0x3000));
  CHECK(mem.Commit(kBase + 0x3000, 0x1000, Prot::RW));
  CHECK(mem.read<uint64_t>(kBase + 0x3000) == 0);

  // A guest page that shares a host page with a live neighbour: decommit
  // only that page, then recommit it. The neighbour's bytes must survive
  // and the recommitted page must still read zero.
  uint64_t host_page = mem.host_page_size();
  if (host_page > GuestMemory::kPageSize) {
    const gaddr pair = kBase + 0x10000;
    CHECK(mem.Commit(pair, 2 * GuestMemory::kPageSize, Prot::RW));
    mem.write<uint64_t>(pair, 0xAAAAAAAAAAAAAAAAull);
    mem.write<uint64_t>(pair + GuestMemory::kPageSize, 0xBBBBBBBBBBBBBBBBull);
    mem.Decommit(pair, GuestMemory::kPageSize);
    CHECK(!mem.IsCommitted(pair));
    CHECK(mem.IsCommitted(pair + GuestMemory::kPageSize));
    CHECK(mem.read<uint64_t>(pair + GuestMemory::kPageSize) ==
          0xBBBBBBBBBBBBBBBBull);
    CHECK(mem.Commit(pair, GuestMemory::kPageSize, Prot::RW));
    CHECK(mem.read<uint64_t>(pair) == 0);
    CHECK(mem.read<uint64_t>(pair + GuestMemory::kPageSize) ==
          0xBBBBBBBBBBBBBBBBull);
  }

  // Decommitting a range with never-committed pages is a no-op for those
  // pages, not an error (VirtualFree MEM_DECOMMIT accepts them).
  mem.Decommit(kBase + 0x8000, 0x1000);
  CHECK(!mem.IsCommitted(kBase + 0x8000));
  CHECK(mem.Commit(kBase + 0xA000, 0x1000, Prot::RW));
  mem.Decommit(kBase + 0xA000, 0x2000);
  CHECK(!mem.IsCommitted(kBase + 0xA000));
  CHECK(!mem.IsCommitted(kBase + 0xB000));

  // Out-of-range operations fail instead of touching foreign memory.
  CHECK(!mem.Commit(mem.size() - 0x1000, 0x2000, Prot::RW));
  CHECK(!mem.Commit(mem.size(), 1, Prot::RW));
  CHECK(!mem.Protect(mem.size(), 0x1000, Prot::RW));
  CHECK(!mem.IsCommitted(mem.size()));
  CHECK(mem.QueryProt(mem.size()) == Prot::None);
  mem.Decommit(mem.size(), 0x1000);  // ignored

  if (g_failures) {
    std::fprintf(stderr, "%d guest-memory check(s) failed\n", g_failures);
    return 1;
  }
  std::puts("Guest-memory checks passed.");
  return 0;
}
