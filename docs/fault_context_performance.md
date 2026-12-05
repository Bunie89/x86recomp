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

## Options considered in the original experiment

- **Precise by default.** Keep both fences and exact snapshots. Turning
  the instrumentation off gives a performance control, not equivalent
  exception semantics. If exposed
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

This experiment did not introduce a mode or selective omission. See the
later PE32/PE32+ pass below.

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

## Dedicated PE32 and PE32+ pass

[`tools/benchmark/lifted_fault_context.ps1`](../tools/benchmark/lifted_fault_context.ps1)
builds real PE32 and PE32+ binaries, runs them natively, then re-lifts the
same images with the `577028a` baseline and the new lifter. Set
`-BaselineLifter`, `-Build` (current CMake build), `-GuestCompiler32`,
`-GuestCompiler64` and `-Output`. Use UCRT `clang++`, `llvm-nm` and
`llvm-objdump` on `PATH`. Every lift links the same current runtime.
The script compares all six results to native Windows, sets aside one
warm-up per mode, and records seven samples by default. Timers are guest
`QueryPerformanceCounter` calls around each lifted kernel. The host
compiler also emits assembly, disassembly and vectorization remarks.

Windows x64, Core Ultra 5 245KF, MSYS2 GCC 16.2.0 guests at `-O2
-fno-tree-vectorize`, UCRT Clang 23.1.5 host at `-O2`. Median milliseconds:

| Workload | PE32 baseline | PE32 precise | PE32 fast | PE32+ baseline | PE32+ current |
| --- | ---: | ---: | ---: | ---: | ---: |
| Contiguous update | 9.086 | 9.080 | 0.389 | 7.847 | 0.386 |
| Pointer chasing | 7.666 | 7.659 | 7.635 | 7.900 | 7.625 |
| Integer arithmetic | 11.862 | 11.861 | 11.857 | 11.824 | 11.869 |
| SSE packed arithmetic | 15.365 | 15.417 | 15.431 | 16.871 | 16.930 |
| x87 load/add/store | 1.857 | 1.131 | 1.020 | 1.835 | 1.034 |
| Direct calls | 6.515 | 5.464 | 2.624 | 14.044 | 2.475 |

PE32 precise mode cut x87 time by 39% and direct-call time by 16%.
The contiguous loop remained scalar and essentially unchanged. PE32
fast mode and current PE32+ restored width-four vectorization of that
loop, with `paddd` and unaligned vector stores visible in host assembly.
Pointer chasing remained dependent; arithmetic and SSE timings changed
little at this scale. PE32+ has no guest access-violation dispatch in
either revision.

Static disassembly counts are per generated function, including cold
paths and any trailing alignment instructions, excluding helpers.
They are distinct from hardware retired-instruction counts.

| Function | PE32 baseline → precise → fast | PE32+ baseline → current |
| --- | ---: | ---: |
| Contiguous update | 155 → 130 → 51 | 292 → 62 |
| Pointer chasing | 195 → 133 → 32 | 172 → 28 |
| Integer arithmetic | 51 → 26 → 26 | 112 → 28 |
| SSE packed arithmetic | 517 → 476 → 412 | 560 → 428 |
| x87 load/add/store | 2,852 → 2,753 → 2,255 | 2,339 → 1,900 |
| Caller | 285 → 282 → 186 | 241 → 205 |
| Callee | 87 → 84 → 42 | 91 → 38 |

Generated snapshot assignments across the benchmark dropped from 1,403
to 961 for PE32 precise and from 885 to zero for PE32+. The PE32 fast
table opts out of access-violation dispatch; it also emits zero snapshot
assignments. Full flags are still spilled at call boundaries in both
modes so explicit guest exceptions can read them.

A downstream PE32 application subsystem pilot re-lifted 128 real
methods. ABI, initialization, object-copy, indexed setter, startup
buffer and offline networking checks passed in all modes. Nine process
launches per mode, after a warm-up, gave 404.29 ms baseline, 403.82 ms
precise and 403.47 ms fast. Both instrumented variants lifted 595 instructions
without unsupported sites; snapshot assignments fell from 2,428 to
1,893. The timing ranges overlapped; image mapping and
startup are included. This gives no measurable application speedup and
does not measure a full application session or a PE32+ application.

