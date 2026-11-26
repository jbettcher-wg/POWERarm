// SPDX-License-Identifier: MIT
//
// A64 general-purpose register loads and stores: literal, unsigned offset,
// unscaled, pre/post-indexed, register offset with extend, pairs, and the
// unprivileged forms (identical to unscaled at EL0).
//
// For Rt == Rn with writeback the architecture leaves the result UNKNOWN; a
// store writes the value of Rt before the writeback and a load's value wins
// over the writeback. Memory is accessed before any register is written, so a
// faulting access leaves the registers as they were.
#include <algorithm>
#include <bit>
#include "Interface/Core/A64Frontend/IRBuilder.h"
#include "Interface/Core/A64Frontend/TranslateCommon.h"
#include "Interface/Context/Context.h"

#include <cstdlib>
#include <cstring>
#include <utility>

namespace FEXCore::A64 {
using namespace FEXCore::IR;

namespace {
  enum class MemOp { Store, Load, Prefetch, Unallocated };

  struct OpcDecode {
    MemOp Op;
    bool SignExtend;
    bool Is64Dest;
  };

  // Arm pseudocode for size:opc in the single-register load/store groups.
  OpcDecode DecodeSizeOpc(uint32_t Size, uint32_t Opc) {
    if ((Opc & 2) == 0) {
      return {(Opc & 1) ? MemOp::Load : MemOp::Store, false, Size == 3};
    }
    if (Size == 3) {
      return {(Opc & 1) ? MemOp::Unallocated : MemOp::Prefetch, false, true};
    }
    if (Size == 2 && (Opc & 1)) {
      return {MemOp::Unallocated, false, false};
    }
    return {MemOp::Load, true, (Opc & 1) == 0};
  }

