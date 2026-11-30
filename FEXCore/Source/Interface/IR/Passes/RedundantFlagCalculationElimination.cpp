// SPDX-License-Identifier: MIT
/*
$info$
tags: ir|opts
$end_info$
*/

#include "Interface/IR/IR.h"
#include "Interface/IR/IREmitter.h"
#include "Interface/IR/PassManager.h"
#include "Interface/IR/Passes.h"
#include "Interface/IR/Passes/CompareBranchFusion.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/IR/IR.h>
#include <FEXCore/Utils/CompilerDefs.h>
#include <FEXCore/Utils/MathUtils.h>
#include <FEXCore/Utils/Profiler.h>
#include <FEXCore/fextl/deque.h>
#include <FEXCore/fextl/vector.h>

#include <algorithm>
#include <cstdlib>

// Flag bit flags
#define FLAG_V (1U << 0)
#define FLAG_C (1U << 1)
#define FLAG_Z (1U << 2)
#define FLAG_N (1U << 3)

#define FLAG_ZCV (FLAG_Z | FLAG_C | FLAG_V)
#define FLAG_NZCV (FLAG_N | FLAG_ZCV)
#define FLAG_ALL FLAG_NZCV

namespace FEXCore::IR {

struct FlagInfoUnpacked {
  // Set of flags read by the instruction.
  unsigned Read;

  // Set of flags written by the instruction. Happens AFTER the reads.
  unsigned Write;

  // If true, the instruction can be be eliminated if its flag writes can all be
  // eliminated.
  bool CanEliminate;

  // If set, the opcode can be replaced with Replacement if its flag writes can
  // all be eliminated, or ReplacementNoWrite if its register write can be
  // eliminated.
  IROps Replacement;
  IROps ReplacementNoWrite;

  // Needs speical handling
  bool Special;
};

struct FlagInfo {
  uint64_t Raw;

  static constexpr struct FlagInfo Pack(struct FlagInfoUnpacked F) {
    uint64_t R = F.Read | (F.Write << 8) | (F.CanEliminate << 16) | (((uint64_t)F.Replacement) << 32) |
                 ((uint64_t)F.ReplacementNoWrite << 48) | (F.Special ? (1ull << 63) : 0);
    return {.Raw = R};
  }

  bool Trivial() const {
    return Raw == 0;
  }

  unsigned Read() const {
    return Bits(0, 8);
  }

  unsigned Write() const {
    return Bits(8, 8);
  }

  bool CanEliminate() const {
    return Bits(16, 1);
  }

  bool Special() const {
    return Bits(63, 1);
  }

  IROps Replacement() const {
    return (IROps)Bits(32, 16);
  }

  IROps ReplacementNoWrite() const {
    return (IROps)Bits(48, 16);
  }

private:
  unsigned Bits(unsigned Start, unsigned Count) const {
    return (Raw >> Start) & ((1u << Count) - 1);
  }
};

struct BlockInfo {
  fextl::vector<uint32_t> Predecessors;
  Ref Node;
  uint8_t Flags;
  // The NZCV bits that, on some path from the entry block to this block's
  // first op, nothing has written yet -- the state of EntryNZCVLiveIn's
  // forward reach (see the end of Run). Lives here rather than in a
  // function-local vector so the walk allocates nothing per compile, for the
  // reason BlockMap itself is persistent.
  uint8_t EntryUndefined;
  bool InWorklist;
};

struct ControlFlowGraph {
  // Persistent across Run() invocations (the graph lives in the pass object,
  // which is per-thread). BlockMap is only ever grown, and each entry's
  // Predecessors vector is clear()ed rather than destroyed, so the whole
  // structure stops allocating after the first few compiles. Previously this
  // was a function-local built from scratch every compile: one malloc for
  // BlockMap plus one malloc+free per block for its Predecessors::reserve(2),
  // which for the typical few-block compile unit was the single largest
  // source of allocator traffic in the compile pipeline.
  fextl::vector<BlockInfo> BlockMap;
  IRListView* IR {};

  void Init(fextl::deque<uint32_t>& Worklist, uint32_t BlockCount) {
    if (BlockMap.size() < BlockCount) {
      BlockMap.resize(BlockCount);
    }

    for (unsigned ID = 0; ID < BlockCount; ++ID) {
      // Reset to conservative flags and already in the worklist. clear()
      // keeps the Predecessors allocation from the previous compile.
      auto& Info = BlockMap[ID];
      Info.Predecessors.clear();
      Info.Node = nullptr;
      Info.Flags = FLAG_ALL;
      Info.EntryUndefined = 0;
      Info.InWorklist = true;

      Worklist.push_back(ID);
    }
  }

  BlockInfo* Get(uint32_t Block) {
    return &BlockMap[Block];
  }

  BlockInfo* Get(IROp_CodeBlock* Block) {
    return &BlockMap[Block->ID];
  }

  BlockInfo* Get(OrderedNodeWrapper Block) {
    return Get(IR->GetOp<IR::IROp_CodeBlock>(Block));
  }

  void RecordEdge(uint32_t From, OrderedNodeWrapper To) {
    auto Info = Get(To);
    Info->Predecessors.push_back(From);
  }

  void AddWorklist(fextl::deque<uint32_t>& Worklist, uint32_t Block) {
    auto Info = Get(Block);
    if (!Info->InWorklist) {
      Info->InWorklist = true;
      Worklist.push_front(Block);
    }
  }
};

class DeadFlagCalculationEliminination final : public FEXCore::IR::Pass {
public:
  void Run(IREmitter* IREmit) override;

private:
  FEX_CONFIG_OPT(DisableDFCEStoreElim, DISABLEDFCESTOREELIM);
  FEX_CONFIG_OPT(DisableCmpBranchFusion, DISABLECMPBRANCHFUSION);
  FEX_CONFIG_OPT(DisableCCMPChain, DISABLECCMPCHAIN);

public:
  // Stateless, and shared with CompareBranchFusion via IROpWritesNZCV below.
  static FlagInfo Classify(IROp_Header* Node);
  static unsigned FlagsForCondClassType(CondClass Cond);

private:
  // Reused across compiles; see ControlFlowGraph::BlockMap.
  ControlFlowGraph CFG {};
  fextl::deque<uint32_t> Worklist;
  CompareFusion Fusion;

  // Per-SSA-node marks for the NZCV PRESERVE BRACKET: 1 on the LoadNZCV that
  // saves the guest's flags, 2 on the StoreNZCV that puts them back. The A64
  // frontend wraps every guest op whose lowering clobbers the host state the
  // guest's NZCV lives in -- the LDXR/STXR/CAS/LD<op> family, whose
  // lwarx/stwcx./CAS lowering records into CR0 -- in exactly that pair
  // (TranslateExclusive.cpp). In this pass's model the pair READS all four
  // bits and WRITES all four; at the guest level it does neither. So anything
  // that answers a question about GUEST NZCV liveness has to cancel it, and
  // EntryNZCVLiveIn is such a question. Reused across compiles like BlockMap.
  fextl::vector<uint8_t> NZCVBracket;
  void MarkNZCVBrackets(IRListView& CurrentIR);

