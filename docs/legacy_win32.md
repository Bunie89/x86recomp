# Legacy Windows APIs (DirectDraw 1-7, DirectSound 1, DirectInput 1-7)

This is the observed behaviour of the old Windows entry points and
interfaces the runtime now provides. It exists so a game that asks for an
older interface version does not have to be patched around the runtime.
The tests named below live in `tests/` and run in the ordinary CTest suite
on Windows.

## DirectDraw

### Interface versions

`DirectDrawCreate` publishes the same host object as `DirectDrawCreateEx`.
`IDirectDraw`, `IDirectDraw2`, `IDirectDraw4` and `IDirectDraw7` are method
prefixes of one another (later versions only append methods), so
`QueryInterface` answers all four with the same guest pointer. The same
holds for `IDirectDrawSurface`, `2`, `3`, `4` and `7`, and for
`IDirectDrawPalette` and `IDirectDrawClipper` against `IUnknown`.

`IID_IDirect3D2` is deliberately not answered. Direct3D 2 is the
immediate-mode API whose devices have a different vtable from a
Direct3D 7 device; returning the 7 object there would hand a game a
vtable it cannot use. A game that asks for it keeps its software
renderer, which is the documented fallback.

`DirectDrawEnumerateA` calls the pre-DirectX 6 four-argument callback
(GUID, description, name, context); `DirectDrawEnumerateExA` keeps the
five-argument callback with the monitor handle.

### Caller-sized structures

DirectDraw 7 fills `DDSURFACEDESC2` (124 bytes). DirectX 5/6 callers pass
`DDSURFACEDESC` (108 bytes), which is identical through
`ddsCaps.dwCaps` at offset 104. `GetDisplayMode`, `GetSurfaceDesc` and
`Lock` read the caller's `dwSize`, copy only that many bytes (up to 124)
and write the caller's size back. A size below 108 is
`DDERR_INVALIDPARAMS`; the runtime never writes past the caller's layout.
`GetPixelFormat` does the same for `DDPIXELFORMAT` (32 bytes).
A zero `dwSize` means the runtime's full structure (some wrappers fill an
uninitialized temporary); a nonzero size below 108 is
`DDERR_INVALIDPARAMS`. `GetCaps` copies at most the caller's `DDCAPS`
size. `EnumDisplayModes` hands the callback the full 124-byte form
because the callback's interface version is not known; a 108-byte-mode
caller reads only its prefix.

`GetDeviceIdentifier` has no `dwSize`: `DDDEVICEIDENTIFIER` (DirectX 4)
is 1064 bytes, while `DDDEVICEIDENTIFIER2` (DirectX 7) adds
`dwWHQLLevel` and is 1072. QueryInterface for `IID_IDirectDraw4`
therefore returns a facade with a vtable whose `GetDeviceIdentifier`
fills only the old structure. `IID_IDirectDraw7` fills the 7 form, and
both forms accept zero or `DDGDI_GETHOSTIDENTIFIER` (the same adapter on
this single-adapter implementation). Null output and unknown flag bits
return `DDERR_INVALIDPARAMS`. The facade keeps the canonical object
alive and shares its `IUnknown` identity. Concurrent queries acquire the
same published facade while it remains live.

### Clipper

`CreateClipper` returns a real `IDirectDrawClipper`:

- `Initialize` succeeds once; a second call is
  `DDERR_ALREADYINITIALIZED`.
- `SetClipList` copies an `RGNDATA` rectangle list after validating
  `dwSize`, `iType` and `nCount`; a null list clears it. A clipper with a
  window set returns `DDERR_CLIPPERISUSINGHWND`.
- `GetClipList` returns the bounding box, writes the required size, and
  returns `DDERR_REGIONTOOSMALL` when the caller's buffer is short.
  The required size is 32 (the `RGNDATAHEADER`) plus 16 per rectangle.
- `GetHWnd`/`SetHWnd` store and return the window; `IsClipListChanged`
  reports and clears the change flag.
- A surface's `SetClipper` takes a reference; `GetClipper` returns one
  and is `DDERR_NOCLIPPERATTACHED` when none is attached.

`Blt`, `BltFast` and `DDBLT_COLORFILL` clip their destination to the
clipper's rectangles and map the source rectangle into each visible part,
so a stretched blit stays aligned. A back buffer to primary blit is a
present, not a pixel copy, and is not clipped. A clipper with neither a
window nor a list does not clip; an empty list clips everything.

### Palette

