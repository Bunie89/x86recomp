# SwARc integration ledger

## Scope

This fork targets native Windows x64 hosts running statically recompiled x86 Direct3D 9 games, with SDL_GPU/Vulkan as the preferred translated renderer. Native D3D9 is a potential reference backend. Metal is optional and must not become a Windows build dependency. Do not infer Windows host compatibility from support for Windows guests.

Baseline: Awis13/x86recomp feat/ray-tracing at `fc55d1919183cb069a8dbf114b10f7634a071d66`.
Upstream common ancestor: `1c90fe3a5dad37d0cca551fc9c8ab66a106ede1e`.
SwARc audit target: `9170ecc1ebea55ef48a0a7b9c10882711dd3c213`.

All entries below are source-level backports, not verified builds or GPU tests. The original main and RT branch are retained as references.

| Upstream commit | Local commit(s) | Status | Remaining verification |
| --- | --- | --- | --- |
| [1623a74](https://github.com/JTM-rootstorm/SwARc/commit/1623a74ec1ed9c24f2e4a3e0a120af6c03b9f35e) shader bytecode | 3376eff, 7988187, d5f6077, 4ae8110 | Adapted relative inputs, texkill, operand bounds, if handling and packed SM3 declarations | Run bytecode and coverage tests; add guard-page test using VirtualAlloc/VirtualProtect on Windows; audit malformed block nesting and packed coverage semantics |
| [d5e9e94](https://github.com/JTM-rootstorm/SwARc/commit/d5e9e94a29b46e8db83475b28582b07c064fa1ff) lock rectangles | 5bda4de | Adapted before shared allocation and rename | Test full, partial, invalid and BC edge locks |
| [c33b863](https://github.com/JTM-rootstorm/SwARc/commit/c33b863803b9c05cae723aadaf8a87b2674effa1) draw ranges | e00b3f8 | Adapted to stateful fixed-function interface; rebase indices rather than making a pointer before stream | Test negative base vertex, nonzero min index, UP overflow; 16-bit rebased index limit remains |
| [6a8d23d](https://github.com/JTM-rootstorm/SwARc/commit/6a8d23d02f877dc7c852f2e1d6931642268f5efe) missing texture stage | 5beb7a1 | Adapted SDL_GPU fixed-function path | Pixel tests; review generated mixed-stage HLSL |
| [4356d8a](https://github.com/JTM-rootstorm/SwARc/commit/4356d8a9ce94107d816740e0a4fb93ef2a87cbbe) backend bounds and readbacks | 8a13d07 | Partial: readback sizing and deferred clears; console program interfaces not imported | GPU readback tests for BGRA and float formats, release with deferred clear, remaining lifetime audit |
| [6ddbbbd](https://github.com/JTM-rootstorm/SwARc/commit/6ddbbbddb8286efa25a0ec3bc9b6456fb5699acc) COM texture binding refs | — | Overlap with fork's SurfaceRefTarget implementation; review before merging | Reference counting and texture lifetime tests |
| [a2da6a0](https://github.com/JTM-rootstorm/SwARc/commit/a2da6a06dacb39c96cba8906d7873f5b8a782d5c) DXVK-native backend | — | Pending | Native Windows reference backend design; viewport/scissor and readbacks |
| [6c0213a](https://github.com/JTM-rootstorm/SwARc/commit/6c0213a903), [b087d73](https://github.com/JTM-rootstorm/SwARc/commit/b087d7335a), [b7c6d65](https://github.com/JTM-rootstorm/SwARc/commit/b7c6d65f67) explicit fixed-function draws | — | Pending coordinated migration | Adapt shared device interface and frontends together; retain fork's mixed shaders/instancing |
| [8fb04f8](https://github.com/JTM-rootstorm/SwARc/commit/8fb04f853a), [2f4c76d](https://github.com/JTM-rootstorm/SwARc/commit/2f4c76d8ab) submission improvements | — | Pending | Review dependencies; benchmark only after fidelity is established |

This is an initial ledger, not a completed audit of the 343 upstream commits. Further CPU, Win32 HLE, runtime, and graphics commits still need review. Console-specific changes are out of scope unless they improve shared code.

## Windows work outstanding

- Port or import tested Windows host changes for CMake/toolchain, virtual
  memory, fault/exception handling, stack switching, threading, timing
  and filesystem services. **Done** (fourth integration pass); a
  reproducible CI job remains.
- Use SDL_GPU with SPIR-V/Vulkan on Windows; do not select the Metal
  backend. **Done**: `gpu_frame` runs on Vulkan in `build/win64`; Metal is
  not a Windows build dependency.
- Establish native x64 Windows compilation and automated tests; add a
  Windows host build job once dependency installation is reproducible.
  **Build and tests done** (56 tests); CI packaging is outstanding.
- Compare original game D3D9 frames with recompiled Vulkan frames and use
  shader/graphics regression cases. **Pending**: a real 32-bit Direct3D 9
  project now builds and creates its window against this branch in a
  temporary copy, but its own startup stops before `Direct3DCreate9` (the
  same boundary as its pinned run), so there is still no real-game frame
  comparison; the synthetic D3D9 and SDL_GPU frame tests are the current
  baseline. Do not optimize or add enhancements until that comparison
  exists.

## Test status

The fourth-pass host is real, not assumed: MSYS2 UCRT64 clang, CMake 4.4,
Ninja, SDL3, glslang and ffmpeg from one prefix; `build/win64` builds the
library and all tests. `ctest -C RelWithDebInfo` passes 56/56, including
the Vulkan frame tests, the x87/SSE/lift oracles and the runtime fixtures.
A reproducible CI job and a real game-frame comparison remain outstanding.

## Second integration pass

The [complete commit inventory](SWARC_COMMIT_INVENTORY.md) tracks all 343 upstream commits, with title-based triage and source-level backports identified separately. The new commits add D3DX mip bounds, atomic XCHG, signed bit offsets, operand-sized PUSH/POP, TEXTMETRICA layout, truncated ADPCM and reverb fixes, VirtualAlloc/VirtualFree guest semantics, SSE FTZ/DAZ, SDL window visibility, Miles input validation, MSVC synchronization object lifetimes, guest allocator bounds, named object collision handling, GL image bounds, HLSL frontend validation and DirectDraw mipmap limits. No native Windows host port is implied. Most upstream tests remain to be adapted; the HLSL frontend test was copied and registered. All these changes are build/runtime unverified.

Pending high-value work: lifter jump-table analysis; full SDL_GPU/graphics-state migration and batching; native Windows reference backend and host platform abstractions; Win32 thread lifetime and PE loader; remaining shader/CPU oracle tests. Avoid copying SwARc's differently structured runtime wholesale. Preserve x86recomp's game-specific improvements and shared-heap optimizations.

## Third integration pass

- 78dfbde: SwARc 849f574a76 — copy exception dispatch state before nested handlers can invalidate it.
- 22c17a9: SwARc 8fb04f853a — SDL_GPU staging upload ring, fence-retired ranges, up to 32 submissions. Immediate submission behavior retained. Test ring wrapping, growth, texture/cube uploads and vertex/index copies before enabling command buffer batching (2f4c76d8ab).
- 4277346: SwARc 8941fbf6ec, 99d87a8fef, e952314855, 80392eb0b4 — x64 TEB last error, unwind stack/prefix handling and EIP-relative addressing. The fork's x64 segment model still lacks upstream FS support.
- 03c4291: follow-up 1623a74ec1 — bounded, matched shader control blocks checked before recursive coverage analysis, additional malformed-bytecode cases.
- b38c616: standalone [HLSL test project](tests/portable_hlsl/README.md) for Windows or Linux; no root runtime dependencies. It has now been built and run on Windows.
- 05e1e72: follow-up 4356d8a9ce — render target release, stale pass pointer invalidation, checked readback sizes; quote capture-test paths.

## Fourth integration pass: native Windows x64

The Windows host is now real, not assumed:

- **Build**: MSYS2 UCRT64 clang 23, CMake 4.4, Ninja, SDL3, glslang and
  ffmpeg from the same prefix; `RECOMP_LLVM_ROOT` and `RECOMP_GLSLANG`
  point at it. `CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS`, one output directory
  for executables and DLLs, `ws2_32`, and no POSIX-only link flags.
- **Host layer** (`platform.cpp/.h`): VirtualAlloc guest arenas with
  64 KiB reserve granularity and 4 KiB commit, lazy-page protection,
  vectored access-violation handling and `RedirectToCall`, fibers for the
  guest main stack, `_beginthreadex` host threads, high-resolution
  waitable timers, MMCSS "Pro Audio" for real-time audio threads, and
  `GmTime`/`LocalTime`/`TimeGm` wrappers in place of POSIX `*_r`/timegm.
- **HLE**: Windows CRT descriptors and binary I/O, `std::filesystem`
  directory lookup, KUSER_SHARED_DATA for 32-bit guests, file-mapping
  views read/written through the arena, WinSock socket types and ioctls,
  profile INI reads and the global profile flush, user32 menu and IMM32
  handlers, SEH delivery of `int1`/`int3`, and lazy loading of companion
  HLE DLLs. A game refers to no HLE symbol, so the PE loader would
  otherwise leave every module unloaded; `CallThunk` loads
  `librecomp_<module>.dll` beside the executable the first time an import
  from it is called. COM objects the guest leaks are destroyed at the end
  of `RunProcess`, while those modules are still loaded; otherwise the
  table's CRT destructor would run their destructors after the module
  statics they use are gone. A Bink movie behind a file handle is a view
  of the file's pages, not a copy, as on the POSIX hosts. The
  `<ID>_TRACE` switch enables the per-call HLE trace.
- **Lifter/dispatch**: code ranges come from every executable PE section,
  not only `.text`; the entry point must resolve to a lifted function.
  An indirect jump to the host's return sentinel leaves the lifted
  function (a hand-written handler unwinding its own frame), and a
  delivered `int1`/`int3` falls through to the code after it because a
  guest handler can continue execution there. A manifest `returns VA`
  clears Ghidra's no-return flag for a helper whose last block reaches a
  separate continuation function; without it callers stop at the call and
  a slow path traps after returning.
- **Shared memory**: `GameConfig::shared_memory` seeds pagefile-backed
  named mappings before the guest entry point, so a game that only opens
  a block its separate retail launcher would have created can start from
  the recompiled launcher.
- **Filesystem paths**: runtime strings are Windows-1252 while this
  toolchain's narrow `std::filesystem` paths are UTF-8; directory listing
  and creation go through the wide form, so a data directory whose names
  are outside UTF-8 starts instead of aborting on a path conversion.
- **Guest environment**: a fixed Windows user profile (`USERPROFILE`,
  `APPDATA`, `LOCALAPPDATA`, `ALLUSERSPROFILE`, ...) is seeded, since
  save-path discovery begins with those variables.
- **Direct3D 9**: `A16B16G16R16` render targets, same-format render-target
  readback (`GetRenderTargetData`), `UpdateSurface` from system memory,
  and volume textures reported unavailable when the backend has no 3D
  texture support. `WaitForMultipleObjectsEx` is the non-alertable wait,
  and the `LockFile` family succeeds for single-process overlay saves.
- **user32**: class atoms resolve to their registered classes, so an ANSI
  `CreateWindowExA` can create a class registered by `RegisterClassExW`;
  `CREATESTRUCT` strings are converted to the class procedure's encoding;
  `FindWindowW`, `SetWindowTextW`, `GetWindowTextW`/Length and
  `GetWindowThreadProcessId` are implemented.

Verification: all 56 tests pass in `build/win64` with
`ctest -C RelWithDebInfo`, including guest memory, nine 32-bit PIE
runtime fixtures (entry/ExitThread with the 16-bit PUSHF/POPF word forms
and KUSER_SHARED_DATA, file and mapping I/O including a launcher-seeded
named mapping, threads and interlocked
operations, binary CRLF/INI reads and the global profile flush, code in a
second executable section, mixed ANSI/Unicode window classes, an `int1`
handler that continues with an edited CONTEXT, scoped lifting with
captured bytes and checked call/return continuations, and a Direct3D 9
device driven through guest COM calls, including a `D3DXCompileShader`
vs_2_0/ps_2_0 pair with vertex and pixel constants, a managed vertex
buffer, an index buffer, an indexed draw, and a texture uploaded through
LockRect and sampled by a pixel shader, up to a presented frame), x87,
SSE, lift semantics and flags, the HLSL front end and bytecode
translator, and the portable HLSL suite. The x87 hardware oracle accepts
its documented 1-ulp transcendental tolerance when the host's underflow
flags and tags follow that 1-ulp difference; exactly equal values still
require exactly equal state.

A real frame now goes through the SDL_GPU device on this host
(`gpu_frame`, Vulkan): fixed-function state, a CPU-uploaded texture, a
textured quad, a 2D blit, present, and back/front-buffer readback with
exact pixel checks. The same frame draws with a translated Direct3D 9
shader pair (HLSL -> GLSL -> SPIR-V, a POSITION stream input, a COLOR
varying and a sampler register), so the programmable path is exercised
on a device too. The test skips (CTest 77) on a host without a usable
GPU device. A handle's Bink movie is a read-only view of the file's
pages, not a copy, on Windows too (`CreateFileMapping`/`MapViewOfFile`
from the guest's CRT descriptor); the 512 MB sparse-file test now runs
there: 0.7 ms to open, 8 bytes read, peak memory +540 KiB.

### Real-game validation

A 32-bit Direct3D 9 title's project (pinned image, symbols and reference
outputs; outside this repository) was copied to a temporary tree and
built against this branch; the original project was only read. Its
lifted-code pilot passes. Re-lifting its pinned pilot scope keeps 96
functions and 595 instructions, and its 14,365-function menu scope keeps
all 196,143 instructions in the same order; the generated text differs
only in the expected lifter changes (XMM entry/spills, flag-liveness
spills and the DF-aware 16-bit PUSHF/POPF form). The menu launcher
registers its window class, creates and shows its window, removes the
system menu, registers drag/drop and refreshes its profile cache. It
then reaches the same game-side boundary as the project's pinned run: a
null object write after the profile refresh, with the same registers.

Re-lifted at full scope, the same title builds and runs through its own
Direct3D 9 path on this host: it presents the startup movies' first
frames, the title screen, offline sign-in and profile/config writes under
the per-user overlay, character creation, difficulty selection, the first
level load and its prologue cutscene. The run used the project's own
offline LIVE handlers; the runtime changes it needed are the generic ones
listed above (wide directory listing, the Windows user environment block,
`A16B16G16R16` render targets, render-target readback, `UpdateSurface`,
`WaitForMultipleObjectsEx` and the byte-range locks). The original game
and project trees were only read; a file-list, size and timestamp
snapshot of the game directory is unchanged.

Known gaps, deliberately recorded rather than hidden:

- Window titles and class names are stored as Windows-1252 narrow strings,
  so a title outside that character set is lossy (the fixture only
  requires round-tripping within the same process). A UTF-16 title store
  would remove the limitation.
- `gpu_frame` covers the fixed-function, 2D and translated-shader paths on
  the SDL_GPU device; `runtime_d3d9_frame_fixture` covers the Direct3D 9
  and D3DX9 HLE through guest COM calls (fixed-function, a compiled
  vs_2_0/ps_2_0 pair, an indexed shader draw from managed vertex and
  index buffers, and a LockRect texture sampled by a pixel shader) up to
  a presented frame, checked from the BMP PresentFrame saves. The
  real-game run now produces frames from the title's own Direct3D 9 path
  (startup, menus and the first level), also captured as BMP; an exact
  pixel comparison against the title's reference output remains
  outstanding, and the native D3D9 forwarding backend remains
  outstanding.
- The lifter's generated output changed (a jump to the host return
  sentinel leaves the lifted function, 32-bit `int1`/`int3` fall through,
  and the 16-bit `pushf`/`popf` forms now lift). Game projects must
  re-lift and diff their `generated/` before updating.
- A PE whose code sections are encrypted on disk until a vendor loader
  runs cannot be validated from a static lift: the encrypted bytes decode
  as garbage and the entry point is the loader stub. Running such an image
  through the recompiler needs a decrypted image of the same build; the
  lifter is not meant to execute the vendor's decryptor.


## Fifth pass: D3D9 resource and readback correctness

Checkpoint: `archive/windows-x64-56-tests` at `03b8c8c824a903950f1e5aac6f5a601fa5269f26` preserves the locally reported 56-test baseline. The four commits below were built and run on native Windows x64 in the existing `build/win64` configuration; results follow the verification checklist.

- `d07469d`: track offscreen locks, reject copies with locked surfaces, accept SYSTEMMEM offscreen sources in UpdateSurface, use accounted LevelMem allocations, avoid allocating unused DEFAULT texture shadows, protect existing shared lock shadows from in-flight writes, and distinguish NO_DIRTY_UPDATE from READONLY. GetRenderTargetData now checks locked offscreen destinations and returns E_OUTOFMEMORY for failed level allocations.
- `3636f55`: preserve source alpha in SDL_GPU synchronous and ticketed readback; keep opaque alpha for XRGB/front/back surfaces; validate mip levels.
- `8b63464`: extend the existing guest D3D9 frame fixture with offscreen lock and unlock error cases, GetRenderTargetData exact alpha readback, invalid UpdateSurface rectangles, locked-source rejection, and sampled offscreen uploads. The 64x64 screenshot checks remain.

### Verification requested

Rebuild the existing Windows configuration and run CTest, especially `runtime_d3d9_frame_fixture` and `gpu_frame`. The new guest fixture exit codes 20–30 identify the new resource checks. Compare the actual alpha value against 0x40203040 if exit 25 occurs. Run the real-game smoke test again. Do not weaken the pixel checks to hide a regression. The new fixture exercises only a subset of the D3D9 resource rules.

### Verification result

The existing RelWithDebInfo configuration reconfigured and compiled
cleanly on native Windows x64. `ctest -C RelWithDebInfo` passes 56/56;
`gpu_frame` and `runtime_d3d9_frame_fixture` both pass.

The first fixture run aborted during process shutdown in
`com::Shutdown`. The shutdown walk could release a texture's level
surface before its texture, after which `Texture::~Texture` released the
same guest block again. The texture destructor now releases a level
surface only while it is still registered, so an owner's cleanup cannot
double-release a child already removed by shutdown. The guest-facing
`Release` path still treats an unknown object as fatal.

With that fix, the fixture's new exit codes 20–30 all pass: offscreen
lock exclusion and double-unlock rejection, `GetRenderTargetData` with a
locked destination, exact A8R8G8B8 alpha `0x40203040`, `UpdateSurface`
from a SYSTEMMEM offscreen source, invalid-rectangle rejection, and the
partial upload sampled as magenta. The original 64x64 screenshot checks
are unchanged.

The real-game smoke in the temporary tree, with anti-aliasing, anisotropy,
ray tracing and scaling disabled, reached the title, offline sign-in, the
character and difficulty screens and the first-level intro movie. There
was no fatal error or COM lifetime failure; the title's own D3D9 path
produced the captured frames. The 1,478-file game-directory snapshot is
unchanged. Startup and level loading produced hitches up to 12.3 s,
including the watchdog's 5.3 s no-present report, in the same class as
the preserved baseline's load stall; neither corrupted the rendered
frames.

### Remaining gaps

Native D3D9 reference forwarding and real-game pixel comparisons remain outstanding. LockFile-family HLE is still a placeholder; implement guest handle and byte-range semantics with tests rather than blindly applying host file locks to shared overlays. UpdateTexture dirty-region/shadow behavior, FillLevel's failure path, standalone destination surface support, and the shared heap's exhausted-rename behavior need further review. Command-buffer batching and fixed-function interface migration should follow GPU regression verification, not precede it. Windows CI has not been added in this pass.

## Sixth pass: texture synchronization, file ranges, GPU regression coverage and CI

Last locally verified checkpoint: `archive/windows-x64-resource-verified` at `165a78782e3fea4981a763c3dad8aad80b7fe3ba` (56/56 tests and first-level intro, as recorded in the fifth pass). The combined changes below were then locally verified at `3892f3c`: 56/56 tests, green hosted CI and a new real-game smoke run (see "Local verification result").

- `3806f56`: UpdateTexture checks device/format/mip dimensions and locked resources before writing, matches source dimensions instead of just level count, keeps existing/dynamic destination shadows coherent, and refuses unsafe shared-memory renames. FillLevel returns failure and D3DX loader releases the failed texture. Whole initialized levels are still uploaded; exact dirty-region tracking and autogen semantics are not complete.
- `7a61e56`, `b2932fd`: per-guest-path shared/exclusive range locks, exact unlock, read/write/ReadFileEx conflict enforcement, duplicate file-object lifetime and release outside the handle table mutex. Filetext fixture exit 21–30 tests these cases. This is guest-local synchronous bookkeeping: overlapping LockFileEx fails immediately even without FAIL_IMMEDIATELY; true async blocking/cancellation, sharing flags, cross-process and alias identity, mappings and non-HLE I/O are not modeled. Compare the duplicate and shared-lock semantics against native Win32 where practical.
- `925941e`: UpdateSurface now supports standalone DEFAULT offscreen and render-target destinations; SDL_GPU uploads/fills A16B16G16R16 with native 8-byte pixels.
- `1137b79`, `c9dbdf2`, `875ad2f`: guest D3D9 fixture exit 31–37 checks mip matching and lock shadows; exit 38–41 checks standalone partial-copy placement and untouched pixels. gpu_frame checks full RGBA16 channel precision, a 40 MiB staging-ring wrap with 10 distinct targets, depth/stencil acceptance and rejection, and source-alpha blend with one-channel rounding tolerance. Earlier screenshot checks are retained.
- `555ff0c`: GitHub Actions Windows UCRT64 workflow plus ci/windows-x64.sh. Hosted headless jobs explicitly omit gpu_frame, runtime_d3d9_frame_fixture and runtime_wide_window_fixture; those must run locally. Initial CI runs were in progress when this pass was authored. Dependency versions are rolling, so compare with the previously tested local toolchain; no successful hosted build is claimed yet.
- `452255b`, `875ad2f`: adapt SwARc 3c396d318e DOS wildcard semantics using bounded rolling-row matching, and 828a883a3e native-oracle sequencing (x87 and applicable 32-bit flag tests; newer BMI test section is absent). Tests included.

### Local verification checklist

1. Pull stabilization/windows-x64 with a fast-forward only, preserving any local changes separately. Rebuild the existing build/win64 configuration, then run all CTest cases with --output-on-failure; list tests and report skips, not just the count. Run runtime_filetext_fixture, runtime_d3d9_frame_fixture, gpu_frame, win32_text, lift_semantics and x87_fast individually if needed.
2. Check the new guest exit codes; if the GPU test fails, print actual/expected colors and capture the earliest incorrect operation. Validate mip copy/lock-shadow behavior against native D3D9; exercise standalone render-target UpdateSurface and the actual Vulkan texture readback. Validate both successful and failed range operations against Win32. Do not weaken expected results or remove tests merely to pass.
3. Repeat GPU tests under Vulkan validation when available. Check the ring across wrap, growth, target switches, multiple textures and readback fences. Record whether native GPU tests actually executed. Run the game smoke test with enhancements off and compare captured frames and load timings against 165a787 and the original game. Do not modify original assets.
4. Review GitHub Actions runs, fix package/toolchain or headless-specific issues without silently excluding CPU or shader tests, and upload/report logs. Commit changes and results to this branch.

### Local verification result

The branch was fast-forwarded to `3892f3c4f7e54c9adb256e83f77b34a57b40d746`
with `archive/windows-x64-resource-verified` left at `165a787`.
`build/win64` (RelWithDebInfo) rebuilt and the complete CTest suite passed
**56/56** in 68.77 s. The GPU and D3D9 tests actually executed rather than
being skipped: `gpu_frame` (10/10 Vulkan checks), `runtime_d3d9_frame_fixture`
(exit codes 31-41, including mip matching, lock shadows, standalone partial
copies and untouched pixels), `runtime_filetext_fixture`, `win32_text`,
`lift_semantics`, `x87_fast`, `hlsl_bytecode`, `hlsl_capture_position` and
the rest of the HLSL suite. A separate 10-run `gpu_frame` and 5-run D3D9
fixture pass under `VK_LAYER_KHRONOS_validation` produced no validation
diagnostics.

GitHub Actions run
[46539403759](https://github.com/JTM-rootstorm/x86recomp/actions/runs/46539403759)
is green at `3892f3c`: 53/53 headless tests. The workflow deliberately
omits `gpu_frame`, `runtime_d3d9_frame_fixture` and
`runtime_wide_window_fixture`; those are covered by the local runs above.

A zero-length byte-range lock differs from the previous implementation:
native `LockFile`/`UnlockFile` with a count of 0 succeed without taking a
range, and the guest state now matches that. `filetext.c` exercises the
case, and `kernel32_file.cpp` tracks it without an exclusive owner. Native
Win32 probes also confirmed exclusive and shared conflicts, exact unlock,
owner-only unlock, duplicate-handle lifetime and the zero-length rule.
Native D3D9 probes on the NVIDIA adapter confirmed valid mip-subchain
`UpdateTexture` and partial `UpdateSurface` placement. Native accepts some
mismatched or locked `UpdateTexture` calls with `D3D_OK` but leaves a
render-target destination unchanged; the runtime keeps rejecting them
because accepting a no-op would hide a real state error.

The real-game smoke test (the separate game project, anti-aliasing,
anisotropy, ray tracing and scaling off) reached the first-level intro
movie. The earlier 12.3 s level-load hitch class remains; no fatal error,
COM lifetime failure or asset modification occurred. Two game-side gaps
remain visible and are not caused by this pass: audio is silent because
the game project supplies a silent XAudio2 compatibility graph, and the
interior room shell is black while characters and props render. The shell
is not culled (a magenta override fills it), so it is being investigated
as a shared D3D9/HLSL/Vulkan accuracy issue before any game-specific
workaround is considered.

### Interior room shell: investigation status (unresolved)

The real-game smoke run reaches the first level, but the interior room
shell (walls, floor and ceiling) renders black while characters, beds,
doors and other props render. The shell is drawn: a temporary
final-colour override fills it, so this is not culling or missing
geometry. No game-specific change was made for it; the shared D3D9,
HLSL and SDL_GPU/Vulkan paths remain the first suspect.

The draw state was sampled with a temporary, env-gated trace in
`d3d9_draw.cpp` (sampler objects and formats, CPU-shadow centre texels,
float render-target readback, pixel/vertex constants, bool registers and
blend/depth state). The trace was removed again so the verified tree stays
clean. What it established:

- The shell's 12-sampler standard-material shader binds real compressed
  diffuse and normal maps, a real A8R8G8B8 in-scattering LUT on sampler
  4, a real A8R8G8B8 extinction LUT on sampler 5, and the game's black
  1x1 default to the self-illumination sampler. The 256x1 extinction LUT
  is a gradient (its centre texel is black, its first texels are not),
  so a centre-only sample is not representative.
- The A32B32G32R32F histogram target read on sampler 12 has a nonzero
  alpha (about 4.1 in the hero-select scene), so the shader's final
  multiply by that alpha is not what blacks the shell.
- The shader's last stage blends the lit colour with an atmospheric
  colour using the diffuse-map alpha, then selects the pre-fog colour
  when the view distance is inside the atmosphere's range. The
  atmospheric inputs are a sun/view angle, reciprocal close/far fog
  distances and a close-fog colour (`c66`-`c68`), the in-scattering LUT
  (`s4`) and the extinction LUT (`s5`). The exact constants and LUT
  samples at the first room-shell draw were not captured before this
  pass stopped.

Next step: capture that first shell draw's constants and LUT samples,
then replay the same shader bytecode, constants and textures through
native D3D9 and through this runtime and compare the first differing
operation. Fix the shared translator or state handling and add a D3D9
fixture with the regression; only if the inputs themselves are proven
game-data errors should the game project carry a workaround. Audio
silence is separate: it is the game project's silent XAudio2
compatibility graph, not a rendering-accuracy defect.

### Deliberately deferred

The large SwARc command-buffer batching commit (2f4c76d8ab) has not been merged. SDL command-buffer acquire/record/submit must obey the acquiring thread's ownership; this runtime currently permits calls from multiple guest threads protected by a recursive mutex. A mutex alone is insufficient for retaining a command buffer across arbitrary calls. First verify the ring, then design a render-thread ownership model or safe scoped batching with submission at readbacks, present, destruction and ring pressure. Do not enable batching merely to reduce load hitches. The explicit fixed-function state migration and programmable native D3D9 reference backend remain pending; they require coordinated API/ABI changes. Real-game pixel equivalence is still unverified. Broader upstream inventory remains incomplete.

## Seventh pass: review follow-up for 86a30fc (D3D9 capabilities and compressed uploads)

The worker's sixth-pass verification was recorded at 9c6b1a2 (56/56 local tests); 203d97a documented the interior shell investigation and passed hosted CI. The subsequent 86a30fc feature commit is preserved at `archive/pre-d3d9-review-fixes`. The changes below were source-level fixes at the time of writing; the eighth pass then verified them locally and fixed the defects it found.

- `d66cf00`: centralize D3DX surface writes through WriteSurfacePixels, LevelMem, RenameLevelIfInUse and UploadLevel. Reject locked destinations, check source rect and pitch with 64-bit arithmetic, stage inputs before modifying destinations, handle allocation failure, preserve matching-format bits and destination offsets, allow compressed edge blocks (including small mips). Compressed resampling/recompression, palettes and full D3DX filtering/color-key semantics are not implemented; uncompressed cross-format conversions still rely on the existing limited DecodePixel/EncodePixel implementations.
- `31518f6`: restore zero-size query polling, validate flags/size, return deterministic idle data and latch the conservative occlusion fallback at Issue(END). Neither EVENT completion nor occlusion sample counts are tied to GPU fences/queries yet. Microsoft documents zero-size polling and initially signaled query state: https://learn.microsoft.com/en-us/windows/win32/api/d3d9/nf-d3d9-idirect3dquery9-getdata and https://learn.microsoft.com/en-us/windows/win32/direct3d9/queries.
- `8abbd01`: store bytecode hash on each Shader after token fixups, retain the historical hash convention, serialize diagnostic initialization and output, buffer per frame, add render targets, viewport, sampler states, render states and relative constant ranges. Set `<ID>_DRAW_STATE_SYNC=1` for immediate log output. CPU shadow inspection is labeled as such; not a GPU readback. Diagnostic locking does not make concurrent mutation of the underlying guest D3D device safe.
- `e5eef7c`: suppress effective color write masks for NULL target slots without modifying guest state; reject NULL sampling; restore masks after switching attachments. NULL still uses dummy BGRA storage and clears can touch that inaccessible storage; it is not a native color-less GPU pass. L8 ordinary textures unchanged; L8 render-target BGRA approximation is now disabled by default because its write/sample semantics are unverified. Set `<ID>_APPROX_L8_RT=1` to reproduce the previous approximation for A/B investigation. D32 integer depth is consistently rejected at capability checks and explicit/automatic creation/reset, because SDL_GPU D32_FLOAT is not an exact equivalent. Standalone RT/depth allocation failure no longer publishes a successful empty surface. Backend-specific capability probing, genuine L8 rendering and compressed vertex-sampler verification remain pending.
- `4474871`: add D3DX9.35 alias and guest fixture checks for exact DXT1 blocks on 4x4, 2x2 and 1x1 mips, locked destination rejection, insufficient pitch, overflow, and NULL sample/state contract. Exit codes 42–54 include query and upload cases.
- `a21360d`: fix attempted hosted C compiler configuration using UCRT GCC for C and Clang for C++; explicitly install gcc and retain CMake configure logs. Previous run 46746286349 failed before project compilation because clang.exe treated C files as C++. No green run of this fix is claimed yet.
- `9db7eca`: extend fixture with a NULL depth prepass followed by real color target rendering, testing depth rejection/acceptance and restored color masks (exit 55–60); preserve texture audit logging with accurate destination coordinates and include VS integer/boolean constants.

### Local verification handoff

Build the existing native Windows configuration and run the entire test suite with output on failure. Run `runtime_d3d9_frame_fixture` and `gpu_frame` directly if necessary, and record actual executed vs skipped tests. New fixture exit codes 42–60 isolate query polling, compressed uploads and NULL depth pass. Validate DXT copies and HRESULTs against native D3DX where possible; test compressed vertex sampling with a real shader on Vulkan. Check both ordinary L8 texture sampling and the L8 opt-in on the existing game with matching scene/graphics settings. If the game now fails because L8 is unavailable, use the opt-in only as a diagnostic baseline; implement actual luminance write/read semantics against a native D3D9 oracle before advertising it unconditionally. Verify NULL depth updates and ordinary color output, then re-run the interior-shell capture using the improved logs. Check hosted CI and fix any remaining compiler or dependency issues. Do not treat a hosted headless run as GPU verification. Do not modify game assets or weaken meaningful pixel checks.

### Further investigation

The pre-existing D3DXFillTexture path sampled only the center for levels above 65,536 texels and used the 8-bit EncodePixel helper even for high-precision/float textures. The eighth pass fixes that path and tests it; native D3DX confirmed the expected per-texel and precision behaviour. Full native occlusion/event queries, native depth-only targets, true L8 rendering, backend capability probing and remaining SwARc integration are outstanding. No change in the seventh or eighth pass is claimed to resolve the game's interior-shell rendering issue without a comparable native frame capture.

## Eighth pass: local verification of the 86a30fc follow-ups

The branch was pulled to `823da234e6b37ac9e89e35bcb3c74d4b63c7656e`,
the expected review head. `archive/pre-d3d9-review-fixes` preserves
`86a30fc`, and `archive/windows-x64-resource-verified` remains at
`165a787`.

### Build and test result

A fresh native Windows x64 `RelWithDebInfo` configuration was built in
`build/win64` with Ninja, UCRT GCC 16.2.0 for C and Clang 23.1.5 for C++
(the same split as the hosted workflow). The complete CTest suite passed
**56/56 in 94.64 s**. `runtime_d3d9_frame_fixture` executed and passed
with the normal exit code 42; it covered query polling, zero-size
`GetData`, viewport-stable occlusion results, DXT1 edge and small mips,
invalid pitch/overflow/locked-destination rejection, the NULL depth pass
with restored colour write masks, and D3DXFillTexture. `gpu_frame`
passed all 10 internal Vulkan checks. `runtime_filetext_fixture`,
`win32_text`, `lift_semantics`, `x87_fast`, the HLSL suite and the
remaining tests passed; no applicable test was skipped.

Hosted run
[46748917325](https://github.com/JTM-rootstorm/x86recomp/actions/runs/46748917325)
is green at `823da23`, and the follow-up run
[46762973549](https://github.com/JTM-rootstorm/x86recomp/actions/runs/46762973549)
is green at `7bd151e` (53/53 headless each time; the three GPU/window
tests remain local-only and are covered by the runs above).

### Defects found and fixed

1. **HLE companion lookup.** `CallThunk` only consulted the handler
   registry when `LoadCompanion` returned true. `d3d9.dll` and
   `d3dx9_35.dll` share `librecomp_d3d9.dll`; once the first import had
   loaded it, the second module's `LoadCompanion` did nothing and its
   handlers were never resolved. The expanded fixture calls
   `D3DXLoadSurfaceFromMemory` before `D3DXCompileShader`, which made
   `D3DXCompileShader` a fatal unimplemented import. `CallThunk` now
   always looks the handler up after attempting the companion load. The
   fixture order is a regression test for this case.
2. **D3DXFillTexture accuracy.** The old path called the guest callback
   once at the centre for levels above 65,536 texels, replicated that
   colour, and ran every result through the 8-bit encoder. It now calls
   the callback for every texel of every level and writes float,
   half-float and 16-bit formats at their own precision. L8 and A8L8 use
   D3DX's Rec.709 luminance conversion, rounded up. `D3DXFillTexture` is
   also aliased for `d3dx9_35.dll`. The fixture verifies the callback
   count and first texels for 257x256 A32B32G32R32F, 64x64
   A16B16G16R16 and 64x64 L8.
3. **Draw diagnostic frame numbers.** The SDL_GPU device inherited
   `FrameSerial() == 0`, so the new per-frame diagnostic buffering never
   saw a frame change and only flushed when a stdio buffer filled. The
   SDL_GPU backend now increments an atomic serial on `Present`, and
   `DRAW_STATE` flushes each frame unless `<ID>_DRAW_STATE_SYNC=1` asks
   for immediate output.
4. **Fixture exit-code collision.** Exit code 42 is the fixture's normal
   success code, but the first query failure also used 42; a stale
   screenshot could have masked it. That failure now uses 61, and the
   new FillTexture checks use 62-68. Exit codes 43-60 keep their earlier
   meanings.

### Native D3D9 and D3DX checks

- **L8.** Native D3D9 accepts `CheckDeviceFormat`,
  `CreateTexture(D3DUSAGE_RENDERTARGET)` and `SetRenderTarget` for L8.
  `Clear` and a pixel-shader draw store the **red** channel only: clear
  red becomes `0xFF`, green and blue become `0x00`, and 50% grey becomes
  `0x80`. `GetRenderTargetData` to an L8 SYSTEMMEM texture works;
  `CreateOffscreenPlainSurface` with L8 SYSTEMMEM returns
  `D3DERR_INVALIDCALL`. D3DXFillTexture's L8 conversion is different: it
  uses Rec.709 luminance rounded up (red 55, green 183, blue 19, 50%
  red 28). The BGRA render-target approximation therefore does not
  implement either the red-only render semantics or the correct sample
  replication. It stays disabled by default; accurate L8 needs a
  red-semantics target and a sampler/write path that replicates red (for
  example R8_UNORM plus a shader or backend swizzle), not another BGRA
  approximation.
- **D3DXLoadSurfaceFromMemory.** Native D3DX on the NVIDIA adapter
  accepted a locked destination, an undersized source pitch and a
  huge/overflowing source rectangle with `D3D_OK`; it does not validate
  those cases. The runtime keeps rejecting them because accepting them
  would hide a real state error. Native also recompresses a small
  compressed mip when the source rectangle is not block-aligned, while
  the runtime copies the exact source block; the fixture covers the
  exact-block contract.
- **NULL texture sampling.** Native `SetTexture` accepts a D3DFMT_NULL
  texture with `D3D_OK`; the runtime still rejects it conservatively.
  The game did not exercise this case.
- **D3DXFillTexture.** A 257x256 A32B32G32R32F fill made 65,792 callback
  calls (one per texel), and the first texel matched the runtime's
  values. A16B16G16R16 produced `(512, 512, 16384, 65535)` for the first
  callback result, and L8 matched the red/green/blue and mixed values
  above.

### Real-game rendering

The real-game smoke run used the separate game project with
anti-aliasing, anisotropy and ray tracing off. It reached the first-level
prologue cutscene and rendered its walls, bookcase and characters
correctly, with no fatal error. The outfit room was not reached inside
the capture window; the cutscene and level load took longer than the
previous pass, so the black-shell frame remains the reference point from
the earlier capture.

The improved draw-state capture recorded the 12-sampler world shader
with the black 1x1 `s6`, the real `s4`/`s5` LUTs and the `c66`-`c68`
atmospheric constants. The prior RenderDoc room capture's histogram
target (`s12`) has alpha 16.0, so the final histogram multiply is not
what blackens the shell. The D3DXFillTexture calls during level load are
all small A8R8G8B8 textures, so the old centre-sample and high-precision
defects are not the room cause. No game-specific workaround or asset
change was made. The next step remains a native-D3D9 replay of the first
room-shell draw (same bytecode, constants and textures) or a longer
capture that reaches the outfit room; neither was completed in this
pass.

## Ninth pass: HLE companion loading and registry concurrency

This pass audited the whole HLE import-resolution lifecycle after the
eighth pass. The reported `LoadCompanion` race is real. Source inspection
found equivalent unsynchronised access in the handler, declared-export
and data-export registries, a pointer-lifetime problem in resolved
thunks, and call-order-dependent `GetProcAddress` results.

### Confirmed defects

1. **Loading attempt was keyed by guest DLL name.** `LoadCompanion`
   inserted the guest name into a `tried` set under a mutex, released the
   mutex, and only then called `LoadLibraryW`. A second caller for the
   same name saw that loading had been attempted and searched the handler
   registry before the loading DLL's static initialisers had registered
   anything. Different guest names that share one host module
   (`d3d9.dll`, `d3dx9_35.dll`, `d3dx9_42.dll`) could also enter
   `LoadLibraryW` separately.
2. **The handler registry was unsynchronised.** `Registry()` was a plain
   `std::map` written by `Registrar` during companion initialisation and
   read by `CallThunk`, `AddSlot`, `ImportThunk` and `ProcAddress` with no
   lock. That is a data race even when registration had already finished,
   not merely a missing wait.
3. **A cached handler pointer could be rewritten.** `AddSlot` cached
   `&it->second`; a later duplicate `Registrar` assigned a new `Def` into
   the same map node. A resolved thunk could therefore observe only part
   of the new definition, or a definition that changed between calls.
4. **The declared-export and data-export registries had the same
   problem.** `DeclaredExports()` and `DataRegistry()` were plain maps
   read and written without a lock. `DataAddress` also called its
   initialiser while holding the allocation mutex, so an initialiser that
   resolved another data export could deadlock.
5. **`GetProcAddress` depended on earlier calls.** `ProcAddress` inspected
   only the handler registry, which is empty until the companion loads.
   Resolving an implemented export before any import from that companion
   had been called returned NULL; the same call could succeed later.
6. **Failed loads had no state or diagnostics.** The `tried` set could not
   distinguish loaded, loading, failed and unloaded, stored no error, and
   was keyed by guest name rather than host module.

### Architecture

The state machines now live in `src/runtime/hle/hle_modules.h`, a
header-only internal header used by both `hle.cpp` and the new unit test.
Keeping them out of `hle.cpp` lets the test exercise the exact code the
runtime uses without a guest process.

- **`CompanionModules`** keeps one entry per host module: `Unloaded`,
  `Loading`, `Loaded` or `Failed`. The first caller transitions to
  `Loading`, records its thread id, releases the entry lock and calls the
  loader. Other callers wait on the entry's condition variable until
  `Loaded` or `Failed`; the handler registry therefore cannot be searched
  before DllMain and the static initialisers have finished. A call from
  the loading thread itself returns `InProgress` instead of waiting, so a
  re-entrant DllMain cannot self-deadlock. A failure stores the Windows
  error code and path, is reported once by the loader, and is returned to
  every later caller without retrying.
- **No lock is held across `LoadLibraryW`.** The entry lock is released
  before the loader call, and the handler/declared/data registries are
  separate shared-mutex-protected objects. A companion's static
  initialisers therefore take only the registry locks they need, never an
  entry lock or a lock held by the loader thread.
- **`KeyedRegistry<T>`** publishes immutable definitions with
  `try_emplace` under a `std::shared_mutex`. `Find` returns a node pointer
  that stays valid for the process lifetime because entries are never
  erased or assigned after publication. The first definition for a key
  wins; a duplicate with a different signature is reported and does not
  replace it.
- **`DeclaredExportSet`** uses the same shared-mutex discipline for the
  advertised export tables.
- **`DataExports`** publishes immutable definitions separately from
  per-key placement. Allocation and initialisation are split: the first
  caller reserves the aligned address and runs `init` without the
  allocation lock, other callers wait for `init` to finish and receive
  the same address, and a re-entrant request for the export being
  initialised returns its address instead of deadlocking. Exhaustion is
  reported separately from "not a data export", and an exception from
  `init` still publishes the address before propagating so waiters cannot
  hang.
- **`CallThunk`'s fast path is unchanged.** A resolved thunk still does
  one atomic table load and one atomic `Def` load with no lock. Only an
  unresolved slot enters `CompanionModules`, and `AddSlot` takes the
  handler registry's shared lock once when it creates a new thunk.
- **`ProcAddress` now waits for the companion load before resolving an
  export**, then checks data exports, handlers and declared exports. A
  handler that is registered early, while other static initialisers of
  its module are still running, is therefore not handed out before the
  module finishes loading. Resolution no longer depends on whether an
  earlier import happened to load the module. A failed load is reported
  with the host module name, path and error code before returning NULL.
- **Diagnostics**: an unimplemented call from a failed companion names the
  host module, failure detail and error code; a re-entrant import from a
  still-loading companion is a named fatal error rather than a hang.
  Non-Windows builds keep the existing assumption that HLE modules are
  linked into the process, so there is nothing to load.

### Tests

`hle_modules` (`tests/hle_modules_test.cpp`) drives the loaders and init
callbacks through gates rather than timing, so each race is reproduced
with a known state:

- eight callers race for one unloaded host module: one loader runs, the
  other seven are observed waiting, a handler is invisible until the
  loader releases, and all eight then resolve it; 1,000 later resolutions
  do not load again;
- alternating `d3d9.dll` and `d3dx9_35.dll` callers share one host entry
  and one loader call;
- six callers share a failing load, all receive its error code and
  detail, and later callers are not retried;
- a loader loads another companion and re-enters its own host: the nested
  load succeeds and the same-host call reports progress without
  deadlocking;
- a handler pointer resolved before another module's initialisation stays
  identical and valid throughout it;
- concurrent writers and readers exercise 8,000 handler keys; duplicate
  insertion is rejected and the first definition is never replaced;
- 2,000 declared exports are added concurrently and all resolve;
- a 50-round, eight-thread load stress covers successful, failing and
  already-settled modules;
- six callers resolve one data export while its initialiser is held; all
  receive the same aligned address after one init, a re-entrant request
  returns the address being initialised, a different export gets a
  different address, and unknown versus exhausted regions are
  distinguished.

The standalone test was also run 50 times in a row with no failure.

The complete native Windows x64 suite passed **57/57 in 94.61 s**
(`build/win64`, RelWithDebInfo, UCRT GCC 16.2.0 for C and Clang 23.1.5
for C++). `runtime_d3d9_frame_fixture` still passes, including the
shared-companion sequence where `D3DXLoadSurfaceFromMemory` runs before
`D3DXCompileShader`. The fixture now also calls
`GetProcAddress(d3d9.dll, "Direct3DCreate9")` before any d3d9 import and
calls the returned thunk; returning NULL fails with exit code 69.
`gpu_frame`, `runtime_filetext_fixture`, `win32_text`, `lift_semantics`,
`x87_fast`, the HLSL suite and the remaining tests all passed.

Hosted run
[46776801662](https://github.com/Bunie89/x86recomp/actions/runs/46776801662)
is green at `8a3c556` (54/54 headless; the GPU, window and D3D9 fixtures
remain local-only and were run above).

### Real-game smoke

The game project was rebuilt against this checkout and run hidden with
anti-aliasing, anisotropy and ray tracing off and a 60 fps cap.

- A 150 s run with input that entered the intro had no fatal errors,
  unimplemented imports, companion load failures, watchdog stalls or
  deadlocks. The D3D9, D3DX9, Bink and platform companions loaded through
  the new state machine; the only hitch was 2.1 s during the intro
  transition.
- A 300 s run using the longer level-transition input produced
  CPU-active no-frame periods: the watchdog reported 5, 20, 35 and 50 s
  without a presented frame, then stopped reporting, so presentation
  resumed. A separate 180 s sample of the same sequence advanced from
  25 s to 89 s of process CPU time and grew from 882 MB to 1.13 GB of
  working set throughout the stall. That is level loading and asset
  work, not a thread waiting in HLE companion loading; there was no
  fatal error or import failure. The earlier pass already recorded long
  level loads for this project.
- A capture-heavy run (one BMP every 120 frames, 1,073 files) produced
  multi-second capture stalls and one watchdog report while writing
  them; it resumed and the title frame rendered correctly. Those stalls
  are attributed to screenshot I/O.

### Performance implications

Resolved HLE calls are unchanged: two atomic loads, no mutex. An
unresolved import takes the per-module lock, waits at most for the one
load of that host, then caches the immutable handler in its slot. A
new/module-resolution call takes one shared handler-registry lock;
`ProcAddress` may load a companion slightly earlier than before, once,
which removes the previous call-order dependence rather than adding a
steady-state cost. No module is loaded twice, and a failed load is not
retried.

### Remaining limitations

- A failed companion is failed for the process lifetime. There is no
  retry flag; retrying after the first import call is fatal anyway, and a
  retry would only make failure reporting less predictable.
- Companion modules are never unloaded, as before; their registrations
  and cached `Def` pointers are process-lifetime state.
- A data export must be registered before the guest's static import is
  bound. `ImportThunk` deliberately does not load every companion at
  process start, so a data export supplied only by a not-yet-loaded
  companion still needs the game project to load it first or declare it.
  No `DataExport` is used in this repository today.
- A re-entrant import from the same host during its DllMain, before that
  handler is registered, is a named fatal error. It cannot be made to
  work without running guest code under the Windows loader lock.
- Duplicate handler keys keep the first registration and warn only when
  the definitions differ; a deliberate alias should use the same function.
- The Windows watchdog dump still has no host stack backtrace (unchanged
  by this pass).

## Tenth pass: HLE initialization barriers and failure handling

Preserved the worker's locally verified 57/57 baseline at `archive/windows-x64-hle-verified` (`a34ceb0`, hosted run 46778140591 confirmed 54/54). The follow-up commits were at `d17fff4`; this pass verified them and added the fixes described below, committed as `79a7bda`.

- `e64d91c`: stage HLE handler, declared export and data-definition registrations on the managed loader's thread; publish only after LoadLibraryW succeeds, retaining the live module handle for process lifetime. Failed loads discard the staged definitions (including indirect dependency registrations) rather than leaving dangling function pointers in the registry. A dedicated load gate serializes managed OS loads and publication; no registry or per-entry lock is held across the OS call. Loader callbacks may use settled modules but must not initiate or wait for an unsettled host, including a different host. Mapped companion slots start unresolved; CallThunk and ProcAddress prefer an already-published handler/data/declared definition and otherwise resolve through companion loading. Resolved calls remain lock-free.
- `a2d428b`: include COM class factories in the registration batch because they also store module function pointers. Data-export placement stores the initializer's exception and rethrows it to waiting and subsequent callers, never returning a failed placement as a success. Initializers cannot wait on another thread's unfinished placement. Same-thread recursive access still returns the address being initialized, as before. Add gate-driven tests for staged publication, failed registrations, successful dependency recovery, cross-host nested requests and persistent data initialization failure.
- This follow-up adds a deterministic two-thread data-export dependency cycle test and ensures allocation failure while constructing loader exception diagnostics cannot strand waiters. The portable tests exercise the production header classes; the Windows integration fixture below loads the actual companion DLLs.
- Verification follow-up: restore a game's already-published static handler as the first choice in `CallThunk`/`ProcAddress` (and seed it in `AddSlot`), report a data-export initializer failure as a named fatal error, and replace the registry rwlocks with `std::mutex` because the MinGW rwlock deadlocks under mixed readers and writers. The Windows fixture and the repeated `hle_modules` runs below cover these.

### Loader contract and limitations

The fail-closed nested-loading policy is intentional: managed companion initializers must register definitions only, and must not execute guest code that requires an unsettled module. The dedicated load gate does span the OS load; it is safe only under this managed-loader contract. Arbitrary external DllMain callbacks, external dynamic loads bypassing EnsureCompanion, other locks acquired in a custom initializer, and cyclic OS dependencies are not guaranteed safe. Startup-linked registrations outside managed loads publish immediately, as before. An allocation failure during publication after a successful OS load can leave some valid registrations visible; the successfully loaded DLL remains retained, so no published pointer is unloaded. This is not a general transaction system for arbitrary DLL side effects. Static data-import binding limitations and process-lifetime registry placement remain unchanged. No new data exports are used by the current game. A Windows-specific integration fixture now covers staged publication, failed initialization, implicit dependencies, COM factories, data-initializer failure and the real companion relationships; see below.

### Tenth pass verification

Pulled `d17fff4` (the expected commit) from `origin/stabilization/windows-x64`. The 57/57 baseline was reproduced first, then the pass was verified as follows.

**Build and tests.**

- Native Windows x64, RelWithDebInfo, UCRT GCC 16.2.0 for C and Clang 23.1.5 for C++.
- Full suite: **66/66 passed in 61.75 s** after the fixes below (65/65 in 90.50 s before the `static-fallback` scenario and the registry lock change).
- `hle_modules`: **1001/1001 runs, 0 failures, 0 hangs** (36.6 s) after the registry lock fix below. The first 50-run loop was green, but a longer repeated run found 4 failures in 1001 runs and a minimal reproducer confirmed a toolchain rwlock defect; the first 50 runs did not prove this test stable.
- Windows companion fixture: all nine scenarios were repeated **20 times with 0 failures** (22.07 s total).

**Real Windows companions.** Each scenario runs in a fresh process. The companion DLLs are loaded by the real `LoadLibraryW`/Windows loader, not by loader callbacks.

- `real-d3d`: eight threads make the first call through `d3d8.dll`; the d3d8 host loads its d3d9 dependency. The dependency's handlers resolve after the parent commit, and eight concurrent `GetProcAddress` calls agree.
- `real-audio`: eight first calls through `binkw32.dll`; the Miles (`mss32.dll`) host loads as its dependency and resolves.
- `real-input`: eight first calls through `dinput8.dll`; the XInput host loads as its dependency, resolves an ordinal, and its WMI `IWbemLocator` COM factory is present.
- `real-proc`: four threads each request the first `d3d9.dll` and `binkw32.dll` exports concurrently; both host loads complete and agree.
- `stage`: static initializers register a handler, declared export, data export and COM factory, then block inside `DllMain`. Nothing is visible while blocked; a second resolver waits; after release all definitions publish and both callers agree. The data initializer writes guest storage and the COM factory is callable.
- `fail-load`: a real DLL registers all four kinds, then returns FALSE from `DllMain`. `LoadLibraryW` fails with error 1114, the module is unloaded, no staged definition is published, the COM factory is absent, and the failure is not retried.
- `dep`: a parent companion has a real load-time import of a child, so Windows runs the child's static initializers first; a nested `ProcAddress` for the unsettled child is refused under the loader lock, the child's handler is invisible until the parent commits, and the later explicit load resolves it. The test also asserts that the child host is already loaded while the parent's `DllMain` is blocked and that the parent calls into the child.
- `static-fallback`: a game-provided static handler for a guest DLL that also has a companion mapping resolves without loading the missing companion; a failed companion load also falls back to a published static handler, including for a thunk created before the handler was registered.
- Resolved slots were called 20,000 times per thread; a diagnostic counter showed zero companion-load requests, preserving the lock-free resolved path.

**Defects found and fixed.**

*Static fallback.* The first real-game smoke after pulling `d17fff4` stopped with `FATAL: unimplemented import xlive.dll!#5297 ... companion librecomp_xlive.dll failed to load ... error 126`. The game project implements that API surface itself as a static HLE module. `e64d91c` had stopped `AddSlot` from seeding an already-published handler for any guest DLL with a companion mapping, and `CallThunk` reported the failed companion before looking in the registry. The static handler was therefore unreachable once the shared companion was absent.

- `AddSlot` seeds any published handler again; staged definitions remain invisible until commit.
- `CallThunk` and `ProcAddress` check published data, handler and declared definitions before reporting a failed or in-progress companion.
- `static-fallback` is the regression test.
- Data-export initializer failure is now reported as `FATAL: data export <dll>!<name>: initialization failed: ...` instead of escaping as an uncaught C++ exception through PE binding or `GetProcAddress`; `hle_runtime_data_failure` checks the exit code and message.

*Registry lock.* A longer `hle_modules` stress loop exposed 4 failures in 1001 runs: some runs left `KeyedRegistry` with 7999 of 8000 entries although every insertion reported success, and others produced no output; a later run hung with all threads blocked. A minimal `std::map` reproducer using the same `std::shared_mutex` hung on its first run, with stack traces showing writers in `pthread_rwlock_wrlock` and readers in `pthread_rwlock_rdlock`; the same test with `std::mutex` completed 300/300 runs. The MinGW/UCRT winpthreads rwlock behind libstdc++'s `std::shared_mutex` is therefore not safe under this mixed reader/writer load. `KeyedRegistry` and `DeclaredExportSet` now use `std::mutex`; they are not on the resolved-call fast path (a resolved import reads its slot without touching the registry), and a tree-wide search found no other `std::shared_mutex` use. After the change, `hle_modules` passed 1001/1001.

*Dependency fixture.* The parent companion originally linked the child import library without referencing a symbol, and GNU ld omits an unreferenced DLL from the PE import table, so the `dep` scenario passed without a real OS dependency. The parent now calls a child export; the test checks that the child host is loaded while the parent's `DllMain` is blocked.

**Real-game smoke.**

- After the companion fix, a 150 s hidden run with enhancements off and a 60 fps cap produced no fatal errors, unimplemented imports, companion-load failures, watchdog reports or deadlocks; the only event was a 2.26 s intro hitch.
- After the registry lock change, the rebuilt game ran for 90 s (stopped at the 90 s mark, not a full level transition) with the same result: no fatal errors, unimplemented imports, companion-load failures, watchdog reports or deadlocks; the only event was the same 2.26 s intro hitch.
- A 300 s level-transition run had reached 240 s when it was stopped at the user's request. The sampled process remained responsive, process CPU advanced from 43.6 s to 129.5 s and the working set grew from 872 MB to 1.74 GB; it is not counted as a completed smoke.

**Hosted CI.** Run `46983882692` passed on `79a7bda` (Windows x64 UCRT64, 9m18s), including the full suite with the new companion scenarios. The external-`DllMain`/external-`LoadLibrary` cases and an allocation failure during publication remain outside the managed-loader contract described above.

## Eleventh pass: loader-bar tests, registry-first resolution and the provided-DLL table

Reviewed `cb4a251` (the tenth-pass checkpoint, preserved as
`archive/windows-x64-hle-pass10`). The transaction, failure-cleanup, COM,
data-export-failure, fail-closed nested-load and lock-free resolved-call
mechanisms are unchanged.

### Defects and fixes

*Loader-concurrency tests did not prove an HLE wait.* `stage` and `dep` created the
second resolver only after the companion was already inside `DllMain`. Windows may
not schedule a thread created while another thread is in `DllMain` until that
initialization finishes, so a 250 ms sleep followed by "the resolver has not
returned" could pass without the resolver ever running. Both scenarios now create
all participating threads before the load, start them through named events, and
wait for the new `CompanionWaiters`/`CompanionLoadGateWaiters` diagnostics to show
the resolver blocked in the runtime. `stage` proves the per-host publication wait;
`dep` proves both the parent's publication wait and the dependency resolver's
load-gate wait. The waits are bounded (15 s event waits, 5 s state polls) and print
the observed state on failure. `hle_modules`' cross-host test also asserts the
load-gate wait, so the portable state machine and the real Windows loader are
covered by the same evidence.

*The first hosted run of the corrected dependency test still exposed a
thread-start race.* The docs-only follow-up run (`0544184`) failed
`hle_runtime_dependency`: a resolver thread created before the load had not been
scheduled when the loader lock was taken, so it did not reach its event wait
before the test-only companion's 15 s barrier expired. The runtime was not at
fault; the fixture assumed that creating a thread meant it was running. Each
resolver now signals a `*_ready` event before waiting for its turn, and the main
thread waits for every resolver to report running *before* releasing
`LoadLibraryW`. The resolver event waits are 30 s, the test-only companion
barrier is 60 s, and the two loader-barrier tests have a 120 s CTest timeout. A
100x local loop (1,000 scenario runs) after the change is green.

*Resolution consulted the loader before published definitions.* `ProcAddress` and
the unresolved path of `CallThunk` called `EnsureCompanion` first. A published
static handler could therefore be preceded by an unnecessary load attempt, and a
missing or failing companion could hide a handler that was already complete. Both
now check the handler registry first, use a published definition immediately, and
load or wait only when the definition is absent. `EnsureCompanion` returns without
a loader request for an already-settled host (the request counter is now advanced
only when a load or cached failure is actually consulted). Declared exports are
still allowed to trigger a load: a declaration is an advertisement, and a
companion may supply the real implementation; only after the load, or when no
companion is mapped, does a declared-only export resolve to a fatal-if-called
thunk. Published data exports are returned before any load.

Regression coverage: a seeded static handler and a thunk created before its
static handler both resolve with an unchanged `CompanionLoadRequests` count; a
game's static handler for a guest DLL whose shared companion failed still wins; an
implicitly loaded dependency resolves without another loader request; and repeated
`GetProcAddress` calls for published handlers and declared exports do not load.
`AddSlot` continues to seed an already-published handler at thunk creation.

*The pseudo-module table and the companion map had drifted.* The old pseudo-module
list had 20 guest names; `CompanionHostFor` had 21, and the runtime registered
handlers for more DLLs than either. `vcruntime140_1.dll` was the worst case: the
runtime implements `__CxxFrameHandler4`, but the guest name had no module handle
and no companion mapping, so a static or dynamic import could never reach the ucrt
companion. `detail::ProvidedDlls()` is now the single ordered source of truth:
guest name plus optional host companion. `ModuleHandle` and `ProcAddress` read it,
and `CompanionHostFor` is a lookup in it. The original 20 entries keep their
positions, so existing pseudo-handle values are unchanged. Twenty-one names were
added (the companion-backed d3d8, dinput8, dsound, xlive, xinput1_4, xinput9_1_0,
ucrtbase, msvcp140, vcruntime140, vcruntime140_1, wmvcore, sdl2 and galaxy64, plus
the runtime-only ws2_32, shell32, shlwapi, wininet, wintrust, crypt32, powrprof and
oleaut32), and the module region grew from 32 to 64 slots. The region was 2 MiB
and is now 4 MiB; it is reserved, never committed, and only used for the 32-bit
pseudo handles. `ProcAddress` now also rejects unaligned handles and handles past
the table, not just addresses below the region. XInput 1.4 and 9.1.0, which shared
the XInput companion but had no registered exports, now register the implemented
#2/#3/#4 entry points and their names, so the exposed module handles are backed by
real implementations.

The new `modules` scenario checks all 41 names for range, 64 KiB alignment,
distinctness and identity; path, case, extension and CRT API-set normalization;
invalid and unaligned handles; the guest `LoadLibraryA`/`GetModuleHandleA`/
`GetProcAddress` path through dinput8's real companion; x64 pseudo-handle
addresses; runtime-only handler resolution without loader requests; and the
supported data-export binding path (a data export published before `ImportThunk`
binds to its data address and is initialized before binding returns).

### Lazy data exports: investigation and limitation

PE import tables do not distinguish a function import from a data import; the IAT
slot is just an address and the symbol name does not carry a type. At image-map
time `BindImport` calls `ImportThunk`, which knows a data export only if its
`DataExport` definition is already published. A definition registered by a
statically linked game module is published before the image is mapped and binds
correctly (covered by `modules`). A definition that lives inside a lazily loaded
companion is registered only after that companion's `LoadLibraryW` succeeds, so a
statically imported `dll!name` bound earlier receives a function thunk. The
companion later has the real data address, and `GetProcAddress` returns it, but
the already-written IAT slot cannot be repaired safely once the guest may have
read it.

A clean fix is a larger change, not a local workaround: add an explicit
`DataExportDeclared(dll, name)` (or equivalent manifest) to the static game module,
and in `BindImport`/`ImportThunk` preload only the mapped companion for a declared
data import before returning the IAT value, then let `DataAddress` return the real
address; a failure would be fatal naming the import. Eagerly loading every
companion at process start, guessing from the symbol name, or copying the data
behind a thunk are all unsafe or introduce startup regressions. This pass therefore
keeps the documented limitation and the supported static-registration path, and
adds a regression test for the latter. No companion in this repository currently
uses `DataExport`; game projects that need one should register it in their static
HLE module until the declaration API exists.

### Verification

- Native Windows x64, RelWithDebInfo, UCRT GCC 16.2.0 for C and Clang 23.1.5 for
  C++.
- Full suite: **67/67 passed** (61.47 s in the first run; the final run took
  90.06 s on a busy host, with the same result).
- `hle_modules`: **1001/1001 runs, 0 failures, 0 hangs** (32.5 s). The table,
  mapping and load-gate-waiter additions are included.
- Windows companion fixture: all ten scenarios (stage, fail-load, data-fail, dep,
  static-fallback, modules, real-proc, real-d3d, real-audio, real-input) were
  repeated **50 times, 500 runs, 0 failures** (30.8 s) before the resolver-ready
  handshake, and **100 times, 1,000 runs, 0 failures** (62.7 s) after it.
- The corrected `stage` and `dep` runs report a nonzero waiter/gate count while the
  companion is blocked in `DllMain`, so the concurrent resolution is proven to be
  inside the runtime's wait, not merely an unscheduled thread.
- Resolved imports were called 20,000 times per thread in each real companion
  scenario; `CompanionLoadRequests` stayed constant. The slot path is unchanged: a
  resolved call reads its cached definition atomically and touches no registry.
- The real D3D8->D3D9, Bink->Miles and DirectInput->XInput scenarios pass with the
  production companions, including the implicit dependency registrations and the
  XInput WMI COM factory.

**Real-game smoke.** The existing hidden/background smoke was run with
enhancements disabled (AA, anisotropic filtering and render-target effects off).
- A fresh 90 s run produced 649 frames with no fatal errors, unimplemented
  imports, companion failures, watchdog reports or deadlocks. It logged the
  long-standing ~1.5 s startup hitch (present in earlier logs from before this
  pass) and the known ~2.3 s intro hitch.
- A scripted 300 s level-transition run completed the full duration (1274 frames).
  It hit the known level-transition/intro-video stall (~12.3 s, with the existing
  watchdog report) and recovered and continued rendering; there were no fatal
  errors, unimplemented imports or companion failures. The 1.5 s startup hitch was
  also present. This completes the 300 s run that the previous pass stopped at
  240 s, though it was terminated by the smoke timer rather than exiting on its own.

**Hosted CI.** Run `46999357041` passed on `82df248` (Windows x64 UCRT64,
7m19s), including the full suite with `hle_runtime_modules` and the corrected
loader-concurrency scenarios. The docs-only follow-up on `0544184` failed only
`hle_runtime_dependency` because of the thread-start race described above. Run
`47002412147` then passed on `63b158a` (10m34s) with the resolver-ready
handshake. The external-`DllMain`/external-`LoadLibrary` cases, allocation
failure during publication and the lazy data-export binding described above
remain outside this pass's guarantees.

## Twelfth pass: independent review of the XInput 9.1.0 ordinal fix

Commit `59d0149` was produced by an external implementation pass. Its ordinal
table is correct, but it did not build as pushed: the new fixture called
`recomp::hle::SetMainThread()`, which does not exist (the function is
`recomp::SetMainThread()`). The commit is also unsigned (`git log --format=%G?`
reports `N`), contrary to the repository rule. The corrections below are in
signed follow-up commits.

### Native export and argument reference

The real System32 and SysWOW64 DLLs were read with `llvm-readobj` and called
directly from a small native probe (not Wine, not the product):

| DLL | exports implemented here |
| --- | --- |
| `xinput1_3.dll` | `#2` GetState, `#3` SetState, `#4` GetCapabilities; `#6` GetDSoundAudioDeviceGuids is exported but not implemented |
| `xinput1_4.dll` | `#2` GetState, `#3` SetState, `#4` GetCapabilities; `#10` GetAudioDeviceIds; no DirectSound GUID export |
| `xinput9_1_0.dll` | `#2` GetCapabilities, `#3` GetDSoundAudioDeviceGuids, `#4` GetState, `#5` SetState |

Native return codes on this Windows 11 host with no controller connected:

- user indices 0-3: 1167 `ERROR_DEVICE_NOT_CONNECTED`, output untouched;
- user index 4: 160 `ERROR_BAD_ARGUMENTS`, output untouched;
- a null output pointer: 160, even for a disconnected valid index;
- `XInputGetCapabilities` with `dwFlags = 2`: 160 for every index, including
  disconnected ones; Windows validates the index, pointer and flags before it
  consults the controller;
- `xinput9_1_0` audio GUIDs with no controller: 1167. With a controller but no
  headset, Microsoft documents `ERROR_SUCCESS` with `GUID_NULL` for both GUIDs;
  the virtual-pad test exercises that path;
- `xinput1_3` `#6`/`XInputGetDSoundAudioDeviceGuids` returns 50
  `ERROR_NOT_SUPPORTED` on this host (it is not implemented here).

### Defects found and fixed

1. **The fixture did not compile.** Fixed the namespace (`recomp::SetMainThread`).
   Because the pushed tree cannot build, any claimed test run did not use this
   exact tree.
2. **Out-of-range indices returned the wrong code.** `PadAt` returned null for
   index 4 and the handlers mapped that to 1167; Windows returns 160. The four
   handlers now reject indices above 3 before the pad lookup.
3. **Null outputs were checked after the pad.** Windows returns 160 for a null
   state, vibration, capabilities or GUID pointer regardless of connection.
   The checks now run with the index and flag checks.
4. **Capability flags were checked after the pad.** With a disconnected valid
   index and `dwFlags = 2` the old code returned 1167; Windows returns 160.
5. **The new test encoded defect 2** by asserting 1167 for index 4. It now
   checks index 4 -> 160 and a valid empty slot (index 1) -> 1167, with output
   guards, and covers null outputs and bad flags.
6. **`LastError` was untested.** A missing ordinal now goes through a service
   thread bound to a committed guest TEB page and is checked to return NULL
   with `ERROR_PROC_NOT_FOUND` (127), for both an ordinal and a name.
7. **The x64 path did not assert pointer width.** The x64 scenario now proves
   the output addresses are above 4 GiB before calling the handlers.

### Verification

- Full suite: **69/69 passed** (61.99 s), including `hle_runtime_xinput32` and
  `hle_runtime_xinput64`.
- Both XInput scenarios: **100 repetitions, 200 runs, 0 failures** (54.4 s).
- `hle_modules`: **100/100 runs**, no failures (3.17 s). All `hle_runtime_*`
  scenarios: **20 repetitions, 240 runs**, no failures (22.0 s).
- Headless virtual pad: both XInput processes report `test pad attached`,
  `1 joystick(s), 1 of them gamepads` and `pad 0: Test Pad`. No physical
  controller is present (the native probe returns 1167 for indices 0-3), so the
  test does not depend on controller hardware.
- The real game was rebuilt against this tree and run with enhancements off:
  - 90 s: 659 captures, no fatal errors, unimplemented imports or companion
    failures; the long-standing ~1.50 s startup and ~2.02 s intro hitches.
  - 300 s scripted level-transition run: 1289 captures; the known ~12.29 s
    transition/intro-video stall with a 5.2 s watchdog report, then recovery;
    timer-killed at 300 s, not a clean exit.
  - A second 300 s run sampled every 10 s: working set rose to ~1.68 GB while
    the level loaded and stayed flat from 150 s through 300 s (private bytes
    ~2.34 GB, also flat). This matches the earlier ~1.74 GB observation rather
    than unbounded growth; 46-53 threads and ~4,100 handles stayed stable.
    No fatal errors or OOM.
  - The game logs no XInput pad messages because automated runs suppress host
    input by design. Physical-controller input remains unverified.

### Remaining limitations

- XInput 1.3 `#6`/`XInputGetDSoundAudioDeviceGuids` remains unimplemented and
  fatal if called; native XInput 1.3 returns 50 on this host. `XInputEnable`,
  battery and keystroke exports remain unimplemented in every version, as
  before.
- Native XInput's `LastError` side effects are not reproduced (it clears the
  value on some 1167 paths); the returned DWORD is.
- Connected-pad state and capability values come from SDL's virtual pad, not a
  physical controller. The no-headset `GUID_NULL` result is documented Windows
  behaviour, not a hardware observation here.
- The reviewed commit `59d0149` itself remains unsigned; only the follow-up
  corrections are signed.
**Hosted CI.** Run `47013369507` passed on `001c171` (Windows x64 UCRT64,
9m18s), including both XInput scenarios and the full 69-test suite. The reviewed
commit `59d0149` was never hosted-tested because it did not build; the green run
covers the corrected tree.