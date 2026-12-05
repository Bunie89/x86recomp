#pragma once
// Everything the lifter knows about the program: the mapped images (the
// EXE and any DLLs lifted with it), function entries, names, no-return
// functions and switch tables. Inputs are the images themselves plus the
// TSVs exported from Ghidra into each one's symbols directory. Images are
// mapped side by side in one guest address space, so a VA (and with it a
// lifted function's name) identifies its module.

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "runtime/guest_memory.h"
#include "runtime/pe_image.h"

namespace lifter {

class FlagLiveness;

// A half-open range of guest addresses holding executable code. A PE may
// have several: .text plus custom executable sections (a stub or callback
// section, for example) with any name, or the manifest may narrow code to
// explicit ranges.
struct CodeRange {
  uint64_t lo = 0, hi = 0;
  bool Contains(uint64_t va) const { return va >= lo && va < hi; }
  bool Contains(uint64_t va, uint64_t n) const {
    return n && Contains(va) && n <= hi - va;
  }
};

struct Module {
  std::string name;  // file name without extension, e.g. "game"
  recomp::PeImage img;
  // Executable sections, or the manifest's scoped ranges. Code is usually
  // all in .text, but an image may keep stubs or callbacks in sections of
  // its own (the linker script decides), and the CPU does not care what a
  // section is called.
  std::vector<CodeRange> code;
  bool scoped = false;  // the manifest replaced code with explicit ranges
  const CodeRange* RangeOf(uint64_t va) const {
    for (const auto& r : code)
      if (r.Contains(va)) return &r;
    return nullptr;
  }
};

struct Program {
  recomp::GuestMemory mem;
  std::vector<Module> modules;  // [0] is the EXE
  bool x64 = false;  // PE32+ AMD64 images (all modules are one or the other)

  std::set<uint64_t> entries;                 // function entry points
  // Entries known only from pointer scans (a dword in data or an
  // immediate that happens to point into executable code). They get their own
  // lifted function for indirect calls, but do not split other functions:
  // code running into one continues inline. Many are not function starts
  // at all, and splitting a loop at one turned every iteration into a
  // nested host call (a "freeze" that was really deepening recursion).
  std::set<uint64_t> weak;

  // True if control reaching t from another function leaves that function
  // (a tail call) rather than continuing inline.
  bool Splits(uint64_t t) const { return entries.count(t) && !weak.count(t); }
  std::map<uint64_t, std::string> names;      // demangled or Ghidra names
  // Symbol end addresses (plain end_va column or Ghidra's max), used to
  // keep a recovered switch table inside its function.
  std::map<uint64_t, uint64_t> function_ends;
  std::set<uint64_t> noreturn;                // functions that never return
  std::map<uint64_t, std::vector<uint64_t>> jumptables;  // jmp va -> targets
  std::set<uint64_t> ret_table_sites;        // explicit 32-bit computed RET sites
  std::map<uint64_t, uint64_t> call_continuations;  // JMP to callee -> stacked return
  std::map<uint64_t, std::vector<uint64_t>> return_jumps;  // allowed, already popped returns
  std::map<uint64_t, std::vector<uint8_t>> code_bytes;  // captured executable bytes
  bool UsesCapturedCode(uint64_t va, size_t n) const;
  std::set<uint64_t> noreturn_iat;            // IAT slots of ExitProcess etc.
  std::set<uint64_t> iat;                     // every import's IAT slot
  std::set<uint64_t> flags_iat;               // imports whose handlers read
                                              // the guest's flags (flags.h)
  std::map<uint64_t, std::string> probes;     // manifest: probe on entry
  std::set<uint64_t> replaced;                // manifest: the game project
                                              // defines f_X; the lifted body
                                              // is emitted as f_X_lifted
  std::set<uint64_t> external;                // manifest: only the project defines f_X
  std::set<uint64_t> resume_sites;            // manifest: calls/jmps that
                                              // abandon the stack (SEH,
                                              // longjmp)
  std::map<uint64_t, uint64_t> hooks;         // manifest: hook <va> <end>: the
                                              // game project's hook_<VA>(c)
                                              // runs in place of [va, end)
  std::set<uint64_t> setjmps;                 // manifest: setjmp functions
                                              // (their callers can be
                                              // resumed by longjmp)
  // x64 functions with a language handler (their exceptions' unwinds end
  // in them): where the prologue ends and the frame register (0: rsp) and
  // its offset, which give the establisher frame there.
  struct EhFrame {
    uint64_t prolog_end;
    uint8_t frame_reg, frame_off;
  };
  std::map<uint64_t, EhFrame> eh_frames;      // by function entry
  // Flags live across calls and returns (flags.h); null: spill them all.
  const FlagLiveness* flags = nullptr;
  // --flags-check: check the analysis as the game runs (lifted.h).
  bool flags_check = false;
  bool test_elide_flag_spills = false;  // normal-control-flow flag oracle only
  bool fast_fault_context = false;  // PE32 host access violations are fatal

  // Maps an image (at `base`, 0 for its preferred base) and reads its
  // symbols. The first one is the EXE.
  bool Load(const std::string& path, const std::string& symdir, uint64_t base,
            std::string* err);

  // Applies the manifest of the module loaded last (entry/name/probe/
  // resume/returns/replace/setjmp/hook lines, VAs at its preferred base). A range
  // directive opts into scoped lifting: those ranges replace the image's
  // executable sections, and code_bytes/call_continuation/return_jump/
  // ret_targets/external verify the lifted behaviour against the original
  // bytes and the project's own functions.
  bool LoadManifest(const std::string& path, std::string* err);

  // The module whose executable sections contain va, or null.
  const Module* TextOf(uint64_t va) const {
    for (const auto& m : modules)
      if (m.RangeOf(va)) return &m;
    return nullptr;
  }
  bool InText(uint64_t va) const { return TextOf(va) != nullptr; }
  // An entry the generated code may call: lifted code or an external the
  // game project defines.
  bool Callable(uint64_t va) const { return InText(va) || external.count(va); }
  // True if [va, va+n) is entirely inside one executable section of one
  // module (a table or an instruction must not span a section gap).
  bool ContainsCode(uint64_t va, uint64_t n) const {
    const Module* m = TextOf(va);
    return m && m->RangeOf(va)->Contains(va, n);
  }
  const uint8_t* Bytes(uint64_t va) const { return mem.ptr<uint8_t>(va); }
  // Bytes from va to the end of its executable section: an instruction
  // never runs past it.
  size_t BytesLeft(uint64_t va) const {
    const Module* m = TextOf(va);
    return m ? size_t(m->RangeOf(va)->hi - va) : 0;
  }
};

}  // namespace lifter
