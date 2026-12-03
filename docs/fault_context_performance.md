# Precise fault contexts and vectorization

The lifter publishes the guest PC, stack, flags and changed registers
before instructions that may fault. Compiler fences keep the snapshot
next to its corresponding access. The 32-bit exception dispatcher uses
that snapshot for the guest `EXCEPTION_RECORD` and `CONTEXT`; changing a
fault's reported PC or the effects completed before it changes behavior.

## Compiler experiment

Windows x64, UCRT Clang at `-O2`, median of five runs. The 4,096-element
integer update runs 50,000 passes, with a load and a store per element.
The second loop follows 200 million dependent links in a fixed random
cycle of 65,536 entries. The prototype publishes volatile PC, SP, BP,
flags and one register with signal fences on both sides. This isolates
compiler behavior; it is separate from the lifted-code benchmark in
[legacy_win32.md](legacy_win32.md).

| Variant | Contiguous update | Dependent loads |
| --- | ---: | ---: |
| No instrumentation (experimental control) | 10.89 ms | 472.46 ms |
| Fences only (experimental control) | 44.96 ms | 462.41 ms |
| Snapshot stores and fences | 248.15 ms | 505.05 ms |
| Bounds-checked, host-owned span | 10.90 ms | — |

All variants returned matching checksums. Clang reported width-four
vectorization for the uninstrumented update. The fence-only version also
lost that vectorization, so reducing the number of snapshot stores alone
cannot fix the contiguous loop. The dependent loop was about 7% slower
with snapshots. The bounds check amortizes well over 4,096 elements
because the host-owned memory remains valid for the whole call.

## Options

- **Precise by default.** Keep both fences and exact snapshots. This is
  the only production mode. Turning the instrumentation off gives a
  performance control, not equivalent exception semantics. If exposed
  as a production mode, an imprecise build would need to make the loss
  explicit and terminate on an ambiguous fault rather than dispatching
  an exception with an invented guest context.
- **Selective fast path.** Only omit snapshots for an entire proven
  non-faulting interval. A guest implementation needs range and overflow
  checks, permission and lifetime stability across guest threads,
  exclusion of guard and lazy/watch pages, and proof that widening or
  reordering memory operations preserves guest-observable effects. A
  failed check must go to the original ahead-of-time precise path before
  executing the region. Checking that the first page is committed, or
  checking even all pages without preventing later protection changes,
  cannot support this optimization.
- **Host PC lookup.** A host-PC-to-guest-PC map can reduce unconditional
  snapshot stores for one-to-one code, but a vector access can combine
  multiple guest instructions, and earlier guest stores may have been
  moved or combined. A map alone cannot reconstruct the required partial
  effects or registers. Instruction ordering and per-PC state recovery
  would need explicit compiler support and fault-injection checks.

No mode or selective omission is enabled by this experiment. In
particular, the existing exception-context fixture retains its exact
PC, register, flag and memory checks.