`CreatePalette` creates an `IDirectDrawPalette` with the entry count
selected by `DDPCAPS_1BIT/M/2BIT/4BIT/8BIT`, optional initialization, and
`GetCaps`/`GetEntries`/`SetEntries`/`Initialize` as on Windows. Surfaces
store the attached palette and return it from `GetPalette`; replacing or
detaching releases the old reference. The gfx layer still has no palette
pass: P8 textures are drawn as magenta rather than through their palette.
That is a rendering limitation, not an API one, and is tracked separately.

### Surface extras

- `GetDDInterface` returns the creating DirectDraw object with a
  reference.
- `SetSurfaceDesc` replaces an offscreen surface's pixels with the
  caller's memory (pitch, size and pixel format are updated); the
  runtime does not free that memory with the surface. It refuses
  primary/back-buffer/texture/Z surfaces and locked surfaces.
- `GetDC`/`ReleaseDC` fail with `DDERR_UNSUPPORTED`: the runtime's GDI
  has no rasteriser that could draw into surface pixels, and handing out
  a DC whose drawing silently disappeared would be worse than an
  explicit failure.
- `CreateSurface` still accepts both descriptor sizes; it only reads
  fields through offset 104.

## DirectSound and DirectInput

`DirectSoundCreate` (`#1` and by name) returns the same object as
`DirectSoundCreate8`; the 8 interface is a prefix superset, and
`QueryInterface` answers `IID_IDirectSound` and `IID_IDirectSound8`.
`DirectSoundCreate8` is also registered by name as well as `#11`.

`DirectInputCreateA` accepts versions 0x0300 and 0x0500, rejects older
versions with `DIERR_OLDDIRECTINPUTVERSION`, and reports newer ones with
`DIERR_BETADIRECTINPUTVERSION` (version 7 uses `DirectInputCreateEx`,
which is not provided). `dinput.dll` maps to the same companion as
`dinput8.dll`. The DirectInput and Device objects answer
`IID_IDirectInput[A/W]`, `2[A/W]`, `7[A/W]`, `8[A/W]` and the matching
device IIDs with the same pointer.

Native 32-bit DirectInput 8 `GetObjectInfo` accepts exactly the DX3 and
full structure sizes (292/316 bytes ANSI, 552/576 Unicode); adjacent
sizes return `DIERR_INVALIDPARAM`. For buffered `GetDeviceData`, the
DirectInput 8 device accepts the 20-byte event layout, and an unbuffered
device returns `DIERR_NOTBUFFERED`. The legacy factory also supports the
old 16-byte event layout. The runtime rejects a null count pointer.

## Win32 compatibility handlers

### kernel32