  bool EliminateDeadCode(IREmitter* IREmit, Ref CodeNode, IROp_Header* IROp);
  void FoldBranch(IREmitter* IREmit, IRListView& CurrentIR, IROp_CondJump* Op, Ref CodeNode);
  CondClass X86ToArmFloatCond(CondClass X86);
  bool ProcessBlock(IREmitter* IREmit, IRListView& CurrentIR, Ref Block, ControlFlowGraph& CFG);
  void AnnotateFlagLiveness(IRListView& CurrentIR, ControlFlowGraph& CFG);
};

// See the NZCVBracket declaration for what a preserve bracket is and why it
// has to be cancelled. A StoreNZCV whose operand is a LoadNZCV with no other
// consumer is a restore, and that LoadNZCV is its save: the only way the packed
// value reaches a StoreNZCV DIRECTLY is the bracket. `MRS Xt, NZCV` feeds its
// LoadNZCV into a register store and FCCMP feeds its LoadNZCV through a Select,
// so neither is cancelled -- both are real guest reads.
//
// Exported because the NZCV exit-deadness peek's table check
// (A64Frontend/NZCVPeek.cpp) has to ask the same question of the same IR, and
// two implementations of "is this a real guest flag read" is exactly the kind
// of split that makes a flag bug silent.
void MarkNZCVPreserveBrackets(IRListView& CurrentIR, fextl::vector<uint8_t>& Out) {
  const uint32_t SSACount = CurrentIR.GetSSACount();
  if (Out.size() < SSACount) {
    Out.resize(SSACount);
  }
  std::fill(Out.begin(), Out.begin() + SSACount, 0);

  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    for (auto [CodeNode, IROp] : CurrentIR.GetCode(BlockNode)) {
      if (IROp->Op != OP_STORENZCV) {
        continue;
      }
      const auto Src = IROp->Args[0];
      if (Src.IsImmediate() || !Src.ID().IsValid() || Src.ID().Value >= SSACount) {
        continue;
      }
      if (CurrentIR.GetOp<IROp_Header>(Src)->Op != OP_LOADNZCV || CurrentIR.GetNode(Src)->GetUses() != 1) {
        continue;
      }
      Out[Src.ID().Value] = 1;
      const uint32_t StoreID = CurrentIR.GetID(CodeNode).Value;
      if (StoreID < SSACount) {
        Out[StoreID] = 2;
      }
    }
  }
}

void DeadFlagCalculationEliminination::MarkNZCVBrackets(IRListView& CurrentIR) {
  MarkNZCVPreserveBrackets(CurrentIR, NZCVBracket);
}

unsigned DeadFlagCalculationEliminination::FlagsForCondClassType(CondClass Cond) {
  switch (Cond) {
  case CondClass::AL: return 0;

  case CondClass::MI:
  case CondClass::PL: return FLAG_N;

  case CondClass::EQ:
  case CondClass::NEQ: return FLAG_Z;

  case CondClass::UGE:
  case CondClass::ULT: return FLAG_C;

  case CondClass::VS:
  case CondClass::VC:
  case CondClass::FU:
  case CondClass::FNU: return FLAG_V;

  case CondClass::UGT:
  case CondClass::ULE: return FLAG_Z | FLAG_C;

  case CondClass::SGE:
  case CondClass::SLT:
  case CondClass::FLU:
  case CondClass::FGE: return FLAG_N | FLAG_V;

  case CondClass::SGT:
  case CondClass::SLE:
  case CondClass::FLEU:
  case CondClass::FGT: return FLAG_N | FLAG_Z | FLAG_V;

  default: LOGMAN_THROW_A_FMT(false, "unknown cond class type"); return FLAG_NZCV;
  }
}

constexpr FlagInfo ClassifyConst(IROps Op) {
  switch (Op) {
  case OP_ANDWITHFLAGS:
    return FlagInfo::Pack({
      .Write = FLAG_NZCV,
      .Replacement = OP_AND,
      .ReplacementNoWrite = OP_TESTNZ,
    });

  case OP_ADDWITHFLAGS:
    return FlagInfo::Pack({
      .Write = FLAG_NZCV,
      .Replacement = OP_ADD,
      .ReplacementNoWrite = OP_ADDNZCV,
    });

  case OP_SUBWITHFLAGS:
    return FlagInfo::Pack({
      .Write = FLAG_NZCV,
      .Replacement = OP_SUB,
      .ReplacementNoWrite = OP_SUBNZCV,
    });

  case OP_ADCWITHFLAGS:
    return FlagInfo::Pack({
      .Read = FLAG_C,
      .Write = FLAG_NZCV,
      .Replacement = OP_ADC,
      .ReplacementNoWrite = OP_ADCNZCV,
    });

  case OP_ADCZEROWITHFLAGS:
    return FlagInfo::Pack({
      .Read = FLAG_C,
      .Write = FLAG_NZCV,
      .Replacement = OP_ADCZERO,
    });

  case OP_SBBWITHFLAGS:
    return FlagInfo::Pack({
      .Read = FLAG_C,
      .Write = FLAG_NZCV,
      .Replacement = OP_SBB,
      .ReplacementNoWrite = OP_SBBNZCV,
    });

  case OP_SHIFTFLAGS:
    // _ShiftFlags conditionally sets NZCV, which we model here as a
    // read-modify-write.
    return FlagInfo::Pack({
      .Read = FLAG_NZCV,
      .Write = FLAG_NZCV,
      .CanEliminate = true,
    });

  case OP_ROTATEFLAGS:
    // _RotateFlags conditionally sets CV, again modeled as RMW.
    return FlagInfo::Pack({
      .Read = FLAG_C | FLAG_V,
      .Write = FLAG_C | FLAG_V,
      .CanEliminate = true,
    });

  case OP_RDRAND: return FlagInfo::Pack({.Write = FLAG_NZCV});

  case OP_ADDNZCV:
  case OP_SUBNZCV:
  case OP_TESTNZ:
  case OP_FCMP:
  case OP_STORENZCV:
    return FlagInfo::Pack({
      .Write = FLAG_NZCV,
      .CanEliminate = true,
    });

  case OP_AXFLAG:
    // Per the Arm spec, axflag reads Z/V/C but not N. It writes all flags.
    return FlagInfo::Pack({
      .Read = FLAG_ZCV,
      .Write = FLAG_NZCV,
      .CanEliminate = true,
    });

  case OP_FCMPX86:
    // Fused FCmp+AXFLAG: writes final x86-layout NZCV from its float inputs.
    // PF rides out through the op's GPR result (a normal SSA def consumed by
    // a StoreRegister the pass tracks separately), so NOT eliminable here —
    // deleting the node would orphan that use even when the NZCV write is
    // dead.
    return FlagInfo::Pack({
      .Write = FLAG_NZCV,
      .CanEliminate = false,
    });

  case OP_CMPPAIRZ:
    return FlagInfo::Pack({
      .Write = FLAG_Z,
      .CanEliminate = true,
    });

  case OP_CARRYINVERT:
    return FlagInfo::Pack({
      .Read = FLAG_C,
      .Write = FLAG_C,
      .CanEliminate = true,
    });

  case OP_SETSMALLNZV:
    return FlagInfo::Pack({
      .Write = FLAG_N | FLAG_Z | FLAG_V,
      .CanEliminate = true,
    });

  case OP_LOADNZCV: return FlagInfo::Pack({.Read = FLAG_NZCV});

  case OP_ADC:
  case OP_ADCZERO:
  case OP_SBB: return FlagInfo::Pack({.Read = FLAG_C});

  case OP_ADCNZCV:
  case OP_SBBNZCV:
    return FlagInfo::Pack({
      .Read = FLAG_C,
      .Write = FLAG_NZCV,
      .CanEliminate = true,
    });

  case OP_NZCVSELECT:
  case OP_NZCVSELECTV:
  case OP_NZCVSELECTINCREMENT:
  case OP_NEG:
  case OP_CONDJUMP:
  case OP_CONDSUBNZCV:
  case OP_CONDADDNZCV:
  case OP_RMIFNZCV:
  case OP_INVALIDATEFLAGS: return FlagInfo::Pack({.Special = true});
  default: return FlagInfo::Pack({});
  }
}

