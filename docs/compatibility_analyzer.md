# Automatic game compatibility analyzer

The first stage reports static PE imports against the HLE registrations
in a standalone host build. A normal build produces `hle-manifest.tsv`;
to regenerate it or analyze an image:

```text
recomp_compat --write-hle-manifest hle-manifest.tsv
recomp_compat --exe input.exe --hle-manifest hle-manifest.tsv
recomp_compat --exe input.exe --hle-manifest hle-manifest.tsv --json
```

Exit status is 0 if all ordinary static imports have registrations for
the guest's architecture, 1 if some do not, and 2 on usage or input error.
The tool distinguishes named and ordinal imports, data exports, registered
handlers, and declared-only exports. Its inventory comes from the live
registrars in the runtime and built companions. A registered handler may
still reject arguments or implement only part of an API. Delay imports
are flagged separately; dynamically resolved exports, project-provided
handlers, and transitive imports are outside this report.

`--json` emits a versioned report with the guest architecture, delay-import
indicator, ordered import entries, and counts. `registration` describes what
the manifest contains; `available` also accounts for guest architecture.

Pass `--lift-diagnostics generated/lift_diagnostics.tsv` using the output
directory from lifting the same image. This adds unsupported instruction
sites and indirect jumps with no statically resolved targets to both
report formats. Unsupported instructions cause exit status 1. Unresolved
jumps are informational: `indexed-memory` may indicate a switch table;
`dynamic-dispatch` also includes ordinary tail calls through pointers.
The report covers only code reached by the lift, including any companion
images lifted with it. The analyzer does not verify that the supplied
diagnostics came from this image.

## What can be decided statically

| Question | Data source | Confidence |
| --- | --- | --- |
| Which DLLs and exports does the image import? | PE import directory | High |
| Is an imported name implemented by the runtime or a companion? | Generated HLE manifest (below) | High |
| Which instructions did the lifter not implement? | Lifter decoder statistics | High for reached code |
| Which indirect jumps and switch tables were not recovered? | Lifter function/table report | Medium; reachability is the limit |
| Which middleware is present? | Import names, version resources, SHA-256 | High for identification, not for behaviour |
| Will the game run? | Runtime smoke/SEH/frame checks | Not decidable statically |

The analyzer can therefore fail a build early for missing imports and
unimplemented instructions. It cannot prove that a game's own data,
timing, or GPU use is compatible.

## Report formats and remaining work

### 1. Machine-readable HLE manifest (implemented)

The first line is `recomp-hle-manifest<TAB>1`, followed by:

```text
dll<TAB>export (name or #ordinal)<TAB>status<TAB>host companion
```

Status is `handler-x86`, `handler-x86-x64`, `declared`, `data`, `companion-data`, or
`provided-only`; the last has an empty export field. The optional
companion column identifies the runtime's mapped DLL.

### 2. Lift diagnostics (implemented)

The lifter produces `lift_diagnostics.tsv` alongside `lift_report.txt`.
The first line is `recomp-lift-diagnostics<TAB>1`. The following rows
identify a site by guest virtual address:

```text
unsupported<TAB>0x402000<TAB>insb
indirect<TAB>0x403000<TAB>indexed-memory
```

With `--lift-diagnostics` and `--json`, the analyzer adds
`unsupported_instructions` and `unresolved_indirect_jumps` arrays. Each
entry has `va` and either `mnemonic` or `kind`. These fields are absent
when no diagnostics were supplied.

Version 1 diagnostics have no image fingerprint. The analyzer accepts
them as supplied, reports `lift_diagnostics_image_verified: false` in
JSON, and cannot reject a stale report or one from another module.
In JSON, `available` means that a compatible registration or data export
exists in the supplied manifest. It does not assert that the registered
function implements every behavior. Delay imports are only flagged;
dynamic loading, middleware versions and unreached code are outside this
report's coverage. Data first discovered by loading a companion is marked
`companion-data` and unavailable for a static import: image mapping precedes
lazy loading and would bind a function thunk instead of a data address.

### 3. Comparison and policy

The analyzer joins the PE import table to the HLE manifest and the lift
report, then applies a policy:

- fatal: a statically imported name has no handler and is not a documented
  optional DLL;
- fatal: a strong function contains an unimplemented instruction;
- warning: an indirect jump or switch table has neither a recovered entry
  nor a manifest entry;
- warning: an imported middleware DLL is identified but its version is
  untested;
- info: weak pointer targets dropped as data, and manifest-only tables.

A `--strict` mode turns the warnings into failures. A project can add a
small allow-list for its own deliberate fallbacks, with a reason.

### 4. Reachability is the hard part

The lift report only covers functions the project asked for, plus code
reached from the entry, exports, symbols and recovered pointers. A
compatibility report must not claim that an unvisited byte is safe. The
analyzer therefore reports coverage explicitly:

```text
code coverage: 3322 functions, 222991 instructions
unreached executable bytes: ... (requires a whole-section scan to list)
```

A whole-section decode is a useful separate mode, but it will produce
false positives from literal pools and data in executable sections. Mark
those results as "candidate", not "fatal".

### 5. Middleware identification

Read the guest import names first; identify known modules through the
same companion table the runtime uses. Fingerprint files by SHA-256 and
version resource where the project supplies them, and report the version
against the documented middleware notes (`Miles`, `Bink`, EAX builds).
Do not infer behaviour from a DLL name alone; the hashes and exports are
the evidence.

## Feasibility and effort

- HLE manifest and import comparison: **high feasibility**, small
  (one build-time exporter plus a host tool).
- Lift-report JSON and unimplemented-instruction report: **high**, the
  lifter already has the data.
- Jump-table/unreached-code report: **medium**; the manifest fallback and
  false-positive policy are the real work.
- Middleware version compatibility: **medium**; identification is easy,
  claiming a version is supported is not.
- Full behavioural compatibility: **not feasible statically**. Keep it as
  a runtime smoke/SEH/frame test, outside the analyzer.

## Possible workflow improvement

A future report-only lifter mode could skip writing generated C++ and
let the analyzer invoke it directly with the project's symbols and
manifest.
