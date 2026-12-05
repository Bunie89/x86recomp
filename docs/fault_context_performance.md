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

## Stable stack fields experiment

A second Windows x64 UCRT Clang `-O2` experiment used the same loops and
compared per-access stack and frame pointer stores with publishing those
two unchanged values at loop entry. Both variants kept the PC, flags
and register stores and both fences at each access. Five-run medians:

| Variant | Contiguous update | Dependent loads |
| --- | ---: | ---: |
| Publish stack fields at every access | 248.10 ms | 501.55 ms |
| Publish unchanged stack fields at loop entry | 158.90 ms | 496.95 ms |

Both variants produced the same checksums. The contiguous loop improved
by 36%; the dependent loop changed by less than 1%. This measures running
code in a host-side model. It does not establish a gain in a lifted
application. A production version must account for implicit stack
updates, control-flow joins, calls, hooks, and guest exception handlers
that can overwrite snapshot slots before an access retries. It would
retain the fences and would not recover vectorization by itself.

## Packed head experiment

Writing the PC, stack, frame and flags as one 32-byte struct assignment
ran 114.8 ms against 137.2 ms for separate volatile fields in the same
prototype (seven runs). Compiling the generated fixture at `-O2` showed
why it was not kept: the values arrive in separate registers, so Clang
still emitted one store per field, and the padding field added a fifth
store. No aggregate or vector store appeared. The change was reverted.
A real gain would need a snapshot shape the compiler can merge, with the
same instruction-level exactness.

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

## Lifted execution follow-up

A synthetic PE32 guest compiled with GCC `-O2 -fno-tree-vectorize`
performed 50,000 passes of 4,096 DWORD additions and 200 million
dependent loads through a 65,536-element table. Both versions ran the
same guest image against the same Windows runtime; host Clang used
`-O2`. The experimental control removed only snapshot stores and their
signal fences from the generated C++. The two result checks agreed on
all runs. Five alternating runs measured by guest `GetTickCount`:

| Generated variant | Contiguous update | Dependent loads |
| --- | ---: | ---: |
| Experimental control | 6 ms | 557 ms |
| Production precise | 269 ms | 1,019 ms |

The 6 ms figure is close to the measurement granularity and is sensitive
to host loop optimization. This guest and toolchain are not the earlier
benchmark in `legacy_win32.md`, so these numbers do not show a regression
between the audit commits. The control cannot report exact faults and is
not a candidate runtime mode.

A second run used the real pre-context lifter at `203a5e3` in place of
the edited control. Against the same runtime, five alternating runs
measured 6 / 564 ms with the historical lifter and 271 / 1,032 ms with
the precise lifter (contiguous / dependent). Holding the precise lifted
code fixed and comparing a fresh build of the `f04591c` runtime with
the audited runtime gave 287 / 514 ms and 288 / 514 ms respectively,
in a separate five-run series. Compare results within each series;
the absolute times varied between sessions. No emitter changes were made.