constexpr auto FlagInfos = std::invoke([] {
  std::array<FlagInfo, OP_LAST> ret = {};

  for (unsigned i = 0; i < OP_LAST; ++i) {
    ret[i] = ClassifyConst((IROps)i);
  }

  return ret;
});

// Inline fast path for Classify. The overwhelming majority of ops are not
// Special, so their whole classification is the one indexed load below --
// but Classify itself is a large out-of-line function that clang will not
// inline into its per-op callers, so every op was paying a call to reach a
// table lookup. Callers go through this wrapper and only make the call for
// the handful of opcodes whose answer depends on operand fields. Identical
// by construction: it is Classify's own opening test, duplicated.
[[nodiscard]] __attribute__((always_inline)) static inline FlagInfo ClassifyFast(IROp_Header* IROp) {
  const FlagInfo Info = FlagInfos[IROp->Op];
  if (!Info.Special()) {
    return Info;
  }
  return DeadFlagCalculationEliminination::Classify(IROp);
}

FlagInfo DeadFlagCalculationEliminination::Classify(IROp_Header* IROp) {
  FlagInfo Info = FlagInfos[IROp->Op];
  if (!Info.Special()) {
    return Info;
  }

  switch (IROp->Op) {
  case OP_NZCVSELECT:
  case OP_NZCVSELECTINCREMENT: {
    auto Op = IROp->CW<IR::IROp_NZCVSelect>();
    return FlagInfo::Pack({.Read = FlagsForCondClassType(Op->Cond)});
  }

  case OP_NZCVSELECTV: {
    auto Op = IROp->CW<IR::IROp_NZCVSelectV>();
    return FlagInfo::Pack({.Read = FlagsForCondClassType(Op->Cond)});
  }

  case OP_NEG: {
    auto Op = IROp->CW<IR::IROp_Neg>();
    return FlagInfo::Pack({.Read = FlagsForCondClassType(Op->Cond)});
  }

  case OP_CONDJUMP: {
    auto Op = IROp->CW<IR::IROp_CondJump>();
    if (!Op->FromNZCV) {
      return FlagInfo::Pack({});
    }

    return FlagInfo::Pack({.Read = FlagsForCondClassType(Op->Cond)});
  }

  case OP_CONDSUBNZCV:
  case OP_CONDADDNZCV: {
    auto Op = IROp->CW<IR::IROp_CondAddNZCV>();
    return FlagInfo::Pack({
      .Read = FlagsForCondClassType(Op->Cond),
      .Write = FLAG_NZCV,
      .CanEliminate = true,
    });
  }

  case OP_RMIFNZCV: {
    auto Op = IROp->CW<IR::IROp_RmifNZCV>();

    static_assert(FLAG_N == (1 << 3), "rmif mask lines up with our bits");
    static_assert(FLAG_Z == (1 << 2), "rmif mask lines up with our bits");
    static_assert(FLAG_C == (1 << 1), "rmif mask lines up with our bits");
    static_assert(FLAG_V == (1 << 0), "rmif mask lines up with our bits");

    return FlagInfo::Pack({
      .Write = Op->Mask,
      .CanEliminate = true,
    });
  }

  case OP_INVALIDATEFLAGS: {
    auto Op = IROp->CW<IR::IROp_InvalidateFlags>();
    unsigned Flags = 0;

    // POWERARM-M0-TODO(ir): InvalidateFlags now takes PSTATE NZCV bit positions (was x86 RFLAG_*_RAW_LOC); the A64 frontend must emit it that way.
    if (Op->Flags & (1u << FEXCore::Core::CPUState::NZCV_N_BIT)) {
      Flags |= FLAG_N;
    }

    if (Op->Flags & (1u << FEXCore::Core::CPUState::NZCV_Z_BIT)) {
      Flags |= FLAG_Z;
    }

    if (Op->Flags & (1u << FEXCore::Core::CPUState::NZCV_C_BIT)) {
      Flags |= FLAG_C;
    }

    if (Op->Flags & (1u << FEXCore::Core::CPUState::NZCV_V_BIT)) {
      Flags |= FLAG_V;
    }

    // The mental model of InvalidateFlags is writing undefined values to all
    // of the selected flags, allowing the write-after-write optimizations to
    // optimize invalidate-after-write for free.
    return FlagInfo::Pack({
      .Write = Flags,
      .CanEliminate = true,
    });
  }

  default: LOGMAN_THROW_A_FMT(false, "invalid special op"); FEX_UNREACHABLE;
  }

  FEX_UNREACHABLE;
}

// Exported for CompareBranchFusion, which tracks which compare each NZCV
// reader reads. An op missing from a private copy of these sets would let it
// walk past a real NZCV write (and fuse the wrong compare) or past a real read
// (and drop a compare someone needs) -- silent and data-dependent -- so the
// answers are derived from the table above rather than restated.
bool IROpWritesNZCV(IROp_Header* IROp) {
  return (ClassifyFast(IROp).Write() & FLAG_NZCV) != 0;
}

bool IROpWritesAllNZCV(IROp_Header* IROp) {
  return (ClassifyFast(IROp).Write() & FLAG_NZCV) == FLAG_NZCV;
}

bool IROpReadsNZCV(IROp_Header* IROp) {
  return (ClassifyFast(IROp).Read() & FLAG_NZCV) != 0;
}

unsigned IROpNZCVRead(IROp_Header* IROp) {
  return ClassifyFast(IROp).Read() & FLAG_NZCV;
}

unsigned IROpNZCVWrite(IROp_Header* IROp) {
  return ClassifyFast(IROp).Write() & FLAG_NZCV;
}

// General purpose dead code elimination. Returns whether flag handling should
// be skipped (because it was removed or could not possibly affect flags).
bool DeadFlagCalculationEliminination::EliminateDeadCode(IREmitter* IREmit, Ref CodeNode, IROp_Header* IROp) {
  // Can't remove anything used or with side effects.
  if (CodeNode->GetUses() > 0 || IR::HasSideEffects(IROp->Op)) {
    return false;
  }

  IREmit->Remove(CodeNode);
  return true;
}