  // The register-offset forms' `option` field, restricted to the four values
  // the encoding allows there (bit 1 set): 010 UXTW, 011 LSL/UXTX, 110 SXTW,
  // 111 SXTX. UXTX and SXTX both mean "the whole 64-bit register", which is
  // MemOffsetType::SXTX -- no extension at all.
  IR::MemOffsetType ExtendOffsetType(uint32_t Option) {
    switch (Option) {
    case 0b010: return IR::MemOffsetType::UXTW;
    case 0b110: return IR::MemOffsetType::SXTW;
    default: return IR::MemOffsetType::SXTX;
    }
  }
} // namespace

void IRBuilder::LoadStoreSingle(bool IsLoad, OpSize Size, bool SignExtend, bool Is64Dest, uint32_t Rt, Ref Address, Ref Offset,
                                IR::MemOffsetType OffsetType, uint8_t OffsetScale) {
  if (!Offset) {
    Offset = Invalid();
  }
  if (!IsLoad) {
    _StoreMem(RegClass::GPR, Size, LoadX(Rt), Address, Offset, OpSize::i8Bit, OffsetType, OffsetScale);
    return;
  }

  Ref Value = _LoadMem(RegClass::GPR, Size, Address, Offset, OpSize::i8Bit, OffsetType, OffsetScale);
  if (SignExtend && Size != OpSize::i64Bit) {
    Value = _Sbfe(OpSize::i64Bit, IR::OpSizeAsBits(Size), 0, Value);
  }
  // Narrow loads are zero-extended by LoadMem; sign-extended W loads are
  // truncated by StoreW.
  StoreReg(Rt, Is64Dest, Value);
}

// ---------------------------------------------------------------------------
// Literal
// ---------------------------------------------------------------------------

bool IRBuilder::LDR_lit_gen(uint32_t Word) {
  const bool Is64 = Bit(Word, 30);
  Ref Address = PCValue(CurrentPC + SignExtend(Bits(Word, 23, 5), 19) * 4);
  LoadStoreSingle(true, Is64 ? OpSize::i64Bit : OpSize::i32Bit, false, Is64, Bits(Word, 4, 0), Address);
  return true;
}

bool IRBuilder::LDRSW_lit(uint32_t Word) {
  Ref Address = PCValue(CurrentPC + SignExtend(Bits(Word, 23, 5), 19) * 4);
  LoadStoreSingle(true, OpSize::i32Bit, true, true, Bits(Word, 4, 0), Address);
  return true;
}

// ---------------------------------------------------------------------------
// PRFM
// ---------------------------------------------------------------------------
//
// Rt is not a register in a PRFM: it is the 5-bit prefetch operation, <4:3>
// the type (00 PLD load, 01 PLI instruction, 10 PST store), <2:1> the cache
// level (00 L1, 01 L2, 10 L3) and <0> the policy (0 KEEP, 1 STRM).
//
// `dcbt` and `dcbtst` are the POWER data-cache touch for load and for store.
// Neither can cause a data storage exception -- a touch of an unmapped, a
// protected or a guest-code page is dropped by the hardware -- so there is no
// faulting case to reason about and no mtrack interaction: the instruction
// reads and writes nothing the guest can observe. The level and the STRM
// policy are dropped, as DEF_OP(Prefetch) already documents (the dcbt TH
// stream encodings want a measured prefetch depth, which we do not have).
//
// Whether a prefetch written for a 64-byte-line Cortex-A76 helps or hurts a
// 128-byte-line POWER9 with a stronger hardware prefetcher is a measurement,
// not a deduction, so POWERARM_GUESTPREFETCH=0 restores the nop and the
// switch is part of the code-cache config id (CodeCache.cpp).
void IRBuilder::PrefetchHint(uint32_t Rt, Ref Address, Ref Offset, IR::MemOffsetType OffsetType, uint8_t OffsetScale) {
  if (!CTX->Config.GuestPrefetch()) {
    return;
  }
  const uint32_t Type = Bits(Rt, 4, 3);
  const uint32_t Level = Bits(Rt, 2, 1);
  // PLI asks for an INSTRUCTION-cache prefetch, which `dcbt` is not; `icbt` is
  // privileged on this host. Type 11 is unallocated at every architecture
  // revision, and level 11 is unallocated in the profile this emulator
  // presents (an A76, ARMv8.2; it only became the system-level cache in
  // ARMv8.7). All three stay a nop, which a hint is always allowed to be.
  if (Type == 0b01 || Type == 0b11 || Level == 0b11) {
    return;
  }
  if (!Offset) {
    Offset = Invalid();
  }
  _Prefetch(Type == 0b10, Bit(Rt, 0), Level + 1, Address, Offset, OffsetType, OffsetScale);
}

bool IRBuilder::PRFM_lit(uint32_t Word) {
  PrefetchHint(Bits(Word, 4, 0), PCValue(CurrentPC + SignExtend(Bits(Word, 23, 5), 19) * 4));
  return true;
}

bool IRBuilder::PRFM_imm(uint32_t Word) {
  // Two encodings share this handler: PRFM (immediate), bit 24 set, an
  // unsigned imm12 scaled by 8; and PRFM (unscaled offset), bit 24 clear, a
  // signed imm9.
  const int64_t Offset = Bit(Word, 24) ? static_cast<int64_t>(Bits(Word, 21, 10)) * 8 : FEXCore::A64::SignExtend(Bits(Word, 20, 12), 9);
  PrefetchHint(Bits(Word, 4, 0), LoadXSP(Bits(Word, 9, 5)), Offset ? _InlineConstant(Offset) : nullptr);
  return true;
}

// ---------------------------------------------------------------------------
// Immediate offsets
// ---------------------------------------------------------------------------

bool IRBuilder::STLURx_LDAPURx(uint32_t Word) {
  // LRCPC unscaled loads and stores: the STURx/LDURx fields with bit 24 set,
  // except that size 11 with opc 1x is unallocated rather than a prefetch.
  if (Bits(Word, 31, 30) == 3 && Bit(Word, 23)) {
    return false;
  }
  return LoadStoreImm9(Word & ~(1U << 24));
}

bool IRBuilder::LoadStoreImm9(uint32_t Word) {
  // STURx/LDURx (bits 11:10 = 00), post-index (01), unprivileged (10), pre-index (11).
  const uint32_t Size = Bits(Word, 31, 30);
  const auto Decode = DecodeSizeOpc(Size, Bits(Word, 23, 22));
  const uint32_t Mode = Bits(Word, 11, 10);
  const int64_t Offset = SignExtend(Bits(Word, 20, 12), 9);
  const uint32_t Rn = Bits(Word, 9, 5);
  const uint32_t Rt = Bits(Word, 4, 0);

  if (Decode.Op == MemOp::Unallocated) {
    return false;
  }
  if (Decode.Op == MemOp::Prefetch) {
    // PRFM (unscaled) is its own table entry; the indexed and unprivileged
    // forms of size=11 opc=10 are unallocated and must stay that way.
    if (Mode != 0b00) {
      return false;
    }
    PrefetchHint(Rt, LoadXSP(Rn), Offset ? _InlineConstant(Offset) : nullptr);
    return true;
  }

  const bool WriteBack = Mode == 0b01 || Mode == 0b11;
  const bool PostIndex = Mode == 0b01;
  const auto MemSize = IR::SizeToOpSize(1U << Size);

  Ref Base = LoadXSP(Rn);
  Ref Offsetted = (Offset && WriteBack) ? _Add(OpSize::i64Bit, Base, Constant(Offset)) : Base;
  Ref Address = PostIndex ? Base : Offsetted;

  if (Decode.Op == MemOp::Store) {
    // The store precedes the writeback so a faulting store leaves Rn intact.
    if (!WriteBack) {
      LoadStoreSingle(false, MemSize, false, false, Rt, Base, Offset ? _InlineConstant(Offset) : nullptr);
      return true;
    }
    _StoreMem(RegClass::GPR, MemSize, LoadX(Rt), Address, Invalid(), OpSize::i8Bit, MemOffsetType::SXTX, 1);
    if (WriteBack) {
      StoreXSP(Rn, Offsetted);
    }
    return true;
  }

  if (WriteBack) {
    // Load first so a faulting load leaves Rn intact, then write both back.
    Ref Value = _LoadMem(RegClass::GPR, MemSize, Address, Invalid(), OpSize::i8Bit, MemOffsetType::SXTX, 1);
    if (Decode.SignExtend && MemSize != OpSize::i64Bit) {
      Value = _Sbfe(OpSize::i64Bit, IR::OpSizeAsBits(MemSize), 0, Value);
    }
    StoreXSP(Rn, Offsetted);
    StoreReg(Rt, Decode.Is64Dest, Value);
    return true;
  }

  // No writeback: the offset rides on the load as a displacement instead of an
  // Add into a scratch register.
  LoadStoreSingle(true, MemSize, Decode.SignExtend, Decode.Is64Dest, Rt, Base, Offset ? _InlineConstant(Offset) : nullptr);
  return true;
}

bool IRBuilder::UsesGuestMemoryTable() const {
  return CTX->GuestMemoryTable != 0;
}

bool IRBuilder::ChecksGuestStores() const {
  static const bool Off = getenv("POWERARM_NOSTORECHECK") != nullptr;
  return CTX->GuestStoreTrapBits != 0 && !Off;
}

// ---------------------------------------------------------------------------
// Guest memory through the embedder's table (Context::SetGuestMemoryTable)
// ---------------------------------------------------------------------------
//
// Each table entry is "host page minus guest page" for one 4 KiB guest page, with bit 0 as the
// embedder's flag for "the page after this one is NOT next to it in host memory". The host
// address of a byte is its guest address plus the entry of its page with the flag cleared.
//
// A lookup is: index = bits [12, 12 + IndexBits) of the effective address (a bitfield of it,
// not a shift, so a wild guest address reads some entry of the table rather than memory beyond
// it), one host load, the flag cleared, and the add:
//
//     rldicl idx, EA, 52, 64-IndexBits ; sldi t, idx, 3 ; ldx entry, table, t
//     rldicr off, entry, 0, 62 ; add host, EA, off ; l../st.. value, 0(host)
//
// The access is given the host address in one register and no offset of its own. That is not
// the cheapest form (an X-form access could do the add) but it is what an embedder's fault
// handler can work with: when it lifts a trap on a page it moves the registers that hold an
// address in that page and restarts the one instruction, and when a marked access cannot be
// taken out of the translator it clears bit 62 of the register that holds the marked address.
//
// An access wider than a byte may run past the end of its page. One entry serves all of its
// bytes only if the next page is next to this one in host memory as well, so where the flag
// says it is not, the access has to fault: 2^62 is added to the offset, no mapping has that
// bit, and the embedder's fault handler sees an address with bit 62 set and carries the
// instruction out itself. That test is IROp GuestTableOffset (see DEF_OP(GuestTableOffset)):
// a compare of the address's offset in its page and a branch that is not taken, off the path
// from the entry to the host address. Nothing here splits an access and nothing touches CR0 or
// XER.
//
// Three things make most accesses cheaper than that:
//
//  * An access that cannot leave its page needs no test: a byte, and an SP-relative access that
//    lies inside one 16-byte unit. This ASSUMES SP is 16-byte aligned whenever it is the base
//    register of a load or store. That is the EL0 SP alignment check (SCTLR_EL1.SA0, which
//    Linux sets): with it on, a guest whose SP is not aligned at such an access takes an SP
//    alignment fault on hardware and never gets to depend on what happens next, and AAPCS64
//    lists the alignment as a constraint that holds at every such access for that reason. A
//    guest that does it anyway (`mov sp, x29` with an odd x29, then `ldp ..., [sp], #16`) gets
//    no test here, and if the access crosses a flagged page it silently uses one entry for
//    all of its bytes. The translator does not raise the alignment fault either, and neither
//    does qemu-user, which is how a differential run against it shows this case.
//    POWERARM_NOTABLESPALIGN=1 drops the assumption. The knowledge is kept per value, so it
//    also covers a later access through a register that holds SP plus a constant.
//
//  * One instruction that is one access made of several memory ops -- a pair, LD1/ST1 of
//    several registers -- looks the entry up once and tests once, for the whole span
//    (GuestAccessSpans). The fault, if there is one, is at the address of the first byte.
//
//  * Inside one IR block, a later access through the same base register, not written in
//    between, at or above the address an entry was looked up for and less than a page above
//    it, takes its host address from that one -- an addi -- instead of looking the entry up
//    again. If all its bytes are in the range an earlier access of the group already tested
//    (or that alignment vouches for) that is all it costs: execution only reaches it if the
//    access that made the test did not fault, and a fault leaves the block for good -- the
//    embedder resumes at the next instruction, which is compiled as a block of its own.
//    Otherwise it makes the same test with its own extent, measured from the address the
//    entry belongs to (IROp GuestTableReuse): in the entry's page it is fine, in the next page
//    it is fine exactly when the flag is clear, and with the flag set it faults with bit 62
//    set at ITS OWN guest address plus the entry. Below the entry's address there is no way to
//    tell, so that is a new lookup, which then becomes the group's entry.
//
//    That last fault is new in two ways, and the tested reuse is restricted for each:
//
//    It is not at "host address of the first byte" when the access lies wholly in the next
//    page, which is the one case where an embedder cannot recognise the address. So it is only
//    made when the address is a register value this instruction loaded (plus a constant): then
//    the instruction cannot have written its base register yet, and the embedder, re-deriving
//    the address from the registers, is right. A pre-indexed access, whose address is the
//    writeback value and may already be in the base register when the fault is taken, always
//    does its own lookup, as before.
//
//    And it can be taken by an access that could never fault this way before: one byte, or an
//    aligned access, in the next page. An embedder carries out plain loads and stores by hand;
//    it has had no reason to learn the atomics, the exclusives or DC ZVA, which only used to
//    get here by straddling a page. So only LoadMem and StoreMem make a tested reuse
//    (GuestAccessKind).
//
// Tables may change under a running thread. Reusing an entry a few instructions later is the
// window between lookup and access that was always there, a little wider; an entry never
// crosses an IR block edge (so never a loop back-edge or a place that can be entered from
// elsewhere), a call out (SVC), or GUEST_TABLE_ENTRY_WINDOW. When the embedder lifts a trap
// and moves the faulting access's register, the group's address is moved with it if it is in
// the same page, and otherwise the next access of the group faults and is moved in its turn.
//
// POWERARM_NOTABLEENTRYREUSE=1 turns the tested reuse off (accesses already covered by a test,
// such as the second half of a pair, still share the lookup), for bisecting.
void IRBuilder::ForgetGuestTableState() {
  GuestRegSyms = {};
  GuestRefSyms = {};
  GuestTableEntries = {};
  GuestSPOrigin = 0;
  GuestAccessSpan = 0;
}

void IRBuilder::NoteGuestRegLoad(uint32_t Index, Ref Value) {
  SyncGuestTableState();
  auto& Sym = GuestRegSyms[Index];
  if (Sym.Origin == 0) {
    Sym = {++GuestNextOrigin, 0};
  }
  GuestRefSyms[GuestRefSymNext++ % GuestRefSyms.size()] = {Value, Sym, static_cast<uint8_t>(Index)};
}

void IRBuilder::NoteGuestRegStore(uint32_t Index, Ref Value) {
  SyncGuestTableState();
  GuestAddrSym Known {};
  // Only a full 64-bit copy of, or constant step from, a register value keeps its origin; a
  // W write arrives here as a zero-extension of something and is a new value.
  if (GuestSymOf(Value, &Known)) {
    GuestRegSyms[Index] = Known.Sym;
  } else {
    GuestRegSyms[Index] = {++GuestNextOrigin, 0};
  }
}

// Whether Node is a guest register value loaded in this block, or one of those plus or minus
// a constant, and what is known about it. The newest record of a node wins: the same IR value
// can be handed out for two registers (a context-backed register caches the value last stored
// to it), and it is the register THIS instruction asked for that matters.
bool IRBuilder::GuestSymOf(Ref Node, GuestAddrSym* Out) {
  const auto Find = [this](Ref Wanted) -> const GuestRefSym* {
    for (size_t i = 0; i < GuestRefSyms.size(); ++i) {
      const auto& Candidate = GuestRefSyms[(GuestRefSymNext - 1 - i) % GuestRefSyms.size()];
      if (Candidate.Node == Wanted && Candidate.Sym.Origin != 0) {
        return &Candidate;
      }
    }
    return nullptr;
  };

  if (const auto* Found = Find(Node)) {
    *Out = {Found->Sym, Found->Sym.Offset, Found->Reg, true};
    return true;
  }

  auto* Header = Node->Op(DualListData.DataBegin());
  if ((Header->Op != IR::OP_ADD && Header->Op != IR::OP_SUB) || Header->Size != OpSize::i64Bit) {
    return false;
  }
  auto* Constant = GetOpHeader(Header->Args[1]);
  int64_t Step {};
  if (Constant->Op == IR::OP_CONSTANT) {
    Step = static_cast<int64_t>(Constant->C<IR::IROp_Constant>()->Constant);
  } else if (Constant->Op == IR::OP_INLINECONSTANT) {
    Step = static_cast<int64_t>(Constant->C<IR::IROp_InlineConstant>()->Constant);
  } else {
    return false;
  }
  const auto* Found = Find(UnwrapNode(Header->Args[0]));
  if (!Found) {
    return false;
  }
  if (Header->Op == IR::OP_SUB) {
    Step = -Step;
  }
  *Out = {{Found->Sym.Origin, Found->Sym.Offset + Step}, Found->Sym.Offset, Found->Reg, false};
  return true;
}

Ref IRBuilder::GuestMemoryAddress(Ref Addr, Ref Offset, MemOffsetType OffsetType, uint8_t OffsetScale, uint32_t AccessBytes, bool ForStore,
                                  GuestAccessKind Kind, int64_t* SamePageDisplacement) {
  static const bool NoReuse = getenv("POWERARM_NOTABLEENTRYREUSE") != nullptr;
  static const bool NoSPAlign = getenv("POWERARM_NOTABLESPALIGN") != nullptr;
  const auto InlineValue = [this](Ref Node, int64_t* Value) {
    auto* Header = Node->Op(DualListData.DataBegin());
    if (Header->Op != IR::OP_INLINECONSTANT) {
      return false;
    }
    *Value = static_cast<int64_t>(Header->C<IR::IROp_InlineConstant>()->Constant);
    return true;
  };

  SyncGuestTableState();
  // The bytes this access has to answer for: its own, or the whole instruction's.
  const uint32_t Span = std::max(AccessBytes, std::exchange(GuestAccessSpan, 0U));

  // The effective address has to be formed here rather than left to the op's addressing mode,
  // because it is the address AFTER the offset that picks the table entry.
  int64_t Imm {};
  const bool ConstantAddr = InlineValue(Addr, &Imm);
  Ref EA = ConstantAddr ? Constant(Imm) : Addr;
  int64_t Disp = 0;
  bool Indexed = false;
  if (Offset && Offset != Invalid()) {
    if (InlineValue(Offset, &Imm)) {
      Disp = Imm * OffsetScale;
    } else {
      Ref Extended = Offset;
      if (OffsetType == MemOffsetType::UXTW) {
        Extended = _Bfe(OpSize::i64Bit, 32, 0, Offset);
      } else if (OffsetType == MemOffsetType::SXTW) {
        Extended = _Sbfe(OpSize::i64Bit, 32, 0, Offset);
      }
      if (OffsetScale != 1) {
        Extended = _Lshl(OpSize::i64Bit, Extended, Constant(std::countr_zero(static_cast<uint32_t>(OffsetScale))));
      }
      EA = _Add(OpSize::i64Bit, EA, Extended);
      Indexed = true;
    }
  }

  // What is known about the address without looking at it.
  GuestAddrSym Known {};
  bool HaveSym = false;
  if (!ConstantAddr && !Indexed && Kind != GuestAccessKind::Hint) {
    HaveSym = GuestSymOf(Addr, &Known);
    if (!HaveSym) {
      // Not a register value: the memory ops of one instruction can still share through it.
      Known = {{++GuestNextOrigin, 0}, 0, 0xFF, false};
      GuestRefSyms[GuestRefSymNext++ % GuestRefSyms.size()] = {Addr, Known.Sym, 0xFF};
      HaveSym = true;
    }
  }
  const int64_t At = Known.Sym.Offset + Disp;
  // How many bytes from the first one are known to be in its page.
  uint32_t InPage = 1;
  if (HaveSym) {
    if (Known.Reg == FEXCore::Core::CPUState::SP_INDEX && !NoSPAlign) {
      GuestSPOrigin = Known.Sym.Origin;
      GuestSPAlignedAt = Known.BaseOffset;
    }
    if (GuestSPOrigin != 0 && Known.Sym.Origin == GuestSPOrigin) {
      InPage = 16 - static_cast<uint32_t>((At - GuestSPAlignedAt) & 15);
    }
  }

  GuestAccessOnStack = HaveSym && GuestSPOrigin != 0 && Known.Sym.Origin == GuestSPOrigin;

  const bool StoreTable = ForStore && CTX->GuestMemoryStoreTable != 0;
  const uint64_t Table = StoreTable ? CTX->GuestMemoryStoreTable : CTX->GuestMemoryTable;
  GuestTableEntry* Cached = nullptr;
  if (HaveSym) {
    for (auto& Candidate : GuestTableEntries) {
      if (Candidate.Host && Candidate.Origin == Known.Sym.Origin && Candidate.StoreTable == StoreTable) {
        Cached = &Candidate;
      }
    }
  }
  if (Cached && CurrentPC - Cached->PC <= GUEST_TABLE_ENTRY_WINDOW && At >= Cached->At && At - Cached->At + Span <= 4096) {
    const uint32_t Extent = static_cast<uint32_t>(At - Cached->At) + Span - 1;
    // Where the entry's address is, counted from the register value this access is formed from.
    const int64_t Bias = Cached->At - Known.Sym.Offset;
    const bool Covered = Extent <= Cached->MaxExtent;
    const bool CanTest = Kind == GuestAccessKind::LoadStore && Known.Direct && !NoReuse && Bias >= -32768 && Bias + Extent <= 4095;
    if (Covered || CanTest) {
      if (!Covered) {
        // The result replaces the group's address: whoever gets past this access got it unchanged.
        Cached->Host = _GuestTableReuse(Cached->Host, Addr, static_cast<int32_t>(Bias), static_cast<uint16_t>(Extent), Table,
                                        CTX->GuestMemoryTableIndexBits);
        Cached->MaxExtent = Extent;
      }
      if (Span <= InPage) {
        // The rest of the bytes known to share the last byte's page are as good as it is.
        Cached->MaxExtent = std::max(Cached->MaxExtent, static_cast<uint32_t>(At - Cached->At) + InPage - 1);
      }
      Cached->PC = CurrentPC;
      if (At == Cached->HostAt) {
        return Cached->Host;
      }
      const bool Frame = GuestSPOrigin != 0 && Known.Sym.Origin == GuestSPOrigin;
      // Aligned stack: the group's address and every byte of this access in one 16-byte unit,
      // so in one page, and the access can take the distance as its displacement.
      const auto Unit = [this](int64_t Where) { return (Where - GuestSPAlignedAt) >> 4; };
      if (Frame && SamePageDisplacement && Unit(At) == Unit(Cached->HostAt) && Unit(At + Span - 1) == Unit(Cached->HostAt)) {
        *SamePageDisplacement = At - Cached->HostAt;
        return Cached->Host;
      }
      Ref Host = _Add(OpSize::i64Bit, Cached->Host, Constant(At - Cached->HostAt));
      if (Frame) {
        // The address moves along with the frame, so that the other half of a pair and the
        // load that undoes a store find it in their unit. Elsewhere every access of the group
        // is an addi off the same register, and none waits for another.
        Cached->Host = Host;
        Cached->HostAt = At;
      }
      return Host;
    }
  }

  if (Disp) {
    EA = _Add(OpSize::i64Bit, EA, Constant(Disp));
  }
  Ref Index = _Bfe(OpSize::i64Bit, CTX->GuestMemoryTableIndexBits, 12, EA);
  // A host load: IREmitter's op, not the shadow, or the table would be looked up in itself.
  Ref Entry = IREmitter::_LoadMem(RegClass::GPR, OpSize::i64Bit, Constant(static_cast<int64_t>(Table)), Index, OpSize::i8Bit,
                                  MemOffsetType::SXTX, 8);
  Ref HostOffset = Span > InPage ? _GuestTableOffset(Entry, EA, static_cast<uint16_t>(Span - 1)).Node :
                                   _And(OpSize::i64Bit, Entry, Constant(~uint64_t {1})).Node;
  Ref Host = _Add(OpSize::i64Bit, EA, HostOffset);
  if (HaveSym) {
    if (!Cached) {
      Cached = &GuestTableEntries[GuestTableEntryNext++ % GuestTableEntries.size()];
    }
    *Cached = {Known.Sym.Origin, StoreTable, At, Host, At, std::max(Span, InPage) - 1, CurrentPC};
  }
  return Host;
}

bool IRBuilder::LDRA(uint32_t Word) {
  // LDRAA/LDRAB Xt, [Xn|SP, #simm10 * 8]{!}: a 64-bit load whose base would be
  // authenticated with a data key first. With no key enabled the base is used
  // as it is (see PointerAuthNop). The offset is S:imm9, scaled by 8; bit 11
  // (W) selects pre-index writeback.
  const int64_t Offset = SignExtend((Bits(Word, 22, 22) << 9) | Bits(Word, 20, 12), 10) * 8;
  const bool WriteBack = Bits(Word, 11, 11) != 0;
  const uint32_t Rn = Bits(Word, 9, 5);
  const uint32_t Rt = Bits(Word, 4, 0);

  Ref Base = LoadXSP(Rn);
  Ref Address = Offset ? _Add(OpSize::i64Bit, Base, Constant(Offset)) : Base;
  // Load first so a faulting load leaves Rn intact, then write both back.
  Ref Value = _LoadMem(RegClass::GPR, OpSize::i64Bit, Address, Invalid(), OpSize::i8Bit, MemOffsetType::SXTX, 1);
  if (WriteBack) {
    StoreXSP(Rn, Address);
  }
  StoreReg(Rt, true, Value);
  return true;
}

bool IRBuilder::STRx_LDRx_imm_2(uint32_t Word) {
  // Unsigned scaled 12-bit offset, no writeback.
  const uint32_t Size = Bits(Word, 31, 30);
  const auto Decode = DecodeSizeOpc(Size, Bits(Word, 23, 22));
  if (Decode.Op == MemOp::Unallocated) {
    return false;
  }
  if (Decode.Op == MemOp::Prefetch) {
    // PRFM (immediate) has its own table entry; this is the same encoding
    // reached through the generic one, so it lowers the same way.
    const uint64_t PrefetchOffset = static_cast<uint64_t>(Bits(Word, 21, 10)) << Size;
    PrefetchHint(Bits(Word, 4, 0), LoadXSP(Bits(Word, 9, 5)), PrefetchOffset ? _InlineConstant(PrefetchOffset) : nullptr);
    return true;
  }

  const uint64_t Offset = Bits(Word, 21, 10) << Size;
  Ref Base = LoadXSP(Bits(Word, 9, 5));
  LoadStoreSingle(Decode.Op == MemOp::Load, IR::SizeToOpSize(1U << Size), Decode.SignExtend, Decode.Is64Dest, Bits(Word, 4, 0), Base,
                  Offset ? _InlineConstant(Offset) : nullptr);
  return true;
}

// ---------------------------------------------------------------------------
// Register offset
// ---------------------------------------------------------------------------

bool IRBuilder::LoadStoreRegOffset(uint32_t Word) {
  const uint32_t Size = Bits(Word, 31, 30);
  const auto Decode = DecodeSizeOpc(Size, Bits(Word, 23, 22));
  const uint32_t Option = Bits(Word, 15, 13);
  const bool Scaled = Bit(Word, 12);

  if ((Option & 0b010) == 0 || Decode.Op == MemOp::Unallocated) {
    return false;
  }
  if (Decode.Op == MemOp::Prefetch) {
    // PRFM (register) -- `prfm pldl1keep, [x0, x1, lsl #3]` -- has no table
    // entry of its own: size=11 opc=10 is opc<0>=0, so it decodes as STRx_reg
    // and lands here. The extend and the scale ride on the prefetch the same
    // way they ride on a load.
    const uint32_t PrefetchRm = Bits(Word, 20, 16);
    Ref PrefetchBase = LoadXSP(Bits(Word, 9, 5));
    if (PrefetchRm == 31) {
      PrefetchHint(Bits(Word, 4, 0), PrefetchBase);
    } else {
      PrefetchHint(Bits(Word, 4, 0), PrefetchBase, LoadX(PrefetchRm), ExtendOffsetType(Option), Scaled ? static_cast<uint8_t>(1U << Size) : 1);
    }
    return true;
  }

  // The extend, the scale and the add all belong to the memory instruction:
  // POWER's X-form takes base + index directly, and MakeAddrForm folds the
  // UXTW/SXTW extend and the scale into one instruction (rldic, or extswsli on
  // ISA 3.0). Handing the backend a pre-computed address instead cost an
  // explicit add and wasted the X-form's index operand on r0.
  const uint32_t Rm = Bits(Word, 20, 16);
  Ref Base = LoadXSP(Bits(Word, 9, 5));
  const auto MemSize = IR::SizeToOpSize(1U << Size);
  const bool IsLoad = Decode.Op == MemOp::Load;
  if (Rm == 31) {
    // Every extend of XZR is zero, so this is the bare base address.
    LoadStoreSingle(IsLoad, MemSize, Decode.SignExtend, Decode.Is64Dest, Bits(Word, 4, 0), Base);
    return true;
  }
  LoadStoreSingle(IsLoad, MemSize, Decode.SignExtend, Decode.Is64Dest, Bits(Word, 4, 0), Base, LoadX(Rm),
                  ExtendOffsetType(Option), Scaled ? static_cast<uint8_t>(1U << Size) : 1);
  return true;
}

// ---------------------------------------------------------------------------
// Pairs
// ---------------------------------------------------------------------------

bool IRBuilder::STNP_LDNP_gen(uint32_t Word) {
  // Index bits 00: the signed-offset pair without writeback (see STNP_LDNP_fpsimd).
  return STP_LDP_gen(Word | (1U << 24));
}

bool IRBuilder::STP_LDP_gen(uint32_t Word) {
  const uint32_t Opc = Bits(Word, 31, 30);
  const bool PreOrOffset = Bit(Word, 24);
  const bool WriteBack = Bit(Word, 23);
  const bool IsLoad = Bit(Word, 22);
  const uint32_t Rt2 = Bits(Word, 14, 10);
  const uint32_t Rn = Bits(Word, 9, 5);
  const uint32_t Rt = Bits(Word, 4, 0);

  // opc=00: 32-bit, opc=01: LDPSW (load only), opc=10: 64-bit, opc=11: unallocated.
  if (Opc == 0b11 || (Opc == 0b01 && !IsLoad) || (!PreOrOffset && !WriteBack)) {
    return false;
  }

  const bool Is64 = Opc == 0b10;
  const bool SignExtend = Opc == 0b01;
  const auto MemSize = Is64 ? OpSize::i64Bit : OpSize::i32Bit;
  const int64_t ElementSize = Is64 ? 8 : 4;
  const int64_t Offset = FEXCore::A64::SignExtend(Bits(Word, 21, 15), 7) * ElementSize;
  const bool PostIndex = !PreOrOffset;

  // Both elements are addressed as a base plus a displacement on the memory op:
  // Rn for the offset and post-index forms, the written-back Rn+offset for
  // pre-index.
  Ref Base = LoadXSP(Rn);
  Ref Offsetted = WriteBack ? _Add(OpSize::i64Bit, Base, Constant(Offset)) : Base;
  const bool PreIndex = WriteBack && !PostIndex;
  Ref Address = PreIndex ? Offsetted : Base;
  const int64_t Disp1 = (WriteBack || Offset == 0) ? 0 : Offset;
  const int64_t Disp2 = Disp1 + ElementSize;
  Ref Offset1 = Disp1 ? _InlineConstant(Disp1) : Invalid();
  Ref Offset2 = _InlineConstant(Disp2);

  // With a guest memory table the pair is one access of two elements: one lookup, one test.
  GuestAccessSpans(2 * ElementSize);
  if (!IsLoad) {
    Ref Value1 = LoadX(Rt);
    Ref Value2 = LoadX(Rt2);
    _StoreMem(RegClass::GPR, MemSize, Value1, Address, Offset1, OpSize::i8Bit, MemOffsetType::SXTX, 1);
    _StoreMem(RegClass::GPR, MemSize, Value2, Address, Offset2, OpSize::i8Bit, MemOffsetType::SXTX, 1);
    if (WriteBack) {
      StoreXSP(Rn, Offsetted);
    }
    return true;
  }

  Ref Value1 = _LoadMem(RegClass::GPR, MemSize, Address, Offset1, OpSize::i8Bit, MemOffsetType::SXTX, 1);
  Ref Value2 = _LoadMem(RegClass::GPR, MemSize, Address, Offset2, OpSize::i8Bit, MemOffsetType::SXTX, 1);
  if (SignExtend) {
    Value1 = _Sbfe(OpSize::i64Bit, 32, 0, Value1);
    Value2 = _Sbfe(OpSize::i64Bit, 32, 0, Value2);
  }
  if (WriteBack) {
    StoreXSP(Rn, Offsetted);
  }
  const bool Is64Dest = Is64 || SignExtend;
  StoreReg(Rt, Is64Dest, Value1);
  StoreReg(Rt2, Is64Dest, Value2);
  return true;
}

// ---------------------------------------------------------------------------
// A memory access fused with the byte reverse next to it
// ---------------------------------------------------------------------------
//
// POWER has load-and-byte-reverse and store-and-byte-reverse at halfword,
// word and doubleword (lhbrx/lwbrx/ldbrx, sthbrx/stwbrx/stdbrx, all X-form).
// AArch64 has no byte-swapping memory form at all, so every big-endian field
// a guest reads or writes is an access plus a REV -- which is why the pair is
// adjacent in the WebRTC, ffmpeg, PNG and ICU parsers, in V8's and JSC's
// serialisers, and in every NSS/resolv wire format in libc.
//
// Unfused, the REV alone is 5 host instructions for `rev16` (the SWAR mask
// chain in REV16_int), 3 for a 32-bit `rev`, and for a 64-bit `rev` an
// `addi; stdbrx; ld` through the red zone -- a store-to-load forward on the
// dependent chain. Fused, the whole pair is the one memory instruction (plus
// an addi when a displacement has to be folded in, since the byte-reversed
// forms are X-form only: base + index, no displacement).
//
// WHAT THE TWO DIRECTIONS ELIDE, AND WHAT THEY DO NOT.
//
// Load then REV elides the load's write of the UNREVERSED value, which the
// match proves dead: the REV both reads and writes the very register the load
// wrote, and the two are adjacent in one decoded block. The fused instruction
// faults where the load faults, at the same PC, with Rt unchanged, so a
// resumed synchronous fault sees exactly the unfused state. An asynchronous
// signal taken between the two in unfused code would see Rt unreversed and
// the fused code cannot produce that state -- the same acceptance the
// RBIT+CLZ, vector-scan and exclusive-loop fusions already made.
//
// REV then store elides NOTHING: a guest register is architectural state and
// nothing here proves the reversed value dead, so the REV still runs. What
// the fusion removes is the store's DEPENDENCE on it -- st{h,w,d}brx takes
// the unreversed register, so the store issues without waiting for the byte
// swap (at 64 bits, without waiting for a store-forward stall). The byte
// order in memory is identical, because that is what the instruction is for.
// A byte-reversed store that faults on an mtrack-protected code page is not a
// form SyscallsSMCTracking's DecodePPCStore emulates; it takes the legacy
// invalidate-unprotect-retry path, which is correct and already what every
// vector and store-conditional form there does.
namespace {
  // One side of the pair, decoded from the guest word. Only the plain
  // base+displacement and base+index(64-bit, unscaled) shapes are here:
  // LoadMemRev/StoreMemRev take an address register and nothing else, so an
  // address needing a UXTW/SXTW extend or a scaled index would cost more IR
  // than the REV it saves. The acquire/release forms (LDAPUR/STLUR, LDAR,
  // LDXR) are excluded by name -- their ordering is not this fusion's
  // business.
  struct RevAccess {
    bool Valid {false};
    bool IsLoad {false};
    uint32_t Size {0}; // log2 of the access width: 1, 2 or 3
    uint32_t Rt {0};
    uint32_t Rn {0};
    int64_t Disp {0};
    bool WriteBack {false};
    bool PostIndex {false};
    uint32_t Rm {31}; // 31: no index register (every extend of XZR is zero)
  };

