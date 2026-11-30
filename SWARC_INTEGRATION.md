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

- Port or import tested Windows host changes for CMake/toolchain, virtual memory, fault/exception handling, stack switching, threading, timing and filesystem services.
- Use SDL_GPU with SPIR-V/Vulkan on Windows; do not select the Metal backend.
- Establish native x64 Windows compilation and automated tests; add a Windows host build job once dependency installation is reproducible.
- Compare original game D3D9 frames with recompiled Vulkan frames and use shader/graphics regression cases. Do not optimize or add enhancements until the baseline is correct.

## Test status

Source anchors and commit history were checked; no C++ build, GLSL compilation, Windows executable or game/GPU test has been run for these backports. The execution environment could not resolve github.com for a local git checkout and does not have glslangValidator. The GitHub connection supports repository writes but is not a native Windows test environment.

## Second integration pass

The [complete commit inventory](SWARC_COMMIT_INVENTORY.md) tracks all 343 upstream commits, with title-based triage and source-level backports identified separately. The new commits add D3DX mip bounds, atomic XCHG, signed bit offsets, operand-sized PUSH/POP, TEXTMETRICA layout, truncated ADPCM and reverb fixes, VirtualAlloc/VirtualFree guest semantics, SSE FTZ/DAZ, SDL window visibility, Miles input validation, MSVC synchronization object lifetimes, guest allocator bounds, named object collision handling, GL image bounds, HLSL frontend validation and DirectDraw mipmap limits. No native Windows host port is implied. Most upstream tests remain to be adapted; the HLSL frontend test was copied and registered. All these changes are build/runtime unverified.

Pending high-value work: lifter jump-table analysis; full SDL_GPU/graphics-state migration and batching; native Windows reference backend and host platform abstractions; Win32 thread lifetime and PE loader; remaining shader/CPU oracle tests. Avoid copying SwARc's differently structured runtime wholesale. Preserve x86recomp's game-specific improvements and shared-heap optimizations.

## Third integration pass

- 78dfbde: SwARc 849f574a76 — copy exception dispatch state before nested handlers can invalidate it.
- 22c17a9: SwARc 8fb04f853a — SDL_GPU staging upload ring, fence-retired ranges, up to 32 submissions. Immediate submission behavior retained. Test ring wrapping, growth, texture/cube uploads and vertex/index copies before enabling command buffer batching (2f4c76d8ab).
- 4277346: SwARc 8941fbf6ec, 99d87a8fef, e952314855, 80392eb0b4 — x64 TEB last error, unwind stack/prefix handling and EIP-relative addressing. The fork's x64 segment model still lacks upstream FS support.
- 03c4291: follow-up 1623a74ec1 — bounded, matched shader control blocks checked before recursive coverage analysis, additional malformed-bytecode cases.
- b38c616: standalone [HLSL test project](tests/portable_hlsl/README.md) for Windows or Linux; no root runtime dependencies. It has not been run.
- 05e1e72: follow-up 4356d8a9ce — render target release, stale pass pointer invalidation, checked readback sizes; quote capture-test paths.

The native Windows host port and a programmable native D3D9 reference backend are still outstanding. The existing D3D9 backend is DXVK-native-oriented and fixed-function only. The new shader test harness should be run before starting a full host build. A local clone was attempted again but DNS resolution of github.com failed; no compilation or GPU tests have been performed here. Do not treat these changes as validated. The inventory remains title-based triage for unreviewed commits.