CondClass DeadFlagCalculationEliminination::X86ToArmFloatCond(CondClass X86) {
  // Table of x86 condition codes that map to arm64 condition codes, in the
  // sense that fcmp+axflag+branch(x86) is equivalent to fcmp+branch(arm).
  //
  // E would be "equal or unordered", no condition code.
  // G would be "greater than or less than", no condition code.
  //
  // SF/OF conditions are trivial and therefore shouldn't actually be generated
  switch (X86) {
  // UGE = CF=0     = x86 "AE" (above-or-equal).  UGT = CF=0 && ZF=0 = x86 "A".
  // Previous comments had A / AE swapped.  Functional mapping was correct.
  case CondClass::UGE /* AE */: return CondClass::FGE /* GE */;
  case CondClass::UGT /* A  */: return CondClass::FGT /* GT */;
  case CondClass::ULT /* B  */: return CondClass::SLT /* LT */;
  case CondClass::ULE /* BE */: return CondClass::SLE /* LE */;
  case CondClass::SLE /* LE */: return CondClass::SLE /* LE */;
  default: return CondClass::AL;
  }
}

void DeadFlagCalculationEliminination::FoldBranch(IREmitter* IREmit, IRListView& CurrentIR, IROp_CondJump* Op, Ref CodeNode) {
  // A vector-compare CondJump (VCmpElementSize != iInvalid) carries FPR-class
  // values in Cmp1/Cmp2, and the folds below REPLACE those arguments with a
  // compare's GPR operands. Today we are unreachable for it -- the only caller
  // gates on Op->FromNZCV, which that mode never sets -- but that is a
  // coincidence of the caller, not a property of this function. Assert it, so
  // relaxing the caller's guard fails loudly instead of silently branching on
  // whatever GPR happened to be there.
  LOGMAN_THROW_A_FMT(Op->VCmpElementSize == IR::OpSize::iInvalid, "FoldBranch cannot rewrite a vector-compare CondJump's operands");

  // Skip past StoreRegisters at the end -- they don't touch flags.
  //
  // NOTE (ppc64le, measured 2026-08-05): this walk does NOT skip
  // OP_GUESTOPCODE, and Core.cpp emits a GuestOpcode marker before EVERY guest
  // instruction on this port (per-instruction markers are required for
  // instruction-granular RIP reconstruction, 7a8007a1e). The marker belonging
  // to the jcc therefore always sits immediately before the CondJump, so
  // BOTH arms below are unreachable here -- FoldBranch is dead on ppc64le
  // regardless of whether DFCE is enabled. Verified by IR dump: every
  // CondJump in unittests/ASM/FEX_bugs/FoldBranch_Sub8_Sub16.asm and
  // dfce_foldbranch_axflag.asm is preceded by `GuestOpcode`, and both files
  // still show the unfolded AXFLAG / SUBNZCV in the after-opt IR. That also
  // means FoldBranch_Sub8_Sub16.asm has never actually tested FoldBranch.
  auto PrevWrap = CodeNode->Header.Previous;
  while (CurrentIR.GetOp<IR::IROp_Header>(PrevWrap)->Op == OP_STOREREGISTER) {
    PrevWrap = CurrentIR.GetNode(PrevWrap)->Header.Previous;
  }

  auto Prev = CurrentIR.GetOp<IR::IROp_Header>(PrevWrap);
  if (Prev->Op == OP_AXFLAG) {
    // The AXFLAG arm is DISABLED. It is measurably wrong, and it is only
    // "safe" today because the GuestOpcode marker above makes it unreachable
    // -- exactly the kind of accidental safety that stops being safe the
    // moment someone makes the marker skippable. So refuse it explicitly.
    //
    // Evidence (2026-08-05): with the predecessor walk temporarily taught to
    // skip OP_GUESTOPCODE, so this arm fires,
    // unittests/ASM/FEX_bugs/dfce_foldbranch_axflag.asm fails in jit_500_m:
    //   RAX (jae) = 0xE, expected 0x6  -- branch taken on UNORDERED
    //   RDI (jle) = 0xB, expected 0xA  -- branch taken on ordered LESS
    // Two independent defects, both in "remap the condition against the raw
    // Arm FCMP layout and delete the AXFLAG":
    //
    //  1. UGE -> FGE. The backend lowers CondClass::FGE under NZCV as
    //     PPC CC_GE = "CR0.LT clear", and fcmpu leaves LT clear for NaN
    //     (it sets FU/SO instead), so `jae` is taken on unordered. x86
    //     comiss sets CF=1 for unordered, so `jae` must NOT be taken.
    //     Arm's own GE is N==V, which excludes unordered -- CC_GE is not
    //     that. See MapNZCVCC in JIT/PPC64LE/JIT.cpp.
    //
    //     STATUS: half-fixed. MapNZCVCC now folds XER.OV (unordered) into
    //     both FGE and FLU via ProjectXERToCR1 + crnor/cror, so the packed-
    //     NZCV path is correct. MapCC still returns bare CC_GE / CC_LT and
    //     CANNOT be fixed in the table (it is static, and callers rebase its
    //     BI onto arbitrary CR fields) -- that one needs a caller-side
    //     composite. Defect 2 below is untouched.
    //
    //  2. SLE -> SLE (the identity remap) is wrong independent of the
    //     backend. x86 `jle` after comiss is ZF || (SF!=OF); comiss forces
    //     SF=OF=0, and AXFLAG sets Z_x86 = Z|V, so it means "equal or
    //     unordered". Evaluated instead against the RAW fcmp flags, Arm LE
    //     is Z || N!=V = equal || less || unordered -- it additionally
    //     fires on ordered less. This one is a property of the shared
    //     mapping table, not of PPC64LE.
    //
    // The SUBNZCV arm below is fine: with the same experiment, all three
    // ctest configurations of FoldBranch_Sub8_Sub16.asm pass. Only the
    // AXFLAG arm is rejected.
    //
    // Re-enabling requires fixing both defects and then re-running
    // dfce_foldbranch_axflag.asm under jit_500_m, which pins the correct
    // x86 answers for all five remappable conditions x all four comiss
    // outcomes whether or not the fold fires.
    return;
  } else if (Prev->Op == OP_SUBNZCV) {
    // Pattern match a branch fed by a compare. We could also handle bit tests
    // here, but tbz/tbnz has a limited offset range which we don't have a way to
    // deal with yet. Let's hope that's not a big deal.
    if (!(Op->Cond == CondClass::NEQ || Op->Cond == CondClass::EQ)) {
      return;
    }

    auto SecondArg = CurrentIR.GetOp<IR::IROp_Header>(Prev->Args[1]);
    if (SecondArg->Op != OP_INLINECONSTANT || SecondArg->C<IR::IROp_InlineConstant>()->Constant != 0) {
      return;
    }

    // We've matched. Fold the compare into branch.
    IREmit->ReplaceNodeArgument(CodeNode, 0, CurrentIR.GetNode(Prev->Args[0]));
    IREmit->ReplaceNodeArgument(CodeNode, 1, CurrentIR.GetNode(Prev->Args[1]));
    Op->FromNZCV = false;
    Op->CompareSize = Prev->Size;
  } else {
    return;
  }

  // The compare/test/axflag sets flags but does not write registers. Flags are
  // dead after the jump. The jump does not read flags anymore.  There is no
  // intervening instruction. Therefore the compare is dead.
  IREmit->Remove(CurrentIR.GetNode(PrevWrap));
}

/**
 * @brief This pass removes dead code locally.
 */