- `GlobalReAlloc`, `GlobalFlags` and `GlobalCompact` use the process heap.
  Moveable handles are fixed pointers (the runtime's existing convention).
  A free with size zero returns null; `GlobalFlags` reports 0 for a live
  fixed block and `GMEM_INVALID_HANDLE` for anything else; compaction
  frees nothing because nothing can move.
- `ReadProcessMemory` accepts only `GetCurrentProcess()` and copies
  guest-to-guest page by page. A range that crosses an inaccessible or
  read-only page copies the prefix and reports `ERROR_PARTIAL_COPY`
  (299); a foreign handle is `ERROR_INVALID_HANDLE` (6).
- `GetProfileStringA/W` reads `C:\WINDOWS\win.ini` through the normal
  guest path mapping and returns the caller's default with
  `ERROR_FILE_NOT_FOUND` when the section/key/file is absent.
- `GetSystemDefaultLangID` and `GetSystemDefaultLCID` report the one
  configured language (the same value as the user defaults).
- `FreeResource` returns null, as the obsolete API does on success and
  failure alike.

### user32

- `GetClassNameA/W` returns the class name as registered (original case,
  not the lookup key), truncated to the caller's buffer.
- `EnumWindows` snapshots the live top-level windows and stops when the
  callback returns FALSE.
- `CreateAcceleratorTableA/W` copies the `ACCEL` array (6 bytes per
  entry); `DestroyAcceleratorTable` releases it. `TranslateAcceleratorA/W`
  matches key and modifier state and sends `WM_COMMAND` with
  `MAKELONG(cmd, 1)`.
- `CharToOemA` converts Windows-1252 to the OEM code page (437), with
  `?` for characters CP437 cannot represent.
- `InvalidateRgn`/`ValidateRgn` succeed for a live window. `GetUpdateRgn`
  reports `NULLREGION` and `GetUpdateRect` returns FALSE: the runtime
  presents through DirectDraw and never delivers `WM_PAINT`.

### gdi32

- `CreateRectRgn` stores a rectangle; `GetRegionData` returns the
  `RGNDATA` layout (32-byte header plus 16 per rectangle) or the required
  size. `DeleteObject` frees the stored region.
- `GetSystemPaletteEntries` returns the 20 static Windows colours (10 at
  each end of the 256-entry palette) and a deterministic 6x6x6 ramp in
  the middle. The runtime presents in 16/32-bit colour, so this is the
  palette an 8-bit caller should see.

### advapi32

- `RegCreateKeyA` has the `RegCreateKeyExA` defaults; `RegFlushKey`
  succeeds (the registry file is written on every change);
  `RegDeleteKeyA` removes a leaf key and refuses a key with subkeys
  (bottom-up deletion, as on NT); `RegEnumKeyA` enumerates immediate
  subkeys in name order and ends with `ERROR_NO_MORE_ITEMS`.

`GameConfig::registry` seeds `REG_SZ` by default and now also
`REG_EXPAND_SZ` (also a string), `REG_BINARY` and `REG_DWORD`:

```cpp
game.registry = {
  {"HKLM\\Software\\Example", "Path", "C:\\Game"},
  GameConfig::RegistryString::Dword("HKLM\\Software\\Example", "Level", 3),
  GameConfig::RegistryString::Binary("HKLM\\Software\\Example", "Blob", {1, 2, 3}),
};
```

The three-argument form remains source-compatible.

### winmm

There are no MCI multimedia devices. `mciSendStringA/W` returns
`MCIERR_DEVICE_NOT_INSTALLED` (306) for `open`, `MCIERR_INVALID_DEVICE_ID`
(257) for commands addressed to a device that was never opened, and
success for `close all`; empty and unknown commands get the documented
missing/unrecognized errors. `mciGetErrorStringA/W` formats the known
codes. `joyConfigChanged` returns `JOYERR_NOERROR` for zero flags and
`JOYERR_PARMS` otherwise; SDL's controller database needs no reload.

## Lifter

- A two-level byte-indexed switch is recovered both from
  `movzx r2, byte [r+index]` and from the `xor r2, r2; mov r2l,
  byte [r+index]` form. The low-byte write is accepted only after the
  scan proves the register's upper bits were zeroed; otherwise stale bits
  would index outside the table branch. A table with a repeated target is
  emitted as one C++ case per target, both when it comes from a symbol
  file and when it is recovered from the image.
- `functions.tsv` may be Ghidra's eight-column form or the plain
  `va/end_va/name` form; the header decides, and the third column is not
  mistaken for a noreturn flag.
- `AAS`, `LES`, `LDS` and `LSS` are lifted. The far-pointer selectors
  are ignored in the flat model, as segment-register writes already are.
  `ENTER` with a nonzero nesting level now builds the frame-pointer
  chain; `ENTER` with level 0 was already supported.
- A `_memmove`-style tail dispatch whose index is adjusted after the
  bounds check (`sub r, k; jb ...` or `cmp r, N; jb ...; neg r`) is
  recovered from the branch that reaches it. The table ends at the jmp
  displacement for `sub` and at the last entry for `neg`; both forms are
  read backwards to the first case. An unmasked `and r, mask;
  jmp [r*4+table]` is read with `mask + 1` entries even when the table is
  in `.data`, and a table with no bounds check is read in `.text` while
  its entries stay in the jmp's function. Every entry must be executable
  code in that function. Existing `symbols/jumptables.tsv` entries are
  merged, not required.
- A weak entry (a pointer candidate, not a symbol or a direct call) whose
  bytes decode to an undecodable site or `IN`/`INSB`/`OUT*` is data, not
  code, and is dropped instead of emitted as a fatal `Unimplemented` site.
  A strong function using a port instruction remains unimplemented: the
  runtime has no I/O-port model, and inventing one would make a device
  read return data the guest never asked for.

## Access-violation context

Precise PE32 code publishes the guest PC and any possibly changed ESP,
EBP, EFLAGS or cached GP register before a faultable instruction. LEA,
memory NOPs and ignored prefetch hints do not access guest memory.
Function entry, branch targets, returns from callees and hooks, and x87
path joins invalidate reused snapshot fields. All arithmetic flags are
spilled at call boundaries because an exception can read flags that
normal execution would discard.

`RaiseAccessViolation` uses the snapshot for `ExceptionAddress`, `Eip`,
`Esp`, `Ebp`, GP registers and flags. A push or call whose only access is
the stack write publishes its adjusted ESP once. Instructions with
several accesses use the entry snapshot and existing stack-pointer
updates as applicable. A guest handler can fault recursively; on
continuation the runtime restores the interrupted activation's snapshot
before the host instruction retries. Unwinding to a guest continuation
keeps the unwound context. The runtime does not reconstruct partial REP
or multi-access stack progress, guarantee a complete floating-point
context within an optimized x87 run, or implement arbitrary CONTEXT
edits on a host-instruction retry.

`recomp_lift --fault-context fast` omits PE32 snapshots and makes
unhandled host access violations fatal without invoking guest SEH.
The generated dispatch table opts out for the whole image set, including
modules. Lazy backing still gets the first opportunity to service a
fault; explicit guest exceptions and traps still dispatch. HLE buffer
probes, which can synthesize a fault from the spilled context in precise
mode (with no lifted instruction address), report an inaccessible buffer
in fast mode. PE32+ does not dispatch guest access violations in either
mode and reports the full guest VA in the host-fault diagnostic.

For a multi-module application, lift the EXE and all DLLs in one
`recomp_lift --exe … --module …` invocation. `--fault-context` applies
to the whole invocation, independent of where the option appears.
Use `GameConfig::lifted_dlls` to map the same modules at runtime (and
match any `--base` overrides). Build separate output directories for
precise and fast variants and link every generated unit and its
`table.cpp` through `recomp_add_lifted`. The table communicates the mode
to the runtime; there is no launcher environment toggle. The effective
mode is in `lift_report.txt`. If the lift is a CMake build rule, pass
its complete output list with `recomp_add_lifted(target dir SOURCES …)`.

### Cost of exact fault contexts

A 32-bit guest loop of 50,000 rounds x 4,096 DWORD read-modify-writes
(204.8M iterations, 409.6M guest memory accesses) was lifted by the
pre-context lifter at `203a5e3` and by the current lifter, then run
against the same runtime on native Windows x64. The medians of five runs
were 51.7 ms before and 652 ms after (12.6x). The loop is vectorisable,
and the host compiler vectorises it without the compiler barriers that
order each fault snapshot; the instrumented form cannot vectorise across
guest instructions without losing the exact fault PC. A serialized
pointer-chase loop of 200M dependent loads, which neither form can
vectorise, measured 277.2 ms before and 291.2 ms after (5.0% slower). The
per-access cost on non-vectorisable code is therefore small; the large
relative regression is specific to memory loops the host compiler would
otherwise vectorise. No exactness was traded for this measurement.

## Remaining deliberate gaps

- `SuspendThread` on a running guest thread is still ignored with a
  warning. Suspending lifted code safely needs a cooperative safepoint
  that the runtime does not have; the callers seen so far use it only
  while shutting down a worker.
- `IMAGEHLP.DLL` and `SGL.DLL` are not provided; `LoadLibrary` reports
  `ERROR_MOD_NOT_FOUND`, which the callers tolerate.
- Direct3D 2, surface device contexts and P8 palette rendering are the
  other deliberate limits described above.

## Verification

- `hle_runtime_legacy` covers `DirectDrawCreate`, old-IID
  `QueryInterface`, the 1064/1072-byte `GetDeviceIdentifier` forms,
  clipper/palette objects, the 108/124-byte descriptor copies,
  `SetSurfaceDesc`, `GetDDInterface`, clipped colour fills, reference
  counts, exact DirectInput `GetObjectInfo` sizes and bounded copies,
  global memory, `ReadProcessMemory`, `GetSystemDefaultLangID`, MCI, OEM
  conversion and accelerators.
- `hle_runtime_registry` covers typed seeding, value types, enumeration
  and bottom-up deletion.
- `hle_runtime_profile` covers `win.ini` reads, the default return and
  `ReadProcessMemory`'s partial-copy/invalid-handle errors on a real
  guest thread.
- `runtime_switch2_fixture` lifts a two-level switch with a duplicate
  target from a plain three-column function list; `runtime_switch_neg_fixture`
  recovers the `sub`, `neg` and masked `.data` forms; `runtime_legacy_insn_fixture`
  executes `AAS`, `LES` and `LDS`.
- `runtime_weak_data_filter` checks that an `insb` byte pattern reached
  only by a weak pointer is dropped, leaving no unimplemented sites.
- `runtime_fault_context_fixture` faults on a load and on a push in a
  released page, catches each access violation with a guest SEH handler,
  retries after committing the page, and checks the exact PC, ESP, EBP
  and six GP registers (including the push's decremented ESP).
  See [Precise fault contexts and vectorization](fault_context_performance.md)
  for a breakdown of the performance cost and the conditions for a safe
  vectorized path.
- `runtime_d3d9_frame_fixture` exit 70 feeds a DDS with 0xFFFFFFFF mip
  levels and checks `D3DXCreateTextureFromFileInMemory` returns
  `D3DXERR_INVALIDDATA` instead of shifting past the word width or
  wrapping the level-size sum; exits 71/72 check that the advertised
  `READ_SCANLINE` status changes instead of staying `{0, 0}`.
- `runtime_wide_window_fixture` checks `GetClassNameA/W` and
  `EnumWindows` from a real window.
