#include "function.h"

#include <algorithm>
#include <cstdio>
#include <deque>

#include "runtime/unwind.h"

namespace lifter {

Decoder::Decoder(bool x64) {
  if (x64)
    ZydisDecoderInit(&dec_, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
  else
    ZydisDecoderInit(&dec_, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
  ZydisFormatterInit(&fmt_, ZYDIS_FORMATTER_STYLE_INTEL);
}

bool Decoder::Decode(const Program& p, uint64_t va, Insn* out) const {
  out->va = va;
  out->ok = false;
  if (!p.InText(va)) return false;
  size_t n = p.BytesLeft(va);
  if (n > ZYDIS_MAX_INSTRUCTION_LENGTH) n = ZYDIS_MAX_INSTRUCTION_LENGTH;
  out->ok = ZYAN_SUCCESS(
      ZydisDecoderDecodeFull(&dec_, p.Bytes(va), n, &out->d, out->ops));
  return out->ok;
}

std::string Decoder::Format(const Insn& in) const {
  if (!in.ok) return "(bad)";
  char buf[256];
  ZydisFormatterFormatInstruction(&fmt_, &in.d, in.ops,
                                  in.d.operand_count_visible, buf, sizeof buf,
                                  in.va, ZYAN_NULL);
  return buf;
}

uint64_t RelTarget(const Insn& in) {
  ZyanU64 t = 0;
  ZydisCalcAbsoluteAddress(&in.d, &in.ops[0], in.va, &t);
  // 32-bit code wraps around the 4 GiB address space.
  return in.d.machine_mode == ZYDIS_MACHINE_MODE_LONG_64 ? t : uint32_t(t);
}

namespace {

bool IsJcc(ZydisMnemonic m) {
  switch (m) {
    case ZYDIS_MNEMONIC_JB: case ZYDIS_MNEMONIC_JBE: case ZYDIS_MNEMONIC_JL:
    case ZYDIS_MNEMONIC_JLE: case ZYDIS_MNEMONIC_JNB: case ZYDIS_MNEMONIC_JNBE:
    case ZYDIS_MNEMONIC_JNL: case ZYDIS_MNEMONIC_JNLE: case ZYDIS_MNEMONIC_JNO:
    case ZYDIS_MNEMONIC_JNP: case ZYDIS_MNEMONIC_JNS: case ZYDIS_MNEMONIC_JNZ:
    case ZYDIS_MNEMONIC_JO: case ZYDIS_MNEMONIC_JP: case ZYDIS_MNEMONIC_JS:
    case ZYDIS_MNEMONIC_JZ: case ZYDIS_MNEMONIC_JCXZ: case ZYDIS_MNEMONIC_JECXZ:
    case ZYDIS_MNEMONIC_LOOP: case ZYDIS_MNEMONIC_LOOPE:
    case ZYDIS_MNEMONIC_LOOPNE:
      return true;
    default:
      return false;
  }
}

}  // namespace

bool IsOtherEntry(const Program& p, const Function& f, uint64_t t) {
  return t != f.entry && p.Splits(t);
}

Flow Classify(const Program& p, const Function& f, const Insn& in,
              uint64_t* target) {
  *target = 0;
  if (!in.ok) return Flow::Stop;
  const auto& d = in.d;
  const auto& op0 = in.ops[0];
  switch (d.mnemonic) {
    case ZYDIS_MNEMONIC_RET:
      return p.ret_table_sites.count(in.va) ? Flow::JumpTable : Flow::Return;
    case ZYDIS_MNEMONIC_IRET:
    case ZYDIS_MNEMONIC_IRETD:
      return Flow::Return;
    case ZYDIS_MNEMONIC_INT3:
    case ZYDIS_MNEMONIC_INT1:
      // Delivered to the 32-bit guest SEH chain; a handler can continue at
      // the next instruction, so the code after it is reachable. x64 trap
      // delivery is not implemented, so there it stays fatal.
      return p.x64 ? Flow::Stop : Flow::Fall;
    case ZYDIS_MNEMONIC_INT:
      // A software interrupt is fatal here (no handler), but its
      // fall-through is still lifted as the reference path.
      return Flow::Fall;
    case ZYDIS_MNEMONIC_HLT:
    case ZYDIS_MNEMONIC_UD2:
    case ZYDIS_MNEMONIC_INTO:
      return Flow::Stop;
    case ZYDIS_MNEMONIC_JMP:
      if (op0.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        *target = RelTarget(in);
        return IsOtherEntry(p, f, *target) ? Flow::TailCall : Flow::Jump;
      }
      if (op0.type == ZYDIS_OPERAND_TYPE_POINTER) return Flow::Stop;
      if (p.return_jumps.count(in.va)) return Flow::Return;
      return p.jumptables.count(in.va) ? Flow::JumpTable : Flow::TailDispatch;
    case ZYDIS_MNEMONIC_CALL:
      if (op0.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        *target = RelTarget(in);
        if (p.noreturn.count(*target)) return Flow::Stop;
      } else if (op0.type == ZYDIS_OPERAND_TYPE_MEMORY &&
                 op0.mem.base == ZYDIS_REGISTER_NONE &&
                 op0.mem.index == ZYDIS_REGISTER_NONE &&
                 p.noreturn_iat.count(
                     static_cast<uint32_t>(op0.mem.disp.value))) {
        return Flow::Stop;
      } else if (op0.type == ZYDIS_OPERAND_TYPE_MEMORY &&
                 op0.mem.base == ZYDIS_REGISTER_RIP &&
                 p.noreturn_iat.count(in.next() + op0.mem.disp.value)) {
        return Flow::Stop;
      }
      return Flow::Fall;
    default:
      break;
  }
  if (IsJcc(d.mnemonic)) {
    *target = RelTarget(in);
    return Flow::Branch;
  }
  return Flow::Fall;
}

namespace {

// The 64-bit register enclosing r (rax for eax, ax, al and ah alike), so
// comparisons work for both 32-bit and x64 code.
ZydisRegister Full(ZydisRegister r) {
  return ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r);
}

bool WritesReg(const Insn& in, ZydisRegister r) {
  for (int i = 0; i < in.d.operand_count; i++)
    if (in.ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
        (in.ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) &&
        Full(in.ops[i].reg.value) == Full(r))
      return true;
  return false;
}

bool WritesFlags(const Insn& in) {
  return in.d.cpu_flags &&
         (in.d.cpu_flags->modified | in.d.cpu_flags->set_0 |
          in.d.cpu_flags->set_1 | in.d.cpu_flags->undefined) != 0;
}

// The decoded instruction of f that ends at va, if any.
const Insn* Before(const Function& f, uint64_t va) {
  auto it = f.insns.lower_bound(va);
  if (it == f.insns.begin()) return nullptr;
  --it;
  return it->second.ok && it->second.next() == va ? &it->second : nullptr;
}

}  // namespace

namespace {

// The .pdata entry whose range holds va, or null.
const recomp::PeFunction* PdataAt(const recomp::PeImage& img, uint64_t va) {
  const auto& f = img.functions;
  auto it = std::upper_bound(f.begin(), f.end(), va,
                             [](uint64_t v, const recomp::PeFunction& e) { return v < e.begin; });
  if (it == f.begin()) return nullptr;
  --it;
  return va < it->end ? &*it : nullptr;
}

// The start of the function a .pdata range belongs to: chained fragments
// (code the compiler moved out of line) lead to their parent, in short
// form (unwind RVA with bit 0 set) or through the UNWIND_INFO.
uint64_t PrimaryOf(const Program& p, const recomp::PeImage& img, const recomp::PeFunction* f) {
  for (int depth = 0; f && f->chained() && depth < 32; depth++) {
    uint64_t parent = p.mem.read<uint32_t>(f->entry + 8) & 1
                          ? f->unwind
                          : recomp::unwind::Read(p.mem, img.image_base, f->unwind).chained;
    f = PdataAt(img, img.image_base + p.mem.read<uint32_t>(parent));
  }
  return f ? f->begin : 0;
}

// x64 MSVC switches: a table of 32-bit RVAs indexed off the image base
// (which some register holds), sometimes through a byte index table, with
// the index widened between the bounds check and the load:
//   cmp eI, N; ja default; [movsxd rI, eJ | cdqe] [lea rB, [__ImageBase]]
//   [movzx eI, byte [rK + rB + index_rva]] mov eT, [rB + rI*4 + table_rva]
//   add rT, rB; jmp rT
// Without a bounds check (an index the compiler knows is in range, such as
// a state variable), the table runs while its entries target the jmp's own
// function, to the end of the .pdata range that holds it (MSVC places a
// function's tables inside its range, after the code).
bool RecoverJumpTable64(const Program& p, const Function& f, const Insn& jmp,
                        std::vector<uint64_t>* targets) {
  const auto& j0 = jmp.ops[0];
  if (!jmp.ok || jmp.d.mnemonic != ZYDIS_MNEMONIC_JMP ||
      j0.type != ZYDIS_OPERAND_TYPE_REGISTER)
    return false;
  const Module* mod = p.TextOf(jmp.va);
  const uint64_t image = mod->img.image_base;
  auto in_text = [&](uint64_t a, uint64_t n) {
    return p.TextOf(a) == mod && p.ContainsCode(a, n);
  };
  auto reg = [](const ZydisDecodedOperand& o) {
    return o.type == ZYDIS_OPERAND_TYPE_REGISTER ? Full(o.reg.value) : ZYDIS_REGISTER_NONE;
  };
  const ZydisRegister t = Full(j0.reg.value);
  enum { kAdd, kLoad, kJa, kCmp } state = kAdd;
  ZydisRegister idx = ZYDIS_REGISTER_NONE, base = ZYDIS_REGISTER_NONE;
  uint64_t table = 0, index = 0;
  bool two_level = false;
  auto unbounded = [&]() {
    if (state < kJa || two_level) return false;
    const recomp::PeImage& img = mod->img;
    const uint64_t home = PrimaryOf(p, img, PdataAt(img, jmp.va));
    const recomp::PeFunction* holder = PdataAt(img, table);
    if (!home || !holder || PrimaryOf(p, img, holder) != home) return false;
    targets->clear();
    for (uint64_t a = table; a + 4 <= holder->end; a += 4) {
      uint64_t tv = image + p.mem.read<uint32_t>(a);
      if (p.TextOf(tv) != mod || PrimaryOf(p, img, PdataAt(img, tv)) != home) break;
      if (std::find(targets->begin(), targets->end(), tv) == targets->end())
        targets->push_back(tv);
    }
    return !targets->empty();
  };
  const Insn* in = &jmp;
  for (int steps = 0; steps < 16; steps++) {
    in = Before(f, in->va);
    if (!in) return unbounded();
    const auto& d = in->d;
    const auto& o0 = in->ops[0];
    const auto& o1 = in->ops[1];
    switch (state) {
      case kAdd:
        if (d.mnemonic == ZYDIS_MNEMONIC_ADD && reg(o0) == t && o0.size == 64 &&
            o1.type == ZYDIS_OPERAND_TYPE_REGISTER) {
          state = kLoad;
        } else if (WritesReg(*in, t) || d.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE) {
          return false;
        }
        break;
      case kLoad:
        if ((d.mnemonic == ZYDIS_MNEMONIC_MOV || d.mnemonic == ZYDIS_MNEMONIC_MOVSXD) &&
            reg(o0) == t && o1.type == ZYDIS_OPERAND_TYPE_MEMORY && o1.size == 32 &&
            o1.mem.base != ZYDIS_REGISTER_NONE && o1.mem.base != ZYDIS_REGISTER_RIP &&
            o1.mem.index != ZYDIS_REGISTER_NONE && o1.mem.scale == 4) {
          idx = Full(o1.mem.index);
          base = Full(o1.mem.base);
          table = image + uint64_t(o1.mem.disp.value);
          state = kJa;
        } else if (WritesReg(*in, t) || d.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE) {
          return false;
        }
        break;
      case kJa:
        if (d.mnemonic == ZYDIS_MNEMONIC_JNBE) {
          state = kCmp;
        } else if (!two_level && d.mnemonic == ZYDIS_MNEMONIC_MOVZX && reg(o0) == idx &&
                   o1.type == ZYDIS_OPERAND_TYPE_MEMORY && o1.size == 8 &&
                   o1.mem.index != ZYDIS_REGISTER_NONE && o1.mem.scale == 1 &&
                   (Full(o1.mem.base) == base || Full(o1.mem.index) == base)) {
          // The image base register is either operand of the byte load.
          two_level = true;
          index = image + uint64_t(o1.mem.disp.value);
          idx = Full(o1.mem.base) == base ? Full(o1.mem.index) : Full(o1.mem.base);
        } else if ((d.mnemonic == ZYDIS_MNEMONIC_MOVSXD ||
                    (d.mnemonic == ZYDIS_MNEMONIC_MOV && o0.size == 32)) &&
                   reg(o0) == idx && o1.type == ZYDIS_OPERAND_TYPE_REGISTER) {
          idx = Full(o1.reg.value);  // widened from another register
        } else if (d.mnemonic == ZYDIS_MNEMONIC_CDQE && idx == ZYDIS_REGISTER_RAX) {
          // rax from eax: same register
        } else if (WritesReg(*in, idx) || d.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE) {
          return unbounded();
        }
        break;
      case kCmp:
        if (!WritesFlags(*in)) {
          if (WritesReg(*in, idx)) return unbounded();
          break;
        }
        if (d.mnemonic != ZYDIS_MNEMONIC_CMP || reg(o0) != idx ||
            o1.type != ZYDIS_OPERAND_TYPE_IMMEDIATE || o1.imm.value.u >= 4096)
          return unbounded();
        uint32_t cases = static_cast<uint32_t>(o1.imm.value.u) + 1;
        if (two_level) {
          if (!in_text(index, cases)) return false;
          uint32_t n = cases;
          cases = 0;
          for (uint32_t i = 0; i < n; i++)
            cases = std::max<uint32_t>(cases, p.mem.read<uint8_t>(index + i) + 1u);
        }
        if (!in_text(table, uint64_t(cases) * 4)) return false;
        targets->clear();
        for (uint32_t i = 0; i < cases; i++) {
          uint64_t tv = image + p.mem.read<uint32_t>(table + 4 * i);
          if (p.TextOf(tv) != mod) return false;
          if (std::find(targets->begin(), targets->end(), tv) == targets->end())
            targets->push_back(tv);
        }
        return true;
    }
  }
  return unbounded();
}

}  // namespace

namespace {

// The bounds-checked forms whose table is read forward from the jmp's
// displacement. Split out so the negative-index and unmasked forms below
// can run when this shape does not match.
bool RecoverLinearTable32(const Program& p, const Function& f, const Insn& jmp,
                          std::vector<uint64_t>* targets) {
  const auto& m = jmp.ops[0];
  if (!jmp.ok || jmp.d.mnemonic != ZYDIS_MNEMONIC_JMP ||
      m.type != ZYDIS_OPERAND_TYPE_MEMORY || m.mem.base != ZYDIS_REGISTER_NONE ||
      m.mem.index == ZYDIS_REGISTER_NONE || m.mem.scale != 4)
    return false;
  // MSVC places the tables in .text after the function.
  const Module* mod = p.TextOf(jmp.va);
  auto in_text = [&](uint64_t a, uint32_t n) {
    return p.TextOf(a) == mod && p.ContainsCode(a, n);
  };
  // MSVC also loads the byte index into a register's low byte after
  // clearing the whole register (`xor edx, edx; mov dl, [eax+index]`).
  // That leaves the upper bits known zero without a movzx, and is common
  // enough (it is the form the compiler emits when the 8-bit load cannot
  // use movzx's encoding) that the same bounds-checked shape must accept
  // it. A low-byte write alone is not enough: the register must be proven
  // zeroed first, or the jump index would carry stale bits.
  auto low_byte_of = [](ZydisRegister reg) {
    switch (reg) {
      case ZYDIS_REGISTER_EAX: case ZYDIS_REGISTER_RAX: return ZYDIS_REGISTER_AL;
      case ZYDIS_REGISTER_ECX: case ZYDIS_REGISTER_RCX: return ZYDIS_REGISTER_CL;
      case ZYDIS_REGISTER_EDX: case ZYDIS_REGISTER_RDX: return ZYDIS_REGISTER_DL;
      case ZYDIS_REGISTER_EBX: case ZYDIS_REGISTER_RBX: return ZYDIS_REGISTER_BL;
      case ZYDIS_REGISTER_ESP: case ZYDIS_REGISTER_RSP: return ZYDIS_REGISTER_SPL;
      case ZYDIS_REGISTER_EBP: case ZYDIS_REGISTER_RBP: return ZYDIS_REGISTER_BPL;
      case ZYDIS_REGISTER_ESI: case ZYDIS_REGISTER_RSI: return ZYDIS_REGISTER_SIL;
      case ZYDIS_REGISTER_EDI: case ZYDIS_REGISTER_RDI: return ZYDIS_REGISTER_DIL;
      case ZYDIS_REGISTER_R8: return ZYDIS_REGISTER_R8B;
      case ZYDIS_REGISTER_R9: return ZYDIS_REGISTER_R9B;
      case ZYDIS_REGISTER_R10: return ZYDIS_REGISTER_R10B;
      case ZYDIS_REGISTER_R11: return ZYDIS_REGISTER_R11B;
      case ZYDIS_REGISTER_R12: return ZYDIS_REGISTER_R12B;
      case ZYDIS_REGISTER_R13: return ZYDIS_REGISTER_R13B;
      case ZYDIS_REGISTER_R14: return ZYDIS_REGISTER_R14B;
      case ZYDIS_REGISTER_R15: return ZYDIS_REGISTER_R15B;
      default: return ZYDIS_REGISTER_NONE;
    }
  };
  // True when `in` makes the whole of `reg` zero (and therefore its upper
  // bits, which is what a following low-byte load needs).
  auto zeroes_register = [&](const Insn& in, ZydisRegister reg) {
    const auto& a = in.ops[0];
    const auto& b = in.ops[1];
    if (a.type != ZYDIS_OPERAND_TYPE_REGISTER || Full(a.reg.value) != reg)
      return false;
    // A 16- or 8-bit write leaves the bits above it unchanged; only a
    // 32-bit (or wider) clear proves the jump index's upper bits are zero.
    if (ZydisRegisterGetWidth(ZYDIS_MACHINE_MODE_LEGACY_32, a.reg.value) < 32)
      return false;
    if (in.d.mnemonic == ZYDIS_MNEMONIC_XOR || in.d.mnemonic == ZYDIS_MNEMONIC_SUB)
      return b.type == ZYDIS_OPERAND_TYPE_REGISTER && Full(b.reg.value) == reg;
    if (in.d.mnemonic == ZYDIS_MNEMONIC_MOV)
      return b.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && b.imm.value.u == 0;
    if (in.d.mnemonic == ZYDIS_MNEMONIC_AND)
      return b.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && b.imm.value.u == 0;
    return false;
  };
  // Walk back from the jmp through the straight-line code before it
  // (the compiler schedules unrelated instructions in between, e.g. a
  // run of x87 loads and stores): an optional movzx (or a proven
  // zero-extended byte load), the ja, then the cmp that sets its flags.
  ZydisRegister r = m.mem.index;
  ZydisRegister byte_reg = ZYDIS_REGISTER_NONE;
  uint32_t index = 0;
  bool two_level = false, seen_ja = false, byte_zeroed = false;
  const Insn* in = &jmp;
  for (int steps = 0; steps < 16; steps++) {
    in = Before(f, in->va);
    if (!in) return false;
    const auto& o0 = in->ops[0];
    const auto& o1 = in->ops[1];
    if (!seen_ja) {
      if (in->d.mnemonic == ZYDIS_MNEMONIC_JNBE) {
        if (byte_reg != ZYDIS_REGISTER_NONE && !byte_zeroed) return false;
        seen_ja = true;
      } else if (!two_level && in->d.mnemonic == ZYDIS_MNEMONIC_MOVZX &&
                 o0.type == ZYDIS_OPERAND_TYPE_REGISTER &&
                 Full(o0.reg.value) == Full(r) &&
                 o1.type == ZYDIS_OPERAND_TYPE_MEMORY && o1.size == 8 &&
                 o1.mem.base != ZYDIS_REGISTER_NONE &&
                 o1.mem.index == ZYDIS_REGISTER_NONE) {
        two_level = true;
        index = static_cast<uint32_t>(o1.mem.disp.value);
        r = o1.mem.base;
      } else if (!two_level && in->d.mnemonic == ZYDIS_MNEMONIC_MOV &&
                 o0.type == ZYDIS_OPERAND_TYPE_REGISTER &&
                 o0.reg.value == low_byte_of(Full(r)) &&
                 o1.type == ZYDIS_OPERAND_TYPE_MEMORY && o1.size == 8 &&
                 o1.mem.base != ZYDIS_REGISTER_NONE &&
                 o1.mem.index == ZYDIS_REGISTER_NONE) {
        // The jump index is only partially written; the scan below must
        // find the write that cleared its upper bits before the bounds
        // check.
        two_level = true;
        byte_reg = Full(r);
        index = static_cast<uint32_t>(o1.mem.disp.value);
        r = o1.mem.base;
      } else if (byte_reg != ZYDIS_REGISTER_NONE && !byte_zeroed &&
                 WritesReg(*in, byte_reg)) {
        if (!zeroes_register(*in, byte_reg)) return false;
        byte_zeroed = true;
      } else if (WritesReg(*in, r) || in->d.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE) {
        return false;
      }
      continue;
    }
    if (!WritesFlags(*in)) {
      if (WritesReg(*in, r) || in->d.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE) return false;
      continue;
    }
    if (in->d.mnemonic != ZYDIS_MNEMONIC_CMP ||
        o0.type != ZYDIS_OPERAND_TYPE_REGISTER || Full(o0.reg.value) != Full(r))
      return false;
    uint64_t bound;
    if (o1.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
      bound = o1.imm.value.u;
    } else if (o1.type == ZYDIS_OPERAND_TYPE_REGISTER) {
      // The bound in a register the compiler loaded with a constant
      // earlier (hoisted out of a loop): the last write to it before the
      // cmp must be that `mov reg, imm`.
      ZydisRegister b = Full(o1.reg.value);
      const Insn* w = in;
      bool found = false;
      for (int back = 0; back < 64 && !found; back++) {
        w = Before(f, w->va);
        if (!w) return false;
        if (!WritesReg(*w, b)) continue;
        if (w->d.mnemonic != ZYDIS_MNEMONIC_MOV ||
            w->ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
            Full(w->ops[0].reg.value) != b ||
            w->ops[1].type != ZYDIS_OPERAND_TYPE_IMMEDIATE)
          return false;
        bound = w->ops[1].imm.value.u;
        found = true;
      }
      if (!found) return false;
    } else {
      return false;
    }
    if (bound >= 4096) return false;
    uint32_t cases = static_cast<uint32_t>(bound) + 1;
    if (two_level) {
      // A byte index table picks the entry.
      if (!in_text(index, cases)) return false;
      uint32_t n = cases;
      cases = 0;
      for (uint32_t i = 0; i < n; i++)
        cases = std::max<uint32_t>(cases, p.mem.read<uint8_t>(index + i) + 1u);
    }
    if (!in_text(static_cast<uint32_t>(m.mem.disp.value), cases * 4)) return false;
    targets->clear();
    for (uint32_t i = 0; i < cases; i++) {
      uint64_t t = p.mem.read<uint32_t>(static_cast<uint32_t>(m.mem.disp.value) + 4 * i);
      if (p.TextOf(t) != mod) return false;
      // Cases often share a target; each becomes one switch case.
      if (std::find(targets->begin(), targets->end(), t) == targets->end())
        targets->push_back(t);
    }
    return true;
  }
  return false;
}

// True if [va, va+n) is inside one mapped section of m. Switch tables may
// live in .data (an x87 or floating-point dispatch), not just .text.
bool InSection(const Module& m, uint64_t va, uint64_t n) {
  for (const auto& s : m.img.sections)
    if (va >= s.va && va - s.va <= s.vsize && n <= s.vsize - (va - s.va))
      return true;
  return false;
}

const recomp::PeSection* SectionAt(const Module& m, uint64_t va) {
  for (const auto& s : m.img.sections)
    if (va >= s.va && va - s.va < s.vsize) return &s;
  return nullptr;
}

// A recovered table entry must be executable code in the same function.
// Without a symbol end, keep it within a generous distance of the entry:
// a switch table never points into an unrelated function.
bool IsTableTarget(const Program& p, const Module& m, const Function& f,
                   uint64_t t) {
  if (p.TextOf(t) != &m || !p.ContainsCode(t, 1)) return false;
  if (f.end) return t >= f.entry && t < f.end;
  return t >= f.entry && t < f.entry + 0x100000;
}

bool ReadTableTargets(const Program& p, const Module& m, const Function& f,
                      uint64_t table, uint32_t cases,
                      std::vector<uint64_t>* targets) {
  if (!cases || cases > 4096) return false;
  if (!InSection(m, table, uint64_t(cases) * 4)) return false;
  targets->clear();
  for (uint32_t i = 0; i < cases; i++) {
    const uint64_t t = p.mem.read<uint32_t>(table + 4 * i);
    if (!IsTableTarget(p, m, f, t)) return false;
    if (std::find(targets->begin(), targets->end(), t) == targets->end())
      targets->push_back(t);
  }
  return !targets->empty();
}

bool FindJccTo(const Function& f, uint64_t target, const Insn** branch) {
  for (const auto& [va, in] : f.insns) {
    (void)va;
    if (in.ok && IsJcc(in.d.mnemonic) && RelTarget(in) == target) {
      *branch = &in;
      return true;
    }
  }
  return false;
}

// The bounds check feeding a negative-index table is either a `jb`/`jbe`
// after `sub r, k` (the tail of _memmove) or a `cmp r, N; jb` before a
// `neg r`. The linear scan above cannot see the first form because the
// instruction before the jmp is the other branch's table, and cannot see
// the second because the `neg` intervenes.
bool RecoverNegativeIndexTable32(const Program& p, const Function& f,
                                 const Insn& jmp,
                                 std::vector<uint64_t>* targets) {
  const auto& m = jmp.ops[0];
  if (jmp.d.mnemonic != ZYDIS_MNEMONIC_JMP ||
      m.type != ZYDIS_OPERAND_TYPE_MEMORY ||
      m.mem.base != ZYDIS_REGISTER_NONE ||
      m.mem.index == ZYDIS_REGISTER_NONE || m.mem.scale != 4)
    return false;
  const Module* mod = p.TextOf(jmp.va);
  if (!mod) return false;
  const ZydisRegister idx = Full(m.mem.index);
  const uint32_t disp = uint32_t(m.mem.disp.value);

  // neg r; jmp [r*4+disp]: cmp r,N; jb neg
  if (const Insn* neg = Before(f, jmp.va);
      neg && neg->ok && neg->d.mnemonic == ZYDIS_MNEMONIC_NEG &&
      neg->ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
      Full(neg->ops[0].reg.value) == idx) {
    const Insn* br = nullptr;
    if (!FindJccTo(f, neg->va, &br)) return false;
    const Insn* cmp = Before(f, br->va);
    if (!cmp || !cmp->ok || cmp->d.mnemonic != ZYDIS_MNEMONIC_CMP ||
        cmp->ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
        Full(cmp->ops[0].reg.value) != idx ||
        cmp->ops[1].type != ZYDIS_OPERAND_TYPE_IMMEDIATE)
      return false;
    const uint64_t n = cmp->ops[1].imm.value.u;
    uint32_t cases;
    switch (br->d.mnemonic) {
      case ZYDIS_MNEMONIC_JB:
      case ZYDIS_MNEMONIC_JL:
        cases = uint32_t(n);  // index 0 .. n-1
        break;
      case ZYDIS_MNEMONIC_JBE:
      case ZYDIS_MNEMONIC_JLE:
        cases = uint32_t(n) + 1;  // index 0 .. n
        break;
      default:
        return false;
    }
    if (cases == 0 || cases > 4096) return false;
    const uint32_t table = disp - 4u * (cases - 1);
    return ReadTableTargets(p, *mod, f, table, cases, targets);
  }

  // sub r,k; jb jmp [r*4+disp]: r is -k..-1 (or -k..0 for jbe).
  const Insn* br = nullptr;
  if (!FindJccTo(f, jmp.va, &br)) return false;
  const Insn* sub = Before(f, br->va);
  if (!sub || !sub->ok || sub->d.mnemonic != ZYDIS_MNEMONIC_SUB ||
      sub->ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
      Full(sub->ops[0].reg.value) != idx ||
      sub->ops[1].type != ZYDIS_OPERAND_TYPE_IMMEDIATE)
    return false;
  const uint64_t k = sub->ops[1].imm.value.u;
  if (k == 0 || k > 4096) return false;
  uint32_t cases;
  if (br->d.mnemonic == ZYDIS_MNEMONIC_JB)
    cases = uint32_t(k);
  else if (br->d.mnemonic == ZYDIS_MNEMONIC_JBE)
    cases = uint32_t(k) + 1;
  else
    return false;
  const uint32_t table = disp - 4u * uint32_t(k);
  return ReadTableTargets(p, *mod, f, table, cases, targets);
}

// MSVC switches with no bounds check at the jmp: `and r, mask; jmp
// [r*4+table]` (the table may be in .data), or a table in .text whose
// entries all target the same function. Every entry is validated as code
// in that function, so reading a few words of unrelated data cannot turn
// it into case labels.
bool RecoverUnmaskedTable32(const Program& p, const Function& f,
                            const Insn& jmp,
                            std::vector<uint64_t>* targets) {
  const auto& m = jmp.ops[0];
  if (jmp.d.mnemonic != ZYDIS_MNEMONIC_JMP ||
      m.type != ZYDIS_OPERAND_TYPE_MEMORY ||
      m.mem.base != ZYDIS_REGISTER_NONE ||
      m.mem.index == ZYDIS_REGISTER_NONE || m.mem.scale != 4)
    return false;
  const Module* mod = p.TextOf(jmp.va);
  if (!mod) return false;
  const ZydisRegister idx = Full(m.mem.index);
  const uint32_t disp = uint32_t(m.mem.disp.value);
  if (!SectionAt(*mod, disp)) return false;

  uint32_t cases = 0;
  const Insn* in = &jmp;
  for (int steps = 0; steps < 8; steps++) {
    in = Before(f, in->va);
    if (!in) break;
    if (in->d.mnemonic == ZYDIS_MNEMONIC_AND &&
        in->ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
        Full(in->ops[0].reg.value) == idx &&
        in->ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
        in->ops[1].imm.value.u < 4096) {
      cases = uint32_t(in->ops[1].imm.value.u) + 1;
      break;
    }
    if (WritesReg(*in, idx) || in->d.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE)
      break;
  }

  // Without a mask, only an executable table may be read: .data there is
  // just data, and its values may be code addresses by coincidence.
  if (!cases && !p.ContainsCode(disp, 4)) return false;

  const uint32_t limit = cases ? cases : 4096;
  targets->clear();
  for (uint32_t i = 0; i < limit; i++) {
    const uint64_t at = disp + 4 * i;
    if (!InSection(*mod, at, 4)) break;
    const uint64_t t = p.mem.read<uint32_t>(at);
    if (!IsTableTarget(p, *mod, f, t)) {
      if (cases) return false;  // the mask promised this many entries
      break;
    }
    if (std::find(targets->begin(), targets->end(), t) == targets->end())
      targets->push_back(t);
  }
  return !targets->empty();
}

}  // namespace

bool RecoverJumpTable(const Program& p, const Function& f, const Insn& jmp,
                      std::vector<uint64_t>* targets) {
  if (p.x64) return RecoverJumpTable64(p, f, jmp, targets);
  if (RecoverLinearTable32(p, f, jmp, targets)) return true;
  if (RecoverNegativeIndexTable32(p, f, jmp, targets)) return true;
  return RecoverUnmaskedTable32(p, f, jmp, targets);
}

void BuildFunction(const Program& p, const Decoder& dec, uint64_t entry,
                   Function* out) {
  Function& f = *out;
  f.entry = entry;
  if (auto it = p.function_ends.find(entry); it != p.function_ends.end())
    f.end = it->second;
  std::deque<uint64_t> work{entry};
  f.labels.insert(entry);

  auto reach = [&](uint64_t va) {
    if (!p.InText(va)) {
      char buf[96];
      std::snprintf(buf, sizeof buf, "branch to %08llX outside executable code",
                    (unsigned long long)va);
      f.warnings.push_back(buf);
      return;
    }
    // Falling or jumping into another function's entry is a tail call,
    // handled by the emitter; never lift that code into this function.
    if (IsOtherEntry(p, f, va)) {
      f.tail_calls.insert(va);
      return;
    }
    if (!f.insns.count(va)) work.push_back(va);
  };

  while (!work.empty()) {
    uint64_t va = work.front();
    work.pop_front();
    if (f.insns.count(va)) continue;
    Insn in;
    dec.Decode(p, va, &in);
    f.insns.emplace(va, in);
    if (!in.ok) {
      char buf[64];
      std::snprintf(buf, sizeof buf, "undecodable bytes at %08llX",
                    (unsigned long long)va);
      f.warnings.push_back(buf);
      continue;
    }
    uint64_t t = 0;
    switch (Classify(p, f, in, &t)) {
      case Flow::Fall:
        if (in.d.mnemonic == ZYDIS_MNEMONIC_CALL &&
            in.ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
          uint64_t ct = RelTarget(in);
          if (ct != in.next()) f.direct_calls.insert(ct);
          if (p.setjmps.count(ct)) f.setjmp_returns.insert(in.next());
        }
        reach(in.next());
        break;
      case Flow::Branch:
        if (IsOtherEntry(p, f, t)) {
          f.tail_calls.insert(t);
        } else {
          f.labels.insert(t);
          reach(t);
        }
        reach(in.next());
        break;
      case Flow::Jump:
        f.labels.insert(t);
        reach(t);
        break;
      case Flow::TailCall:
        f.tail_calls.insert(t);
        break;
      case Flow::JumpTable:
        for (uint64_t jt : p.jumptables.at(va)) {
          if (IsOtherEntry(p, f, jt)) {
            f.tail_calls.insert(jt);
          } else {
            f.labels.insert(jt);
            reach(jt);
          }
        }
        break;
      case Flow::TailDispatch:
      case Flow::Return:
      case Flow::Stop:
        break;
    }
  }
}

}  // namespace lifter