bool DeadFlagCalculationEliminination::ProcessBlock(IREmitter* IREmit, IRListView& CurrentIR, Ref Block, ControlFlowGraph& CFG) {
  uint32_t FlagsRead = FLAG_ALL;

  // Presence-check kill switch for the ReplacementNoWrite arm below (raw
  // getenv, resolved once per process — the convention for codegen-affecting
  // env toggles, e.g. FEX_NO_THUNK_PARTIAL_FILL). See the use site comment.
  static const bool NoWriteArmDisabled = getenv("FEX_NO_DFCE_NOWRITE") != nullptr;

  // Reverse iteration is not yet working with the iterators
  auto BlockIROp = CurrentIR.GetOp<IR::IROp_CodeBlock>(Block);

  // We grab these nodes this way so we can iterate easily
  auto CodeBegin = CurrentIR.at(BlockIROp->Begin);
  auto CodeLast = CurrentIR.at(BlockIROp->Last);

  // Advance past EndBlock to get at the exit.
  --CodeLast;

  // Initialize the FlagsRead mask according to the exit instruction.
  auto [ExitNode, ExitOp] = CodeLast();
  if (ExitOp->Op == IR::OP_CONDJUMP) {
    auto Op = ExitOp->CW<IR::IROp_CondJump>();
    FlagsRead = CFG.Get(Op->TrueBlock)->Flags | CFG.Get(Op->FalseBlock)->Flags;
  } else if (ExitOp->Op == IR::OP_JUMP) {
    FlagsRead = CFG.Get(ExitOp->Args[0])->Flags;
  } else if (ExitOp->Op == IR::OP_EXITFUNCTION && ExitOp->CW<IR::IROp_ExitFunction>()->NZCVDeadAtTarget) {
    // NZCV exit-deadness (POWERARM_NZCVEXITDEAD; NZCVPeek.h, NZCV-LIVENESS.md
    // §7.1). The peek scanned the guest's own instructions at this exit's
    // CONSTANT target and found a full NZCV writer on every path before any
    // reader. So nothing on the far side of this exit can observe the flags,
    // and the block is seeded with them dead instead of with the FLAG_ALL that
    // every unit exit has carried until now.
    //
    // This is the one line of the whole item that changes what is emitted.
    // Everything downstream -- the backward walk below, compare fusion's
    // NZCVLiveOut, the StoreNZCV/MSR drop -- follows with no change.
    FlagsRead = 0;
    CurrentIR.GetHeader()->ExitsAssumeNZCVDead = true;
  }

  if (!BlockIROp->HasFlags) {
    // No flag work to do here, but the block still wants its dead code removed. The emitter
    // inlines a constant into the op that takes it and leaves the Constant node behind with no
    // use; this walk is the only thing that deletes those, and skipping it left every block
    // without a flag op (straight-line loads and stores, a prologue, a cbz loop) materialising
    // each such constant into a register nobody reads. Backwards, so that a value kept alive
    // only by dead code goes with it.
    while (true) {
      auto [CodeNode, IROp] = CodeLast();
      EliminateDeadCode(IREmit, CodeNode, IROp);
      if (CodeLast == CodeBegin) {
        break;
      }
      --CodeLast;
    }
    const bool Changed = CFG.Get(BlockIROp)->Flags != FlagsRead;
    CFG.Get(BlockIROp)->Flags = FlagsRead;
    return Changed;
  }

  // Iterate the block in reverse
  while (true) {
    auto [CodeNode, IROp] = CodeLast();

    // Optimizing flags can cause earlier flag reads to become dead but dead
    // flag reads should not impede optimiation of earlier dead flag writes.
    // We must DCE as we go to ensure we converge in a single iteration.
    if (!EliminateDeadCode(IREmit, CodeNode, IROp)) {
      // Optimiation algorithm: For each flag written...
      //
      //  If the flag has a later read (per FlagsRead), remove the flag from
      //  FlagsRead, since the reader is covered by this write.
      //
      //  Else, there is no later read, so remove the flag write (if we can).
      //  This is the active part of the optimization.
      //
      // Then, add each flag read to FlagsRead.
      //
      // This order is important: instructions that read-modify-write flags
      // (like adcs) first read flags, then write flags. Since we're iterating
      // the block backwards, that means we handle the write first.
      struct FlagInfo Info = ClassifyFast(IROp);

      if (!Info.Trivial()) {
        bool Eliminated = false;

        if ((FlagsRead & Info.Write()) == 0) {
          // EliminateDeadCode() above already refuses to drop side-effecting
          // ops, so anything that reaches here with GetUses()==0 is
          // side-effecting by construction -- an op like StoreNZCV / StorePF /
          // StoreAF / ShiftFlags has its *observable* effect in the flag
          // state, not in its SSA result. Removing it here is nonetheless
          // sound: this arm is only reached when every flag the op writes is
          // dead per the converged cross-block liveness ((FlagsRead &
          // Info.Write()) == 0), and for CanEliminate/Replacement ops the
          // flag write IS the side effect. Note the flags-precision caveat:
          // like the in-place Replacement rewrites below, removal makes dead
          // flag state imprecise at a synchronous fault between the removed
          // write and the overwriting one -- a trade FEX already makes.
          //
          // History: from 2026-08-05 to 2026-08-10 this arm additionally
          // required !IR::HasSideEffects(op), which made it unreachable (every
          // op classified CanEliminate/Replacement is side-effecting in
          // IR.json) -- so no flag store was ever removed, and hot
          // shift-flag/parity chains survived whole (measured: the W3 asset
          // decompressor block spent most of its host instructions on dead
          // CR0/XER<->GPR flag packing). The guard dated to the 2026-05-11
          // reproducers (32-bit ld.so _dl_sort_maps_dfs; bash SEGV), which no
          // longer reproduce with it removed (verified 2026-08-05: full ASM
          // suite, both reproducers, 60 bash startups; re-verified when this
          // knob landed). FEX_DISABLEDFCESTOREELIM=1 restores the guarded
          // behaviour in the field without a rebuild.
          if ((Info.CanEliminate() || Info.Replacement()) && CodeNode->GetUses() == 0 && !DisableDFCEStoreElim()) {
            IREmit->Remove(CodeNode);
            Eliminated = true;
          } else if (Info.Replacement()) {
            IROp->Op = Info.Replacement();
          }
        } else if (Info.ReplacementNoWrite() && CodeNode->GetUses() == 0 && !NoWriteArmDisabled) {
          // ReplacementNoWrite: the value is SSA-dead but some written flag is
          // still live, so demote to the flags-only form (SubWithFlags ->
          // SubNZCV, AddWithFlags -> AddNZCV, AndWithFlags -> TestNZ,
          // Adc/SbbWithFlags -> Adc/SbbNZCV). This kills the dead value def
          // that otherwise occupies a register through compare-dense blocks
          // (CMP/TEST feed their result only to StorePF; once a dead StorePF
          // is removed above, the value has zero uses).
          //
          // 64-BIT GUESTS ONLY (as of 2026-08-13). History: disabled on all
          // hosts from 2026-05-11 (8774c7dda) because with it enabled, 32-bit
          // i686 guests corrupt — glibc's dynamic linker walks linked-list
          // maps and `_dl_sort_maps_dfs` trips its internal "rpo_head == rpo"
          // assertion. ARM64 reaches the same code paths but doesn't fail.
          // That ROOT CAUSE REMAINS OPEN: the i686 repro stays excluded
          // (32-bit mode keeps the arm off, byte-for-byte the old behaviour),
          // and the enabled sibling Replacement arm above performs the same
          // in-place pre-RA opcode rewrite, so if the mechanism is a
          // rewrite/RA interaction the sibling may share it. Note the
          // 2026-05-11 commit message also recorded the disable as gaining a
          // handful of 64-bit ASM tests at the time; several backend defects
          // of that era have since been fixed (CondJump TSTZ/TSTNZ cr7
          // routing in that same commit, the CR0/NZCV VectorOps clobber
          // eb1a4c858, the AdcWithFlags i32 OF-aliasing), and one more was
          // found by inspection while enabling this arm: DEF_OP(AdcNZCV) had
          // both carry polarities inverted and had never executed, since this
          // arm is its only producer (fixed alongside this enable; same class
          // as the DEF_OP(Adc) polarity bug).
          //
          // Kill switch (presence check, tree convention for raw codegen env
          // toggles): FEX_NO_DFCE_NOWRITE=1 disables the arm even for 64-bit
          // guests. It changes emitted code, so it is hashed into the code
          // cache config id (CodeCache.cpp).
          //
          // Cross-block gating tests for exactly this shape:
          // unittests/ASM/FEX_bugs/dfce_nowrite_*.asm,
          // dfce_crossblock_*.asm, dfce_flags_across_ret.asm.
          //
          // TODO(ppc64le): root-cause the i686 corruption, then either fix
          // the backend or drop the 64-bit gate.
          IROp->Op = Info.ReplacementNoWrite();
        }

        // If we don't care about the sign or carry, we can optimize testnz.
        // Carry is inverted between testz and testnz so we check that too. Note
        // this flag is outside of the if, since the TestNZ might result from
        // optimizing AndWithFlags, and we need to converge locally in a single
        // iteration.
        if (IROp->Op == OP_TESTNZ && IROp->Size < OpSize::i32Bit && !(FlagsRead & (FLAG_N | FLAG_C))) {
          IROp->Op = OP_TESTZ;
        }

        FlagsRead &= ~Info.Write();

        // If we eliminated the instruction, we eliminate its read too. This
        // check is required to ensure the pass converges locally in a single
        // iteration.
        if (!Eliminated) {
          FlagsRead |= Info.Read();
        }
      }
    }

    // Iterate in reverse
    if (CodeLast == CodeBegin) {
      break;
    }
    --CodeLast;
  }

  // For the purposes of global propagation, the content of our progress doesn't
  // matter -- only the difference in our final FlagsRead contributes to changes
  // in the predecessors.
  uint32_t OldFlagsRead = CFG.Get(BlockIROp->ID)->Flags;
  CFG.Get(BlockIROp->ID)->Flags = FlagsRead;
  return (OldFlagsRead != FlagsRead);
}