The PE32 fixture checks GPRs, EFLAGS, stack operations, an HLE callback
and return, a branch join, nested guest exceptions and a retry of the
same host instruction. A separate native Win32 vectored-handler probe
confirmed flags and register markers across the callback, nested access
violation and retry. The fixture's synthetic push into an inaccessible
stack page verifies the runtime's adjusted-ESP convention; a matching
native stack-fault comparison was unavailable.

### Automatic precise optimization

Start with a loop whose address bounds and access widths the lifter can
prove, including overflow, page boundaries and aliasing. Emit two
ahead-of-time bodies. Enter the uninstrumented body only after the
runtime validates and pins the whole range at the required protections.
For an initial implementation, prefer runtime-owned allocations with
known lifetime. Exclude lazy, guard, watched and captured-code pages,
memory-mapped I/O, unmodeled atomic ordering and calls or callbacks
inside the pinned region.

The runtime must prevent protection changes, decommit and remapping
while a region is pinned, including from other guest threads. A failed
check branches to the precise body before either body has touched
memory. The exit from the fast body must establish the same registers
and flags and invalidate cached snapshot fields before the next
faultable instruction. Differential tests should force faults at range
edges, protection changes in another thread, aliased inputs, and
fallback after a failed guard. Also measure guard/lease overhead on short
loops. This pass does not ship such a region fast path.

## Application follow-up

Two downstream PE32 workloads were rebuilt with explicit `precise` and
`fast` lifts and the same Windows x64 runtime. These measurements are
separate from the kernel timings and the earlier launch-only pilot
comparison above.

- A rendered legacy DirectDraw application used its scripted input
  sequence, a 640×480 guest back buffer and SDL_GPU/Vulkan on an RTX 3060.
  PresentMon 2.6.1 recorded Windows presentation events for the launcher
  process. Frame statistics use the interval from 15 to 45 seconds after
  launch, including submitted frames that the compositor dropped.
  Startup is measured from process launch to the first submitted present;
  it does not measure time to a playable scene. CPU time is the sum of
  process kernel and user time from `GetProcessTimes`, divided by wall
  time and the 14 logical processors for whole-machine utilization.
  Each run used a fresh user overlay and a 45-second observation window.
  The launcher was stopped by the harness after the window, so survival
  does not establish orderly shutdown or long-session stability.
- The non-rendering application pilot checks 128 lifted methods,
  initialization and copy paths, startup buffers, ABI behavior, and
  offline networking. It measures launch through completion of the
  checks; it has no frame metrics. Its full startup scope was rejected
  by the lifter used for this benchmark because its manifest contains a
  multi-target `return_jump`, which that version did not support.
  The full application's loading and rendering timings are unavailable.

Rendered workload, medians of three runs per mode (ranges in brackets
where useful):

| Metric | Precise | Fast |
| --- | ---: | ---: |
| Submitted frame interval, p50 | 8.62 ms | 5.81 ms |
| Submitted frame interval, p95 | 10.71 ms | 6.82 ms |
| Submitted frame interval, p99 | 11.73 ms | 7.20 ms |
| Displayed frame interval, p50 | 10.00 ms | 10.00 ms |
| Displayed frame interval, p95 | 10.15 ms [10.09–50.00] | 29.99 ms [10.05–989.98] |
| Dropped submissions | 30.6% [10.8–61.9] | 74.5% [36.0–91.8] |
| Launch to first present | 503 ms [492–897] | 509 ms [495–524] |
| Process CPU time per 45 s | 43.16 s | 43.14 s |
| Whole-machine CPU utilization | 6.85% | 6.85% |
| Finished the observation window | 3/3 | 3/3 |

Fast mode shortened the median submitted-frame interval by 33% at
similar CPU utilization. The median displayed interval was unchanged,
and the compositor dropped more fast-mode submissions with widely
varying display tails. This does not show smoother display output.
Startup ranges overlap. The comparison is not a like-for-like render
of one fixed scene because the input sequence is wall-clock driven.

The non-rendering pilot passed all nine measured launches per mode.
Launch through completion was 314.97 ms in precise mode and 313.41 ms in
fast mode, with overlapping ranges (306.58–320.89 and 300.94–322.66 ms).
Median process CPU time was 312.50 ms in both modes. These short runs
include launch and image mapping and do not establish long-session
stability or a speedup.

The multi-module regression separately checks build integration. It
generates one table from a PE32 EXE and a PE32 DLL, builds both modes via
`recomp_add_lifted`, and makes a DLL export fault. Precise mode confirms
the exception PC lies in the DLL and retries the load; fast mode confirms
both generated units omit snapshots and the process exits with the
expected fault address.