  RevAccess DecodeRevAccess(const Decoder::DecodedInst& Inst) {
    RevAccess A {};
    if (!Inst.Matcher) {
      return A;
    }
    const uint32_t Word = Inst.Word;
    // Every GPR load/store form below is op0=xx1110xx with bit 26 clear
    // ("zz111000..." and "zz111001..."). Checking that first keeps this out
    // of the string comparisons for all but a few percent of instructions:
    // the matcher runs once per decoded instruction at compile time.
    if (Bits(Word, 29, 27) != 0b111 || Bit(Word, 26)) {
      return A;
    }
    const uint32_t Size = Bits(Word, 31, 30);
    const auto Decode = DecodeSizeOpc(Size, Bits(Word, 23, 22));
    // Byte accesses have no byte order, and a sign-extending load does not
    // compose with a byte reverse into one instruction.
    if (Size == 0 || Decode.SignExtend || (Decode.Op != MemOp::Load && Decode.Op != MemOp::Store)) {
      return A;
    }
    A.IsLoad = Decode.Op == MemOp::Load;
    A.Size = Size;
    A.Rt = Bits(Word, 4, 0);
    A.Rn = Bits(Word, 9, 5);

    const char* Name = Inst.Matcher->Name;
    if (strcmp(Name, "STRx_LDRx_imm_2") == 0) {
      A.Disp = static_cast<int64_t>(Bits(Word, 21, 10)) << Size;
      A.Valid = true;
    } else if (strcmp(Name, "STURx_LDURx") == 0) {
      A.Disp = FEXCore::A64::SignExtend(Bits(Word, 20, 12), 9);
      A.Valid = true;
    } else if (strcmp(Name, "STRx_LDRx_imm_1") == 0) {
      // The indexed forms: bits 11:10 are 01 (post) or 11 (pre).
      A.Disp = FEXCore::A64::SignExtend(Bits(Word, 20, 12), 9);
      A.WriteBack = true;
      A.PostIndex = Bits(Word, 11, 10) == 0b01;
      A.Valid = true;
    } else if (strcmp(Name, "LDRx_reg") == 0 || strcmp(Name, "STRx_reg") == 0) {
      // option=011 is LSL/UXTX: the index is the whole 64-bit register. Only
      // the unscaled form, so the address is one add.
      if (Bits(Word, 15, 13) == 0b011 && !Bit(Word, 12)) {
        A.Rm = Bits(Word, 20, 16);
        A.Valid = true;
      }
    }
    return A;
  }