// ---------------------------------------------------------------------------
// AnnotateFlagLiveness: the per-SITE answer to "is this flag dead here".
//
// ISA-OPPORTUNITIES.md §2 records why the PPC64LE backend refuses the record
// forms and the XER-writing forms on every op that is not a flag producer:
// CR0.LT/CR0.EQ and XER.CA/XER.OV ARE the guest's N/Z/C/V between a producer
// and its consumer, so `sradi`, which writes XER.CA, destroys the guest C flag
// and `rldicl.`, which writes CR0, destroys N and Z. §3.5's answer is not to
// relax the rule but to ask, at each site, whether anything can observe the
// bit being destroyed -- and this pass already computes that, because it is
// the same question it answers when it DROPS a producer.
//
// This walk exports it. It runs last, after the backward fixpoint has
// converged AND after compare fusion and FoldBranch have finished rewriting,
// so what it measures is the liveness of the IR the backend will actually
// emit. The annotation is a PERMISSION on three ops:
//
//   Ashr, Sbfe    CarryDead: no later read of C observes this op's value of
//                 it, so the lowering may use sradi/srad/srawi/sraw (which
//                 write XER.CA and nothing else in the flag domain).
//   CondJump      NZCVDead: no later read of ANY of N/Z/C/V observes this
//                 op's value, so the TSTZ/TSTNZ bit test may use `rldicl.`
//                 and branch on CR0 instead of staging through cr7. All four
//                 bits are required dead, not just N and Z: CR0 is also where
//                 DEF_OP(FCmp) leaves a full four-condition FP result that
//                 MapNZCVCC decodes from LT/GT/EQ/SO (the FlagsFromFCmp arm),
//                 so "N and Z are dead" is not sufficient to make a CR0
//                 clobber invisible.
//
// WHAT IT INHERITS, AND WHAT THAT COSTS. FlagsRead on arrival at an op is the
// op's live-out under this pass's model: the bits some later op reads before
// any later op rewrites them, across blocks through CFG::Flags. Every unit
// exit is seeded FLAG_ALL unless the NZCV peek proved the guest overwrites the
// flags at the exit's constant target, so with POWERARM_NZCVEXITDEAD off a
// permission is granted only where a full writer follows inside the block.
// That is the ceiling §2 describes and it is deliberate: this reads the
// liveness the pass already has rather than inventing a second notion of it.
// Nothing here looks at the switch -- the switch moves the seed, this reads
// the seed, and both items are correct in every mode because of that.
//
// WHY THE CACHED CFG::Flags ARE STILL SOUND HERE, after fusion ran. Fusion
// can only make a block's liveness LOWER than the cached value, never higher:
//   * a fused consumer stops reading NZCV (FromNZCV cleared), which removes a
//     read;
//   * a dropped producer removes a WRITE, which in general lets a successor's
//     liveness through a block that used to kill it -- but CompareFusion drops
//     a producer only when its flags are read by nothing, which for the last
//     producer in a block means NZCV is not live out of that block at all,
//     and for any earlier one means the next writer writes all four bits and
//     kills them just the same. Either way nothing new reaches the block
//     entry. FoldBranch's removal is the same case, guarded by its own
//     `(FlagsOut & FLAG_NZCV) == 0`.
// So a cached entry value can be an over-estimate (conservative, we refuse a
// permission we could have granted) and never an under-estimate. Within the
// block there is no staleness at all: the walk below re-derives it from the
// post-fusion ops.
//
// PRESERVE BRACKETS ARE NOT CANCELLED HERE, unlike in the EntryNZCVLiveIn
// reach below, and must not be: this walk asks about the HOST state an op is
// allowed to clobber, and a bracket's StoreNZCV genuinely does rewrite all
// four host bits (so an Ashr inside a bracket is correctly granted its
// permission) while its LoadNZCV genuinely does read them (so an Ashr before
// the bracket is correctly refused). Cancelling them would be unsound in the
// second case.
//
// SIGNALS. A granted permission makes the flag state imprecise at a
// synchronous fault between the clobbering op and the next full writer, in
// exactly the way and for exactly the span that dropping a producer already
// does (see the ProcessBlock Remove site). The difference is that the stale
// value becomes a garbage value rather than an older correct one; neither is
// observable by guest code, because nothing reads it, and both are
// observable by a handler that reads pstate at such a point. That is the
// trade this pass already makes, not a new one.
//
// POWERARM_NOFLAGLIVESHIFT=1 withholds every permission, which restores the
// old emitted code exactly. It changes emitted block bytes, so it is hashed
// into the code cache config id (CodeCache.cpp).
// ---------------------------------------------------------------------------
static bool FlagLivePermissionsDisabled() {
  static const bool Disabled = getenv("POWERARM_NOFLAGLIVESHIFT") != nullptr;
  return Disabled;
}

