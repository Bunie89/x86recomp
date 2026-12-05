#include "program.h"

#include "function.h"
#include "runtime/unwind.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string_view>

namespace lifter {

namespace {

std::vector<std::string> Split(const std::string& s, char sep) {
  std::vector<std::string> out;
  std::string cur;
  std::istringstream in(s);
  while (std::getline(in, cur, sep)) out.push_back(cur);
  if (!s.empty() && s.back() == sep) out.push_back("");
  return out;
}

uint64_t Hex(const std::string& s) {
  return std::stoull(s, nullptr, 16);
}

std::string LowerAscii(std::string s) {
  for (char& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
  return s;
}

std::string_view TrimVa(std::string_view s) {
  const size_t first = s.find_first_not_of(" \t\r");
  if (first == std::string_view::npos) return {};
  const size_t last = s.find_last_not_of(" \t\r");
  return s.substr(first, last - first + 1);
}

bool ParseVa(std::string_view s, uint64_t* va) {
  s = TrimVa(s);
  if (s.starts_with("0x") || s.starts_with("0X")) s.remove_prefix(2);
  if (s.empty()) return false;
  auto end = s.data() + s.size();
  auto result = std::from_chars(s.data(), end, *va, 16);
  return result.ec == std::errc{} && result.ptr == end;
}

// Reads a TSV with a header row; calls fn(columns) per data row. The
// header is returned when requested, so a reader can recognise an
// alternative column layout.
template <typename Fn>
bool ReadTsv(const std::string& path, Fn fn, std::string* err,
             std::vector<std::string>* header = nullptr) {
  std::ifstream f(path);
  if (!f) {
    *err = "cannot open " + path;
    return false;
  }
  std::string line;
  std::getline(f, line);  // header
  if (header) *header = Split(line, '\t');
  while (std::getline(f, line))
    if (!line.empty()) fn(Split(line, '\t'));
  return true;
}

}  // namespace

bool Program::Load(const std::string& path, const std::string& symdir,
                   uint64_t base, std::string* err) {
  const bool image_x64 = recomp::PeImage::IsX64File(path);
  if (!mem.base()) {
    x64 = image_x64;
    if (!mem.Reserve(x64 ? 36 : 32)) {
      *err = "cannot reserve guest arena";
      return false;
    }
  } else if (image_x64 != x64) {
    *err = "cannot lift 32-bit and x64 modules together";
    return false;
  }
  Module& m = modules.emplace_back();
  m.name = std::filesystem::path(path).stem().string();
  if (!m.img.Load(path, mem, err, base)) {
    if (modules.size() > 1) *err += " (give the module another --base)";
    return false;
  }
  const recomp::PeImage& img = m.img;
  for (const auto& s : img.sections)
    if (s.characteristics & 0x20000000)  // IMAGE_SCN_MEM_EXECUTE
      m.code.push_back({s.va, s.va + s.vsize});
  if (m.code.empty()) {
    *err = "no executable section";
    return false;
  }
  // Symbol files hold VAs at the preferred base; a moved module's are
  // shifted by the same delta as its relocations.
  const uint64_t delta = img.image_base - img.preferred_base;
  auto in_text = [&](uint64_t va) { return m.RangeOf(va) != nullptr; };

  // Function lists: Ghidra's (entry, min, max, chunks, thunk, noreturn,
  // callconv, name) or the plain va/end_va/name form other recovery tools
  // write. The header decides, so neither layout needs an option; a name
  // in the third column must not be read as a noreturn flag in the other.
  std::vector<std::string> fn_header;
  {
    std::ifstream hf(symdir + "/functions.tsv");
    if (!hf) {
      *err = "cannot open " + symdir + "/functions.tsv";
      return false;
    }
    std::string header;
    std::getline(hf, header);
    fn_header = Split(header, '\t');
  }
  const bool plain_functions =
      fn_header.size() >= 3 && LowerAscii(fn_header[0]) == "va" &&
      LowerAscii(fn_header[1]) == "end_va" && LowerAscii(fn_header[2]) == "name";
  if (!ReadTsv(symdir + "/functions.tsv", [&](const auto& c) {
        if (c.empty()) return;
        uint64_t entry = Hex(c[0]) + delta;
        if (!in_text(entry)) return;
        entries.insert(entry);
        if (plain_functions) {
          if (c.size() > 1 && !c[1].empty()) {
            const uint64_t end = Hex(c[1]) + delta;
            if (end > entry) function_ends[entry] = end;
          }
          if (c.size() > 2 && !c[2].empty()) names[entry] = c[2];
          return;
        }
        if (c.size() > 2 && !c[2].empty()) {
          const uint64_t end = Hex(c[2]) + delta;
          if (end > entry) function_ends[entry] = end;
        }
        if (c.size() > 5 && c[5] == "1") noreturn.insert(entry);
        if (c.size() > 7 && c[7].rfind("FUN_", 0) != 0) names[entry] = c[7];
      }, err))
    return false;

  // Exports: every exported function is a call target (a game may call
  // its own exports by address), and its demangled name beats Ghidra's.
  if (!ReadTsv(symdir + "/exports.tsv", [&](const auto& c) {
        if (c.size() < 4 || c[1] != "func") return;
        uint64_t va = Hex(c[0]) + delta;
        if (!in_text(va)) return;
        entries.insert(va);
        if (!c[3].empty()) names[va] = c[3];
      }, err))
    return false;

  if (!ReadTsv(symdir + "/jumptables.tsv", [&](const auto& c) {
        if (c.size() < 2 || c[1].empty()) return;
        auto& t = jumptables[Hex(c[0]) + delta];
        for (const auto& s : Split(c[1], ',')) {
          const uint64_t target = Hex(s) + delta;
          // A hand-recovered table often repeats a target (a switch case
          // that shares code with another); one C++ case label per target.
          if (std::find(t.begin(), t.end(), target) == t.end())
            t.push_back(target);
        }
      }, err))
    return false;

  // x64: every .pdata entry that is not a chained fragment starts a
  // function (ARCHITECTURE.md, "64-bit guests"); those with a language
  // handler can be resumed into.
  for (const auto& fn : img.functions) {
    if (fn.chained() || !in_text(fn.begin)) continue;
    entries.insert(fn.begin);
    recomp::unwind::Info u = recomp::unwind::Read(mem, img.image_base, fn.unwind);
    if (u.flags & (recomp::unwind::kEHandler | recomp::unwind::kUHandler))
      eh_frames[fn.begin] = {fn.begin + u.prolog, u.frame_reg, u.frame_off};
  }

  if (img.entry) {
    entries.insert(img.entry);
    names.emplace(img.entry, img.dll ? "_DllMainCRTStartup" : "WinMainCRTStartup");
  }

  // Imports that never return; a call through their IAT slot ends a block.
  for (const auto& imp : img.imports) {
    if (imp.name == "ExitProcess" || imp.name == "ExitThread")
      noreturn_iat.insert(imp.iat_va);
    iat.insert(imp.iat_va);
    // The handlers that put the caller's EFLAGS in a CONTEXT for SEH
    // handlers (runtime/hle/kernel32_seh.cpp); the others never read them.
    if (imp.name == "RaiseException" || imp.name == "RtlUnwind" ||
        imp.name == "RtlRaiseException")
      flags_iat.insert(imp.iat_va);
  }
  return true;
}

bool Program::LoadManifest(const std::string& path, std::string* err) {
  std::ifstream f(path);
  if (!f) {
    *err = "cannot open " + path;
    return false;
  }
  Module& m = modules.back();
  const recomp::PeImage& img = m.img;
  const uint64_t delta = img.image_base - img.preferred_base;
  std::vector<CodeRange> ranges;
  std::set<uint64_t> roots, bindings;
  struct Capture {
    int line;
    std::vector<uint8_t> raw;
  };
  std::map<uint64_t, Capture> captures;
  std::vector<std::pair<int, uint64_t>> return_sites;
  struct ContinuationSite {
    int line;
    std::vector<uint64_t> targets;
    bool popped_return;
  };
  std::map<uint64_t, ContinuationSite> continuation_sites;
  int no = 0;
  auto fail = [&](const std::string& reason) {
    *err = path + ":" + std::to_string(no) + ": " + reason;
    return false;
  };
  std::string line;
  while (std::getline(f, line)) {
    no++;
    size_t hash = line.find('#');
    if (hash != std::string::npos) line.resize(hash);
    std::istringstream in(line);
    std::string kind, va_s, name;
    if (!(in >> kind)) continue;
    if (!(in >> va_s)) return fail("missing address");
    uint64_t raw = 0;
    if (!ParseVa(va_s, &raw)) return fail("invalid address " + va_s);
    const uint64_t va = raw + delta;
    std::getline(in >> std::ws, name);
    if (kind == "range") {
      std::istringstream end_arg(name);
      std::string end_s, extra;
      uint64_t end = 0;
      if (!(end_arg >> end_s) || end_arg >> extra || !ParseVa(end_s, &end))
        return fail("range needs an exclusive end address");
      end += delta;
      const CodeRange* section = m.RangeOf(va);
      if (end <= va || !section || !section->Contains(va, end - va))
        return fail("range must fit in one executable section");
      ranges.push_back({va, end});
    } else if (kind == "code_bytes") {
      if (delta) return fail("code_bytes requires the preferred image base");
      std::istringstream args(name);
      std::string hex, extra;
      if (!(args >> hex) || args >> extra || hex.size() % 2)
        return fail("code_bytes needs a contiguous hex byte string");
      const size_t size = hex.size() / 2;
      const CodeRange* section = m.RangeOf(va);
      if (!section || !section->Contains(va, size))
        return fail("code_bytes must fit in one executable section");
      auto next = captures.lower_bound(va);
      if ((next != captures.end() && next->first < va + size) ||
          (next != captures.begin() &&
           va - std::prev(next)->first < std::prev(next)->second.raw.size()))
        return fail("code_bytes ranges overlap");
      std::vector<uint8_t> bytes;
      bytes.reserve(size);
      for (size_t i = 0; i < hex.size(); i += 2) {
        uint64_t byte = 0;
        if (!ParseVa(std::string_view(hex).substr(i, 2), &byte))
          return fail("invalid byte in code_bytes");
        bytes.push_back(uint8_t(byte));
      }
      captures.emplace_hint(next, va, Capture{no, std::move(bytes)});
    } else if (kind == "external") {
      if (!m.RangeOf(va))
        return fail("external entry is outside executable sections");
      bindings.insert(va);
      if (!name.empty()) names[va] = name;
    } else if (kind == "entry") {
      roots.insert(va);
      if (!name.empty()) names[va] = name;
    } else if (kind == "name") {
      names[va] = name;
    } else if (kind == "resume") {
      resume_sites.insert(va);
    } else if (kind == "returns") {
      // Ghidra sometimes marks a helper noreturn when its last block ends
      // in a call whose continuation is a separate function. The call
      // returns in practice, so lift it and its callers' fallthroughs.
      roots.insert(va);
      noreturn.erase(va);
    } else if (kind == "setjmp") {
      roots.insert(va);
      setjmps.insert(va);
      if (!name.empty()) names[va] = name;
    } else if (kind == "hook") {
      // hook <va> <end>: straight-line code [va, end) of one function
      // becomes a call to the game project's hook_<VA>(Ctx&) (registers and
      // flags in Ctx), then continues at end.
      uint64_t end = 0;
      if (name.empty() || !ParseVa(name, &end)) {
        *err = path + ":" + std::to_string(no) + ": hook needs an end address";
        return false;
      }
      hooks[va] = end + delta;
    } else if (kind == "probe") {
      roots.insert(va);
      probes[va] = name.empty() ? "probe" : name;
    } else if (kind == "replace") {
      roots.insert(va);
      replaced.insert(va);
      if (!name.empty()) names[va] = name;
    } else if (kind == "call_continuation" || kind == "return_jump") {
      const bool popped_return = kind == "return_jump";
      std::vector<uint64_t> targets;
      if (popped_return) {
        if (name.empty()) return fail("return_jump needs return addresses");
        std::set<uint64_t> seen;
        for (const std::string& token : Split(name, ',')) {
          uint64_t target = 0;
          if (!ParseVa(token, &target) || target > UINT32_MAX)
            return fail("invalid return_jump return address: " + token);
          if (!seen.insert(target).second)
            return fail("duplicate return_jump return address: " + token);
          targets.push_back(target + delta);
        }
      } else {
        uint64_t target = 0;
        if (!ParseVa(name, &target)) return fail(kind + " needs one return address");
        targets.push_back(target + delta);
      }
      if (!continuation_sites
               .emplace(va, ContinuationSite{no, std::move(targets), popped_return})
               .second)
        return fail("duplicate " + kind + " site");
    } else if (kind == "jumptable" || kind == "ret_targets") {
      if (kind == "ret_targets") return_sites.emplace_back(no, va);
      // Override a Ghidra jump-table row (including an empty/unresolved one)
      // with a verified comma-separated absolute target list. This lives in
      // the manifest so a future symbol refresh cannot erase the evidence.
      if (name.empty()) return fail(kind + " needs targets");
      auto& t = jumptables[va];
      t.clear();
      for (std::string s : Split(name, ',')) {
        uint64_t target = 0;
        if (!ParseVa(s, &target)) return fail("invalid " + kind + " target " + s);
        t.push_back(target + delta);
      }
    } else {
      *err = path + ":" + std::to_string(no) + ": unknown directive " + kind;
      return false;
    }
  }
  for (const auto& [va, capture] : captures) {
    no = capture.line;
    if (std::none_of(ranges.begin(), ranges.end(),
                     [&](const CodeRange& range) {
                       return range.Contains(va, capture.raw.size());
                     }))
      return fail("code_bytes must fit in one scoped code range");
    // This memory belongs to the lifter. The guest loader still maps the PE.
    std::memcpy(mem.ptr(va), capture.raw.data(), capture.raw.size());
    code_bytes.emplace(va, capture.raw);
  }
  for (const auto& [line_no, va] : return_sites) {
    const CodeRange* section = m.RangeOf(va);
    if (x64 || !section ||
        (*Bytes(va) != 0xC3 &&
         (*Bytes(va) != 0xC2 || !section->Contains(va, 3)))) {
      no = line_no;
      return fail("ret_targets requires a 32-bit near RET instruction");
    }
    ret_table_sites.insert(va);
  }
  if (ranges.empty()) {
    if (!bindings.empty())
      return fail("external entries require scoped code ranges");
  } else {
    std::sort(ranges.begin(), ranges.end(),
              [](const CodeRange& a, const CodeRange& b) { return a.lo < b.lo; });
    for (size_t i = 1; i < ranges.size(); ++i)
      if (ranges[i].lo < ranges[i - 1].hi)
        return fail("scoped code ranges overlap");
    m.code = std::move(ranges);
    m.scoped = true;
    for (uint64_t root : roots)
      if (!m.RangeOf(root))
        return fail("manifest entry is outside scoped code ranges");
    for (uint64_t target : bindings)
      if (m.RangeOf(target))
        return fail("external entry overlaps a scoped code range");
    if (roots.empty() && bindings.empty())
      return fail("scoped lifting needs an entry");
    entries.erase(entries.lower_bound(img.image_base),
                  entries.lower_bound(img.image_base + img.image_size));
  }
  Decoder decoder(x64);
  for (const auto& [va, site] : continuation_sites) {
    no = site.line;
    const std::string kind =
        site.popped_return ? "return_jump" : "call_continuation";
    Insn insn;
    if (!m.scoped || x64 || !m.RangeOf(va) ||
        !decoder.Decode(*this, va, &insn) ||
        insn.d.mnemonic != ZYDIS_MNEMONIC_JMP || insn.d.operand_width != 32)
      return fail(kind + " requires a scoped 32-bit JMP");
    if (resume_sites.count(va) || jumptables.count(va))
      return fail(kind + " conflicts with another branch directive");
    const auto& operand = insn.ops[0];
    if (site.popped_return) {
      if (insn.d.address_width != 32 ||
          operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.size != 32 ||
          (operand.mem.segment != ZYDIS_REGISTER_NONE &&
           operand.mem.segment != ZYDIS_REGISTER_SS) ||
          operand.mem.base != ZYDIS_REGISTER_ESP ||
          operand.mem.index != ZYDIS_REGISTER_NONE ||
          operand.mem.disp.value >= 0 || operand.mem.disp.value % 4 != 0)
        return fail("return_jump requires JMP dword ptr [esp - n] with n a positive multiple of 4");
      // This is a return to the lifted caller, not a computed jump table:
      // validate the listed continuations without promoting them to roots.
      for (uint64_t target : site.targets) {
        Insn continuation;
        if (!m.RangeOf(target) || !decoder.Decode(*this, target, &continuation))
          return fail("return_jump return address must decode in scoped code");
      }
      return_jumps.emplace(va, site.targets);
    } else {
      if (operand.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        if (!operand.imm.is_relative || !roots.count(RelTarget(insn)))
          return fail("call_continuation direct JMP must target a scoped entry");
      } else if (operand.size != 32 ||
                 (operand.type != ZYDIS_OPERAND_TYPE_REGISTER &&
                  operand.type != ZYDIS_OPERAND_TYPE_MEMORY)) {
        return fail("call_continuation requires a near JMP");
      }
      const uint64_t target = site.targets.front();
      if (!roots.count(target))
        return fail("call_continuation return address must be a scoped entry");
      call_continuations.emplace(va, target);
    }
  }
  entries.insert(roots.begin(), roots.end());
  entries.insert(bindings.begin(), bindings.end());
  external.insert(bindings.begin(), bindings.end());
  return true;
}

bool Program::UsesCapturedCode(uint64_t va, size_t n) const {
  if (code_bytes.empty()) return false;
  auto next = code_bytes.lower_bound(va);
  if (next != code_bytes.end() && next->first - va < n) return true;
  if (next == code_bytes.begin()) return false;
  auto prev = std::prev(next);
  return va - prev->first < prev->second.size();
}

}  // namespace lifter