  // Is this instruction the byte reverse that composes with a Size-byte
  // access into a single byte-reversed access?
  bool RevOfWidth(const Decoder::DecodedInst& Rev, uint32_t Size) {
    if (!Rev.Matcher) {
      return false;
    }
    const char* Name = Rev.Matcher->Name;
    if (strcmp(Name, "REV16_int") == 0) {
      // `rev16` swaps the bytes of every halfword, so over a 16-bit field it
      // is exactly bswap16 -- at both operand widths, because the bytes above
      // halfword 0 are zero in a zero-extended halfword load and are not
      // stored by a 16-bit store.
      return Size == 1;
    }
    if (strcmp(Name, "REV") == 0) {
      // sf must equal opc<0> or this is not REV at all (REV() refuses it);
      // then a 32-bit REV composes with a word and a 64-bit REV with a
      // doubleword. A 64-bit REV over a zero-extended word is a different
      // function (the swapped word lands in the upper half), and so is a
      // 32-bit REV over a zero-extended halfword.
      const bool Is64 = Bit(Rev.Word, 31);
      if (Is64 != Bit(Rev.Word, 10)) {
        return false;
      }
      return Size == (Is64 ? 3U : 2U);
    }
    return false;
  }
} // namespace

size_t IRBuilder::TryFuseMemRev(const Decoder::DecodedBlocks& Block, size_t Index) {
  if (Index + 2 > Block.NumInstructions) {
    return 0;
  }
  const auto& First = Block.DecodedInstructions[Index];
  const auto& Second = Block.DecodedInstructions[Index + 1];

  // --- load then REV -------------------------------------------------------
  const RevAccess Load = DecodeRevAccess(First);
  if (Load.Valid && Load.IsLoad && Load.Rt != 31 && RevOfWidth(Second, Load.Size) && Bits(Second.Word, 9, 5) == Load.Rt &&
      Bits(Second.Word, 4, 0) == Load.Rt) {
    // Rt is both operands of the REV, which is what makes the load's own
    // write dead. Rt == 31 is the discarding form and not worth a case.
    const auto MemSize = IR::SizeToOpSize(1U << Load.Size);
    // LoadGPRSlot's value cache is keyed on CurrentPC, which the caller has
    // not advanced yet (TranslateInstruction is not running).
    CurrentPC = First.PC;
    Ref Base = LoadXSP(Load.Rn);
    Ref Address = Base;
    Ref Offsetted = Base;
    if (Load.WriteBack) {
      Offsetted = Load.Disp ? _Add(OpSize::i64Bit, Base, Constant(Load.Disp)) : Base;
      Address = Load.PostIndex ? Base : Offsetted;
    } else if (Load.Rm != 31) {
      Address = _Add(OpSize::i64Bit, Base, LoadX(Load.Rm));
    } else if (Load.Disp) {
      Address = _Add(OpSize::i64Bit, Base, Constant(Load.Disp));
    }
    // TSO=0: a plain AArch64 LDR carries no ordering, exactly as the
    // unfused _LoadMem here does not.
    Ref Value = _LoadMemRev(MemSize, Address, 0);
    if (Load.WriteBack) {
      // The memory access precedes the writeback, so a faulting load leaves
      // Rn as it was; and with Rt == Rn the load's value wins, which is the
      // order LoadStoreImm9 uses.
      StoreXSP(Load.Rn, Offsetted);
    }
    // l{h,w,d}brx zero-extend to 64 bits, which is exactly what a write of
    // the W register means, so the value is stored as it is rather than run
    // through StoreW's extra 32-bit mask.
    StoreX(Load.Rt, Value);
    // Core.cpp emitted the marker for the load; the REV needs its own so a
    // signal resuming at either PC still finds an instruction boundary.
    _GuestOpcode(Second.PC - Entry);
    return 2;
  }

  // --- REV then store ------------------------------------------------------
  const RevAccess Store = DecodeRevAccess(Second);
  if (Store.Valid && !Store.IsLoad && Store.Rt != 31 && RevOfWidth(First, Store.Size) && Bits(First.Word, 4, 0) == Store.Rt) {
    CurrentPC = First.PC;
    // The REV's SOURCE, read before the REV writes anything: `rev x0,x0` is
    // the common shape, and it is the unreversed value the store needs.
    Ref Src = LoadX(Bits(First.Word, 9, 5));
    // The byte reverse itself runs exactly as its own handler emits it.
    const bool RevHandled = strcmp(First.Matcher->Name, "REV16_int") == 0 ? REV16_int(First.Word) : REV(First.Word);
    if (!RevHandled) {
      // Unreachable: RevOfWidth already accepted the encoding. Bail rather
      // than leave a half-translated pair behind.
      return 0;
    }
    // From here the guest PC is the store's, so a faulting store reports it
    // -- with Rd already reversed, which is the architectural state at that
    // point.
    _GuestOpcode(Second.PC - Entry);
    CurrentPC = Second.PC;
    const auto MemSize = IR::SizeToOpSize(1U << Store.Size);
    // The base is read AFTER the REV: in `rev x0,x1 ; str x0,[x0]` the
    // address is the REVERSED x0, which is what the guest does.
    Ref Base = LoadXSP(Store.Rn);
    Ref Address = Base;
    Ref Offsetted = Base;
    if (Store.WriteBack) {
      Offsetted = Store.Disp ? _Add(OpSize::i64Bit, Base, Constant(Store.Disp)) : Base;
      Address = Store.PostIndex ? Base : Offsetted;
    } else if (Store.Rm != 31) {
      Address = _Add(OpSize::i64Bit, Base, LoadX(Store.Rm));
    } else if (Store.Disp) {
      Address = _Add(OpSize::i64Bit, Base, Constant(Store.Disp));
    }
    _StoreMemRev(MemSize, Address, Src, 0);
    if (Store.WriteBack) {
      StoreXSP(Store.Rn, Offsetted);
    }
    return 2;
  }

  return 0;
}

} // namespace FEXCore::A64