void DeadFlagCalculationEliminination::AnnotateFlagLiveness(IRListView& CurrentIR, ControlFlowGraph& CFG) {
  if (FlagLivePermissionsDisabled()) {
    return;
  }

  for (auto [Block, BlockHeader] : CurrentIR.GetBlocks()) {
    auto BlockIROp = CurrentIR.GetOp<IR::IROp_CodeBlock>(Block);

    auto CodeBegin = CurrentIR.at(BlockIROp->Begin);
    auto CodeLast = CurrentIR.at(BlockIROp->Last);

    // Advance past EndBlock to get at the exit, as ProcessBlock does.
    --CodeLast;

    // The block's live-out. Same three cases, same order, same meaning as
    // ProcessBlock's seed -- including the NZCV exit-deadness verdict, which
    // is read off the op and never off the config.
    uint32_t FlagsRead = FLAG_ALL;
    auto [ExitNode, ExitOp] = CodeLast();
    if (ExitOp->Op == OP_CONDJUMP) {
      auto Op = ExitOp->C<IR::IROp_CondJump>();
      FlagsRead = CFG.Get(Op->TrueBlock)->Flags | CFG.Get(Op->FalseBlock)->Flags;
    } else if (ExitOp->Op == OP_JUMP) {
      FlagsRead = CFG.Get(ExitOp->Args[0])->Flags;
    } else if (ExitOp->Op == OP_EXITFUNCTION && ExitOp->C<IR::IROp_ExitFunction>()->NZCVDeadAtTarget) {
      FlagsRead = 0;
    }

    // Unlike ProcessBlock this does NOT skip a block without HasFlags: such a
    // block cannot change FlagsRead anywhere in it, so every op in it sees the
    // seed, and a TBZ terminating a flag-free block is precisely the common
    // case item §3.5 is about.
    while (true) {
      auto [CodeNode, IROp] = CodeLast();

      // FlagsRead is this op's live-out: the annotation is written BEFORE the
      // op's own read is folded in, because the question is what a CLOBBER
      // here would destroy for somebody else, not what this op itself needs.
      static_assert(sizeof(IROp_AndWithFlags) == sizeof(IROp_TestNZ) && sizeof(IROp_TestNZ) == sizeof(IROp_TestZ),
                    "ReplacementNoWrite and TestZ demotions mutate these opcodes in place");
      switch (IROp->Op) {
      case OP_ASHR: IROp->CW<IR::IROp_Ashr>()->CarryDead = (FlagsRead & FLAG_C) == 0; break;
      case OP_SBFE: IROp->CW<IR::IROp_Sbfe>()->CarryDead = (FlagsRead & FLAG_C) == 0; break;
      case OP_CONDJUMP: IROp->CW<IR::IROp_CondJump>()->NZCVDead = (FlagsRead & FLAG_NZCV) == 0; break;
      case OP_ANDWITHFLAGS: {
        auto* A = IROp->CW<IR::IROp_AndWithFlags>();
        A->CVDead = (FlagsRead & (FLAG_C | FLAG_V)) == 0;
        A->SignDead = (FlagsRead & FLAG_N) == 0;
        break;
      }
      case OP_TESTNZ: {
        auto* T = IROp->CW<IR::IROp_TestNZ>();
        T->CVDead = (FlagsRead & (FLAG_C | FLAG_V)) == 0;
        T->SignDead = (FlagsRead & FLAG_N) == 0;
        break;
      }
      case OP_TESTZ: {
        auto* T = IROp->CW<IR::IROp_TestZ>();
        T->CVDead = (FlagsRead & (FLAG_C | FLAG_V)) == 0;
        T->SignDead = true;
        break;
      }
      default: break;
      }

      struct FlagInfo Info = ClassifyFast(IROp);
      if (!Info.Trivial()) {
        FlagsRead &= ~Info.Write();
        FlagsRead |= Info.Read();
      }

      if (CodeLast == CodeBegin) {
        break;
      }
      --CodeLast;
    }
  }
}

void DeadFlagCalculationEliminination::Run(IREmitter* IREmit) {
  FEXCORE_PROFILE_SCOPED("PassManager::DFE");

  auto CurrentIR = IREmit->ViewIR();

  // Both of these are pass members so their storage survives between compiles
  // (see the note on ControlFlowGraph::BlockMap). deque::clear() drops back to
  // a single node rather than releasing the map, so the worklist also stops
  // allocating.
  Worklist.clear();

  // Initialize CFG
  CFG.IR = &CurrentIR;
  CFG.Init(Worklist, CurrentIR.GetHeader()->BlockCount);

  // Gather CFG
  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    auto Block = BlockHeader->C<IROp_CodeBlock>();
    auto CodeLast = CurrentIR.at(Block->Last);
    --CodeLast;
    auto [ExitNode, ExitOp] = CodeLast();
    if (ExitOp->Op == IR::OP_CONDJUMP) {
      auto Op = ExitOp->CW<IR::IROp_CondJump>();

      CFG.RecordEdge(Block->ID, Op->TrueBlock);
      CFG.RecordEdge(Block->ID, Op->FalseBlock);
    } else if (ExitOp->Op == IR::OP_JUMP) {
      CFG.RecordEdge(Block->ID, ExitOp->Args[0]);
    }

    CFG.Get(Block->ID)->Node = BlockNode;
  }

  // After processing a block, if we made progress, we must process its
  // predecessors to propagate globally. A block will be reprocessed only if
  // there is a loop backedge.
  for (; !Worklist.empty(); Worklist.pop_back()) {
    auto Block = Worklist.back();
    auto Info = CFG.Get(Block);
    Info->InWorklist = false;

    if (ProcessBlock(IREmit, CurrentIR, Info->Node, CFG)) {
      for (auto Pred : Info->Predecessors) {
        CFG.AddWorklist(Worklist, Pred);
      }
    }
  }

  // Compare fusion (CompareBranchFusion.cpp) needs the converged liveness:
  // whether a fused consumer pays, and whether the compare can then go, both
  // depend on who else reads the compare's flags. It only removes reads, so
  // the liveness it is given stays valid while it runs block by block: a
  // compare it drops wrote every NZCV bit, and nothing read them afterwards.
  // Compute EntryNZCVLiveIn: whether this compile unit reads an NZCV bit that
  // was already live when the unit was entered.
  //
  // This is NOT the backward liveness computed above. That one seeds FLAG_ALL
  // at every unit exit, so it answers "live" almost everywhere and says
  // nothing about who reads. This is a forward reach from the entry block: a
  // bit is live in iff SOME path from entry reads it before writing it.
  //
  // It used to inspect the entry block alone, which marks a unit false whenever
  // the reader sits in a LATER block -- an entry block that ends in cbz (a
  // CondJump with FromNZCV clear, reading nothing) followed by a b.ne is the
  // shape, and 17 of cc1's 110,706 units at -O2 are it
  // (docs/powerarm/research/power-isa/NZCV-LIVENESS.md 4.2). Nothing consumes
  // the bit for safety today -- exits are seeded FLAG_ALL, so no unit ever
  // assumes its flags are dead at an exit -- which is the only reason that was
  // not a miscompile. It becomes one the moment something does consume it, so
  // the reach is done properly here rather than left as a trap for the
  // NZCV-exit-deadness work.
  //
  // EntryUndefined[B] is the set of NZCV bits not yet written on some path from
  // entry to B. It only ever grows, so the walk terminates over loops, and it
  // stops as soon as one live-in bit is found because the consumer is a bool.
  // The worklist and its InWorklist marks are the backward pass's, reused: that
  // pass leaves the worklist empty, and Init() resets both for every block on
  // the next compile, so an early exit with entries still queued is harmless.
  if (CurrentIR.GetHeader()->BlockCount > 0) {
    MarkNZCVBrackets(CurrentIR);
    auto [EntryNode, _] = *CurrentIR.GetBlocks().begin();
    auto EntryIROp = CurrentIR.GetOp<IR::IROp_CodeBlock>(EntryNode);
    CFG.Get(EntryIROp->ID)->EntryUndefined = FLAG_NZCV;
    CFG.AddWorklist(Worklist, EntryIROp->ID);

    uint32_t EntryLiveIn = 0;
    while (!Worklist.empty() && (EntryLiveIn & FLAG_NZCV) == 0) {
      auto Info = CFG.Get(Worklist.back());
      Worklist.pop_back();
      Info->InWorklist = false;

      uint32_t Undefined = Info->EntryUndefined;
      auto BlockIROp = CurrentIR.GetOp<IR::IROp_CodeBlock>(Info->Node);
      if (BlockIROp->HasFlags) {
        for (auto [CodeNode, IROp] : CurrentIR.GetCode(Info->Node)) {
          // Both halves of an NZCV preserve bracket are invisible to the
          // guest, so neither may count as a read (which would make every unit
          // that starts with a lock claim a live-in it does not have) nor as a
          // write (which would stop the reach and hide a genuine reader after
          // it). See MarkNZCVBrackets.
          const uint32_t ID = CurrentIR.GetID(CodeNode).Value;
          if (ID < NZCVBracket.size() && NZCVBracket[ID] != 0) {
            continue;
          }
          struct FlagInfo OpInfo = ClassifyFast(IROp);
          if (!OpInfo.Trivial()) {
            EntryLiveIn |= (OpInfo.Read() & Undefined);
            Undefined &= ~OpInfo.Write();
          }
        }
      }

      // Every bit written on the way through stops here: a successor reading it
      // reads this block's value, not the unit's caller's.
      if (Undefined == 0) {
        continue;
      }

      auto Propagate = [&](OrderedNodeWrapper Succ) {
        const uint32_t ID = CurrentIR.GetOp<IR::IROp_CodeBlock>(Succ)->ID;
        auto SuccInfo = CFG.Get(ID);
        const uint8_t Merged = SuccInfo->EntryUndefined | Undefined;
        if (Merged != SuccInfo->EntryUndefined) {
          SuccInfo->EntryUndefined = Merged;
          CFG.AddWorklist(Worklist, ID);
        }
      };

      auto CodeLast = CurrentIR.at(BlockIROp->Last);
      --CodeLast;
      auto [ExitNode, ExitOp] = CodeLast();
      if (ExitOp->Op == IR::OP_CONDJUMP) {
        auto Op = ExitOp->CW<IR::IROp_CondJump>();
        Propagate(Op->TrueBlock);
        Propagate(Op->FalseBlock);
      } else if (ExitOp->Op == IR::OP_JUMP) {
        Propagate(ExitOp->Args[0]);
      }
    }

    if ((EntryLiveIn & FLAG_NZCV) != 0) {
      CurrentIR.GetHeader()->EntryNZCVLiveIn = true;
    }
  }

  //
  // Own kill switch (fusion used to be a pass of its own) -- a mis-fused
  // branch is a wrong-direction conditional jump, silent and data-dependent:
  //     POWERARM_DISABLECMPBRANCHFUSION=1
  if (!DisableCmpBranchFusion()) {
    for (auto [Block, _] : CurrentIR.GetBlocks()) {
      auto BlockIROp = CurrentIR.GetOp<IR::IROp_CodeBlock>(Block);
      if (!BlockIROp->HasFlags) {
        continue;
      }
      // Flags live out of the block, as ProcessBlock seeds them.
      auto CodeLast = CurrentIR.at(BlockIROp->Last);
      --CodeLast;
      auto [ExitNode, ExitOp] = CodeLast();
      uint32_t FlagsOut = FLAG_ALL;
      if (ExitOp->Op == IR::OP_CONDJUMP) {
        auto Op = ExitOp->CW<IR::IROp_CondJump>();
        FlagsOut = CFG.Get(Op->TrueBlock)->Flags | CFG.Get(Op->FalseBlock)->Flags;
      } else if (ExitOp->Op == IR::OP_JUMP) {
        FlagsOut = CFG.Get(ExitOp->Args[0])->Flags;
      }
      // Conditional-compare chains first: RunChain deletes both flag
      // producers of a `cmp ; ccmp ; b.cond` and leaves a branch that reads no
      // flags at all, so Run then walks a block with nothing of the chain left
      // in it and needs no knowledge of the shape. Its own kill switch, for
      // the same reason the others have one -- a mis-collapsed chain is a
      // wrong-direction branch, silent and data-dependent:
      //     POWERARM_DISABLECCMPCHAIN=1
      if (!DisableCCMPChain()) {
        Fusion.RunChain(IREmit, CurrentIR, Block, (FlagsOut & FLAG_NZCV) != 0);
      }
      Fusion.Run(IREmit, CurrentIR, Block, (FlagsOut & FLAG_NZCV) != 0, !DisableDFCEStoreElim());
    }
  }

  // Fold compares into branches now that we're otherwise optimized. This needs
  // to run after eliminating carries etc and it needs the global flag metadata.
  // But it only needs to run once, we don't do it in the loop.
  for (auto [Block, _] : CurrentIR.GetBlocks()) {
    auto BlockIROp = CurrentIR.GetOp<IR::IROp_CodeBlock>(Block);
    if (!BlockIROp->HasFlags) {
      continue;
    }
    // Grab the jump
    auto CodeLast = CurrentIR.at(BlockIROp->Last);
    --CodeLast;

    auto [ExitNode, ExitOp] = CodeLast();
    if (ExitOp->Op == IR::OP_CONDJUMP) {
      auto Op = ExitOp->CW<IR::IROp_CondJump>();
      uint32_t FlagsOut = CFG.Get(Op->TrueBlock)->Flags | CFG.Get(Op->FalseBlock)->Flags;

      if ((FlagsOut & FLAG_NZCV) == 0 && Op->FromNZCV) {
        FoldBranch(IREmit, CurrentIR, Op, ExitNode);
      }
    }
  }

  // LAST. Everything above may still rewrite ops; this measures the result.
  // See the block comment on AnnotateFlagLiveness for why running after the
  // rewrites is both necessary and sound.
  AnnotateFlagLiveness(CurrentIR, CFG);
}

fextl::unique_ptr<FEXCore::IR::Pass> CreateDeadFlagCalculationEliminination() {
  return fextl::make_unique<DeadFlagCalculationEliminination>();
}

} // namespace FEXCore::IR
