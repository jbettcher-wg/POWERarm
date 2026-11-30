// SPDX-License-Identifier: MIT
// PPC64LE memory operations for FEX JIT backend.
#include "Interface/Core/JIT/PPC64LE/JITClass.h"
#include "Interface/Context/Context.h"

#include <FEXCore/Core/CoreState.h>

#include <bit>

namespace FEXCore::CPU {

// =========================================================================
// Context load/store (accessing CpuStateFrame fields)
// =========================================================================

// AVX-high bank interception (see AVXHIGH_BANK_FIRST in PPC64Emitter.h):
// when AVX is advertised, State.avx_high[i] lives in vs(16+i) while the
// thread is inside JIT code, and every context access to those slots must be
// a register move — a memory access here would read/write the stale shadow.
// Returns the bank slot for a context offset, or -1 when the offset is
// outside avx_high (or the feature is off). Full aligned 16-byte slots only:
// the AVX_128 frontend never accesses partial high halves, and anything else
// would break bank<->memory coherence, so it is a hard error.
static int AVXHighBankSlot(const FEXCore::Context::ContextImpl* CTX, int32_t Offset, uint32_t Size) {
  // POWERARM-M0-TODO(backend): the x86 AVX-high VSX bank has no AArch64 state behind it (State.avx_high is gone); the hook stays so these lowerings keep their fastppcx86 shape.
  return -1;
}

// GPR-granular variant: the frontend's StoreContextHelper rewrites 128-bit
// FPR-zero context stores (vzeroupper / VEX.128 upper-clear) into GPR-class
// qword stores, so 8-byte GPR accesses into avx_high are real traffic and
// must hit the bank, not the stale memory shadow. Returns the slot for an
// aligned qword access, or -1 outside the range; QwIdx gets 0 for the guest
// LOW qword of the slot (memory offset +0) and 1 for the HIGH qword (+8).
static int AVXHighBankQwordSlot(const FEXCore::Context::ContextImpl* CTX, int32_t Offset, uint32_t Size, unsigned* QwIdx) {
  // POWERARM-M0-TODO(backend): the x86 AVX-high VSX bank has no AArch64 state behind it (State.avx_high is gone); the hook stays so these lowerings keep their fastppcx86 shape.
  return -1;
}

// Move one qword between a GPR and an AVX-high bank slot. Register layout
// follows the VR convention (dw0 = guest HIGH qword, dw1 = guest LOW qword);
// vs0 (= f0, the op-local scratch FPR) stages the value. xxpermdi DM
// semantics: T.dw0 = (DM&2) ? A.dw1 : A.dw0;  T.dw1 = (DM&1) ? B.dw1 : B.dw0.
static void AVXHighBankStoreQword(FEXCore::CPU::PPC64JITCore* self, int Slot, unsigned QwIdx, GPR Src) {
  self->mtfprd(FPR{0}, Src);  // vs0.dw0 = Src
  if (QwIdx == 0) {
    // guest low qword -> bank dw1: T.dw0 = bank.dw0, T.dw1 = vs0.dw0
    self->xxpermdi(AVXHighBankReg(Slot), AVXHighBankReg(Slot), VSXR{0}, 0);
  } else {
    // guest high qword -> bank dw0: T.dw0 = vs0.dw0, T.dw1 = bank.dw1
    self->xxpermdi(AVXHighBankReg(Slot), VSXR{0}, AVXHighBankReg(Slot), 1);
  }
}

static void AVXHighBankLoadQword(FEXCore::CPU::PPC64JITCore* self, int Slot, unsigned QwIdx, GPR Dst) {
  if (QwIdx == 0) {
    // guest low qword = bank dw1 -> vs0.dw0
    self->xxpermdi(VSXR{0}, AVXHighBankReg(Slot), AVXHighBankReg(Slot), 2);
  } else {
    self->xxpermdi(VSXR{0}, AVXHighBankReg(Slot), AVXHighBankReg(Slot), 0);
  }
  self->mffprd(Dst, FPR{0});
}

DEF_OP(LoadContext) {
  auto Op    = IROp->C<IR::IROp_LoadContext>();
  auto Dst   = Node;
  int32_t Offset = static_cast<int32_t>(Op->Offset);

  if (IsFPR(Dst)) {
    auto VDst = GetVReg(Dst);
    if (const int Slot = AVXHighBankSlot(CTX, Offset, IR::OpSizeToSize(IROp->Size)); Slot >= 0) {
      xxlor(AsVSX(VDst), AVXHighBankReg(Slot), AVXHighBankReg(Slot));
      return;
    }
    // Compute EA = STATE + Offset into TMP4, then dispatch on size. Using
    // raw lvx ignores Op->Size and reads 16B even for x86 vmovd m32 / vmovq
    // m64, corrupting upper-lane state from neighbouring CpuStateFrame
    // bytes. LoadFPRSized zero-extends to 128 bits matching x86 semantics.
    if (Offset >= -32768 && Offset <= 32767) {
      addi(TMP4, STATE, static_cast<int16_t>(Offset));
    } else {
      LoadConstant(TMP4, static_cast<uint64_t>(static_cast<int64_t>(Offset)));
      add(TMP4, STATE, TMP4);
    }
    LoadFPRSized(VDst, TMP4, IR::OpSizeToSize(IROp->Size));
    return;
  }

  auto GDst = GetReg(Dst);
  unsigned BankQw;
  if (const int Slot = AVXHighBankQwordSlot(CTX, Offset, IR::OpSizeToSize(IROp->Size), &BankQw); Slot >= 0) {
    AVXHighBankLoadQword(this, Slot, BankQw, GDst);
    return;
  }
  // Choose load instruction based on size
  switch (IR::OpSizeToSize(IROp->Size)) {
  case 1:
    if (Offset >= -32768 && Offset <= 32767) lbz(GDst, static_cast<int16_t>(Offset), STATE);
    else { LoadConstant(TMP1, static_cast<uint32_t>(Offset)); lbzx(GDst, STATE, TMP1); }
    break;
  case 2:
    if (Offset >= -32768 && Offset <= 32767) lhz(GDst, static_cast<int16_t>(Offset), STATE);
    else { LoadConstant(TMP1, static_cast<uint32_t>(Offset)); lhzx(GDst, STATE, TMP1); }
    break;
  case 4:
    if (Offset >= -32768 && Offset <= 32767) lwz(GDst, static_cast<int16_t>(Offset), STATE);
    else { LoadConstant(TMP1, static_cast<uint32_t>(Offset)); lwzx(GDst, STATE, TMP1); }
    break;
  case 8:
    if (Offset >= -32768 && Offset <= 32764 && (Offset & 3) == 0)
      ld(GDst, static_cast<int16_t>(Offset), STATE);
    else { LoadConstant(TMP1, static_cast<uint32_t>(Offset)); ldx(GDst, STATE, TMP1); }
    break;
  default:
    LOGMAN_MSG_A_FMT("Unknown context load size: {}", IROp->Size);
    break;
  }
}

DEF_OP(LoadContextPair) {
  auto Op = IROp->C<IR::IROp_LoadContextPair>();
  auto D1 = IR::PhysicalRegister(Op->OutValue1);
  auto D2 = IR::PhysicalRegister(Op->OutValue2);
  int32_t Offset = static_cast<int32_t>(Op->Offset);
  int32_t Stride = static_cast<int32_t>(IR::OpSizeToSize(IROp->Size));

  if (IsFPR(D1.AsRegClass())) {
    if (const int Slot = AVXHighBankSlot(CTX, Offset, static_cast<uint32_t>(Stride)); Slot >= 0) {
      // A pair over avx_high covers two adjacent bank slots.
      const int Slot2 = AVXHighBankSlot(CTX, Offset + Stride, static_cast<uint32_t>(Stride));
      LOGMAN_THROW_A_FMT(Slot2 == Slot + 1, "LoadContextPair straddles the AVX-high bank boundary");
      xxlor(AsVSX(GetVReg(D1)), AVXHighBankReg(Slot), AVXHighBankReg(Slot));
      xxlor(AsVSX(GetVReg(D2)), AVXHighBankReg(Slot2), AVXHighBankReg(Slot2));
      return;
    }
    // Same fix as LoadContext: dispatch on Stride, not always lvx 16B.
    if (Offset >= -32768 && Offset <= 32767) {
      addi(TMP4, STATE, static_cast<int16_t>(Offset));
    } else {
      LoadConstant(TMP4, static_cast<uint64_t>(static_cast<int64_t>(Offset)));
      add(TMP4, STATE, TMP4);
    }
    LoadFPRSized(GetVReg(D1), TMP4, static_cast<uint32_t>(Stride));
    int32_t Offset2 = Offset + Stride;
    if (Offset2 >= -32768 && Offset2 <= 32767) {
      addi(TMP4, STATE, static_cast<int16_t>(Offset2));
    } else {
      LoadConstant(TMP4, static_cast<uint64_t>(static_cast<int64_t>(Offset2)));
      add(TMP4, STATE, TMP4);
    }
    LoadFPRSized(GetVReg(D2), TMP4, static_cast<uint32_t>(Stride));
  } else {
    auto R1 = GetReg(D1);
    auto R2 = GetReg(D2);
    unsigned Qw1, Qw2;
    if (const int S1 = AVXHighBankQwordSlot(CTX, Offset, static_cast<uint32_t>(Stride), &Qw1); S1 >= 0) {
      const int S2 = AVXHighBankQwordSlot(CTX, Offset + Stride, static_cast<uint32_t>(Stride), &Qw2);
      LOGMAN_THROW_A_FMT(S2 >= 0, "LoadContextPair half-in-range on avx_high");
      AVXHighBankLoadQword(this, S1, Qw1, R1);
      AVXHighBankLoadQword(this, S2, Qw2, R2);
      return;
    }
    switch (Stride) {
    case 4:
      if (Offset >= -32768 && Offset + 4 <= 32767) {
        lwz(R1, static_cast<int16_t>(Offset), STATE);
        lwz(R2, static_cast<int16_t>(Offset + 4), STATE);
      } else {
        LoadConstant(TMP1, static_cast<uint32_t>(Offset));
        lwzx(R1, STATE, TMP1);
        addi(TMP1, TMP1, 4);
        lwzx(R2, STATE, TMP1);
      }
      break;
    case 8:
      if (Offset >= -32768 && Offset + 8 <= 32764 && (Offset & 3) == 0) {
        ld(R1, static_cast<int16_t>(Offset), STATE);
        ld(R2, static_cast<int16_t>(Offset + 8), STATE);
      } else {
        LoadConstant(TMP1, static_cast<uint32_t>(Offset));
        ldx(R1, STATE, TMP1);
        addi(TMP1, TMP1, 8);
        ldx(R2, STATE, TMP1);
      }
      break;
    default: break;
    }
  }
}

DEF_OP(StoreContext) {
  auto Op    = IROp->C<IR::IROp_StoreContext>();
  int32_t Offset = static_cast<int32_t>(Op->Offset);

  // Dispatch on Op->Class — see StoreContextPair note. IsFPR(Value) reads the
  // value-node's PhysicalRegister byte which is uninitialised for InlineConstant
  // operands and intermittently misroutes a GPR-class store into the FPR path.
  if (Op->Class == IR::RegClass::FPR || Op->Class == IR::RegClass::FPRFixed) {
    auto VSrc = GetVReg(Op->Value);
    if (const int Slot = AVXHighBankSlot(CTX, Offset, IR::OpSizeToSize(IROp->Size)); Slot >= 0) {
      xxlor(AVXHighBankReg(Slot), AsVSX(VSrc), AsVSX(VSrc));
      return;
    }
    if (Offset >= -32768 && Offset <= 32767) {
      addi(TMP4, STATE, static_cast<int16_t>(Offset));
    } else {
      LoadConstant(TMP4, static_cast<uint64_t>(static_cast<int64_t>(Offset)));
      add(TMP4, STATE, TMP4);
    }
    StoreFPRSized(VSrc, TMP4, IR::OpSizeToSize(IROp->Size));
    return;
  }

  // IR.json marks StoreContext's Value as "Inline: Zero" — the optimizer may
  // fold a Constant 0 into the operand. GetReg on an inline-constant wrapper
  // walks past Invalid into GeneralRegisters[0] and returns whatever stale
  // value lives in that dynamic RA host reg (= r24 in our x64 RA pool),
  // silently corrupting the context slot. Mirror StoreMem/MemSet: route
  // inline-zero stores through r0 (held at zero by the JIT invariant) and
  // materialise any non-zero inline constant into TMP1.
  GPR GSrc;
  uint64_t ValConst;
  if (IsInlineConstant(Op->Value, &ValConst)) {
    if (ValConst == 0) {
      GSrc = r0;
    } else {
      LoadConstant(TMP1, ValConst);
      GSrc = TMP1;
    }
  } else {
    GSrc = GetReg(Op->Value);
  }
  unsigned BankQw;
  if (const int Slot = AVXHighBankQwordSlot(CTX, Offset, IR::OpSizeToSize(IROp->Size), &BankQw); Slot >= 0) {
    AVXHighBankStoreQword(this, Slot, BankQw, GSrc);
    return;
  }
  switch (IR::OpSizeToSize(IROp->Size)) {
  case 1:
    if (Offset >= -32768 && Offset <= 32767) stb(GSrc, static_cast<int16_t>(Offset), STATE);
    else { LoadConstant(TMP1, static_cast<uint32_t>(Offset)); stbx(GSrc, STATE, TMP1); }
    break;
  case 2:
    if (Offset >= -32768 && Offset <= 32767) sth(GSrc, static_cast<int16_t>(Offset), STATE);
    else { LoadConstant(TMP1, static_cast<uint32_t>(Offset)); sthx(GSrc, STATE, TMP1); }
    break;
  case 4:
    if (Offset >= -32768 && Offset <= 32767) stw(GSrc, static_cast<int16_t>(Offset), STATE);
    else { LoadConstant(TMP1, static_cast<uint32_t>(Offset)); stwx(GSrc, STATE, TMP1); }
    break;
  case 8:
    if (Offset >= -32768 && Offset <= 32764 && (Offset & 3) == 0)
      std(GSrc, static_cast<int16_t>(Offset), STATE);
    else { LoadConstant(TMP1, static_cast<uint32_t>(Offset)); stdx(GSrc, STATE, TMP1); }
    break;
  default:
    LOGMAN_MSG_A_FMT("Unknown context store size: {}", IROp->Size);
    break;
  }
}

DEF_OP(StoreContextPair) {
  auto Op = IROp->C<IR::IROp_StoreContextPair>();
  int32_t Offset = static_cast<int32_t>(Op->Offset);
  int32_t Stride = static_cast<int32_t>(IR::OpSizeToSize(IROp->Size));

  // Dispatch on the IR-declared Class field, NOT IsFPR(Value1). The
  // dispatcher's StoreContextHelper rewrites a 128-bit FPR-zero context
  // store into `StoreContextPair GPR, InlineZero, InlineZero`, but the
  // InlineConstant operand's PhysicalRegister byte is left uninitialised
  // by the IR-builder pool allocator (RA pass explicitly skips InlineConstants).
  // IsFPR(Value1) reads garbage Class bits and intermittently takes the FPR
  // branch, calling StoreFPRSized on a junk vector reg — overwriting the
  // target slot with whatever vector data lives in that physical reg
  // instead of zeroing it. Manifests as "upper-128 of YMM not cleared"
  // for jit_1 vpgather/vgather (the InlineZero slots happen to inherit
  // FPR-class garbage there); other sites get GPR-class garbage and
  // take the correct path.
  if (Op->Class == IR::RegClass::FPR || Op->Class == IR::RegClass::FPRFixed) {
    if (const int Slot = AVXHighBankSlot(CTX, Offset, static_cast<uint32_t>(Stride)); Slot >= 0) {
      const int Slot2 = AVXHighBankSlot(CTX, Offset + Stride, static_cast<uint32_t>(Stride));
      LOGMAN_THROW_A_FMT(Slot2 == Slot + 1, "StoreContextPair straddles the AVX-high bank boundary");
      xxlor(AVXHighBankReg(Slot), AsVSX(GetVReg(Op->Value1)), AsVSX(GetVReg(Op->Value1)));
      xxlor(AVXHighBankReg(Slot2), AsVSX(GetVReg(Op->Value2)), AsVSX(GetVReg(Op->Value2)));
      return;
    }
    if (Offset >= -32768 && Offset <= 32767) {
      addi(TMP4, STATE, static_cast<int16_t>(Offset));
    } else {
      LoadConstant(TMP4, static_cast<uint64_t>(static_cast<int64_t>(Offset)));
      add(TMP4, STATE, TMP4);
    }
    StoreFPRSized(GetVReg(Op->Value1), TMP4, static_cast<uint32_t>(Stride));
    int32_t Offset2 = Offset + Stride;
    if (Offset2 >= -32768 && Offset2 <= 32767) {
      addi(TMP4, STATE, static_cast<int16_t>(Offset2));
    } else {
      LoadConstant(TMP4, static_cast<uint64_t>(static_cast<int64_t>(Offset2)));
      add(TMP4, STATE, TMP4);
    }
    StoreFPRSized(GetVReg(Op->Value2), TMP4, static_cast<uint32_t>(Stride));
  } else {
    // Both Value1 and Value2 are "Inline: Zero" per IR.json. Same trap as
    // StoreContext: GetReg on an inline-zero wrapper returns RA[0]=r24 holding
    // garbage. Funnel inline zeros through r0 and materialise any non-zero
    // inline constant into TMP3/TMP4 (TMP1 is reserved for the offset path
    // below; TMP2 is free).
    auto ResolveSrc = [&](IR::OrderedNodeWrapper Val, GPR Materialise) -> GPR {
      uint64_t C;
      if (IsInlineConstant(Val, &C)) {
        if (C == 0) return r0;
        LoadConstant(Materialise, C);
        return Materialise;
      }
      return GetReg(Val);
    };
    auto R1 = ResolveSrc(Op->Value1, TMP3);
    auto R2 = ResolveSrc(Op->Value2, TMP4);
    // The frontend rewrites 128-bit FPR-zero context stores into exactly this
    // shape (GPR pair, InlineZero) — including for avx_high slots (vzeroupper
    // and VEX.128 upper-clears). Those must hit the bank.
    unsigned Qw1, Qw2;
    if (const int S1 = AVXHighBankQwordSlot(CTX, Offset, static_cast<uint32_t>(Stride), &Qw1); S1 >= 0) {
      const int S2 = AVXHighBankQwordSlot(CTX, Offset + Stride, static_cast<uint32_t>(Stride), &Qw2);
      LOGMAN_THROW_A_FMT(S2 >= 0, "StoreContextPair half-in-range on avx_high");
      if (R1.idx == r0.idx && R2.idx == r0.idx && S2 == S1) {
        // Whole-slot zero: single xxlxor instead of two merges.
        xxlxor(AVXHighBankReg(S1), AVXHighBankReg(S1), AVXHighBankReg(S1));
      } else {
        AVXHighBankStoreQword(this, S1, Qw1, R1);
        AVXHighBankStoreQword(this, S2, Qw2, R2);
      }
      return;
    }
    switch (Stride) {
    case 4:
      if (Offset >= -32768 && Offset + 4 <= 32767) {
        stw(R1, static_cast<int16_t>(Offset), STATE);
        stw(R2, static_cast<int16_t>(Offset + 4), STATE);
      } else {
        LoadConstant(TMP1, static_cast<uint32_t>(Offset));
        stwx(R1, STATE, TMP1);
        addi(TMP1, TMP1, 4);
        stwx(R2, STATE, TMP1);
      }
      break;
    case 8:
      if (Offset >= -32768 && Offset + 8 <= 32764 && (Offset & 3) == 0) {
        std(R1, static_cast<int16_t>(Offset), STATE);
        std(R2, static_cast<int16_t>(Offset + 8), STATE);
      } else {
        LoadConstant(TMP1, static_cast<uint32_t>(Offset));
        stdx(R1, STATE, TMP1);
        addi(TMP1, TMP1, 8);
        stdx(R2, STATE, TMP1);
      }
      break;
    default: break;
    }
  }
}

// Out = BaseOffset + Idx * Stride, the context-relative displacement shared by
// Load/StoreContextIndexed. Stride is a register-array element size, so in
// practice always a power of two (8 for GPRs, 16 for XMM), and BaseOffset is a
// CpuStateFrame field offset that comfortably fits addi's signed 16-bit
// immediate. That collapses two LoadConstants, a mulld and an add into a shift
// and an addi -- and leaves TMP1/TMP2 untouched. FormContextAddress below is
// the existing precedent for the shift. Anything that does not fit keeps the
// general multiply.
static void FormIndexedContextOffset(PPC64JITCore* j, GPR Out, GPR Idx, uint32_t Stride, uint32_t BaseOffset) {
  const bool Pow2 = Stride != 0 && (Stride & (Stride - 1)) == 0;
  if (Pow2 && BaseOffset <= 32767) {
    if (Stride == 1) {
      if (BaseOffset != 0) {
        j->addi(Out, Idx, static_cast<int16_t>(BaseOffset));
      } else if (Out != Idx) {
        j->mr(Out, Idx);
      }
    } else {
      j->sldi(Out, Idx, static_cast<uint32_t>(__builtin_ctz(Stride)));
      if (BaseOffset != 0) {
        j->addi(Out, Out, static_cast<int16_t>(BaseOffset));
      }
    }
    return;
  }
  j->LoadConstant(TMP1, static_cast<uint32_t>(BaseOffset));
  j->LoadConstant(TMP2, static_cast<uint64_t>(Stride));
  j->mulld(Out, Idx, TMP2);
  j->add(Out, Out, TMP1);
}

DEF_OP(LoadContextIndexed) {
  auto Op = IROp->C<IR::IROp_LoadContextIndexed>();
  auto Idx = GetReg(Op->Index);
  // EA = STATE + BaseOffset + Idx * Stride. Compute into TMP3.
  FormIndexedContextOffset(this, TMP3, Idx, Op->Stride, Op->BaseOffset);
  if (Op->Class == IR::RegClass::FPR) {
    // Vector / XMM context load (e.g. fxsave/fxrstor stride-16 dispatch).
    // EA goes through STATE + TMP3; LoadFPRSized expects a single GPR EA.
    add(TMP4, STATE, TMP3);
    LoadFPRSized(GetVReg(Node), TMP4, IR::OpSizeToSize(IROp->Size));
    return;
  }
  auto Dst = GetReg(Node);
  switch (IR::OpSizeToSize(IROp->Size)) {
  case 1: lbzx(Dst, STATE, TMP3); break;
  case 2: lhzx(Dst, STATE, TMP3); break;
  case 4: lwzx(Dst, STATE, TMP3); break;
  case 8: ldx(Dst, STATE, TMP3);  break;
  default: LOGMAN_MSG_A_FMT("Unhandled LoadContextIndexed GPR size: {}", IROp->Size); break;
  }
}

DEF_OP(StoreContextIndexed) {
  auto Op  = IROp->C<IR::IROp_StoreContextIndexed>();
  auto Idx = GetReg(Op->Index);
  FormIndexedContextOffset(this, TMP3, Idx, Op->Stride, Op->BaseOffset);
  if (Op->Class == IR::RegClass::FPR) {
    add(TMP4, STATE, TMP3);
    StoreFPRSized(GetVReg(Op->Value), TMP4, IR::OpSizeToSize(IROp->Size));
    return;
  }
  auto Src = GetReg(Op->Value);
  switch (IR::OpSizeToSize(IROp->Size)) {
  case 1: stbx(Src, STATE, TMP3); break;
  case 2: sthx(Src, STATE, TMP3); break;
  case 4: stwx(Src, STATE, TMP3); break;
  case 8: stdx(Src, STATE, TMP3); break;
  default: LOGMAN_MSG_A_FMT("Unhandled StoreContextIndexed GPR size: {}", IROp->Size); break;
  }
}

DEF_OP(FormContextAddress) {
  auto Op   = IROp->C<IR::IROp_FormContextAddress>();
  auto Dst  = GetReg(Node);
  auto Idx  = GetReg(Op->Index);
  // Dst = STATE + Idx * Stride  (Stride is a power of 2)
  if (Op->Stride == 1) {
    add(Dst, STATE, Idx);
  } else {
    sldi(TMP1, Idx, __builtin_ctz(Op->Stride));
    add(Dst, STATE, TMP1);
  }
}

// =========================================================================
// Spill/Fill registers (JIT register allocator support)
// =========================================================================

DEF_OP(SpillRegister) {
  auto Op  = IROp->C<IR::IROp_SpillRegister>();
  auto Src = Op->Value;
  int32_t SlotOffset = SpillOffset(Op->Slot);

  if (IsFPR(Src)) {
    auto VSrc = GetVReg(Src);
    if (CTX->HostFeatures.SupportsISA30 && (SlotOffset & 0xF) == 0 &&
        SlotOffset >= -32768 && SlotOffset <= 32752) {
      stxv(VSrc, static_cast<int16_t>(SlotOffset), r1);
    } else if (CTX->HostFeatures.SupportsISA31 && FitsSigned34(SlotOffset)) {
      pstxv(VSrc, SlotOffset, r1);
    } else {
      LoadConstant(TMP1, static_cast<uint64_t>(static_cast<int64_t>(SlotOffset)));
      stvx(VSrc, r1, TMP1);
    }
  } else {
    auto GSrc = GetReg(Src);
    switch (IR::OpSizeToSize(IROp->Size)) {
    case 1: stb(GSrc, static_cast<int16_t>(SlotOffset), r1); break;
    case 2: sth(GSrc, static_cast<int16_t>(SlotOffset), r1); break;
    case 4: stw(GSrc, static_cast<int16_t>(SlotOffset), r1); break;
    case 8:
      if ((SlotOffset & 3) == 0 && SlotOffset >= -32768 && SlotOffset <= 32764) {
        std(GSrc, static_cast<int16_t>(SlotOffset), r1);
      } else if (CTX->HostFeatures.SupportsISA31 && FitsSigned34(SlotOffset)) {
        pstd(GSrc, SlotOffset, r1);
      } else {
        LoadConstant(TMP1, static_cast<uint64_t>(static_cast<int64_t>(SlotOffset)));
        stdx(GSrc, r1, TMP1);
      }
      break;
    default: break;
    }
  }
}

DEF_OP(FillRegister) {
  auto Op     = IROp->C<IR::IROp_FillRegister>();
  auto DstRef = Node;
  int32_t SlotOffset = SpillOffset(Op->Slot);

  if (IsFPR(DstRef)) {
    auto VDst = GetVReg(DstRef);
    if (CTX->HostFeatures.SupportsISA30 && (SlotOffset & 0xF) == 0 &&
        SlotOffset >= -32768 && SlotOffset <= 32752) {
      lxv(VDst, static_cast<int16_t>(SlotOffset), r1);
    } else if (CTX->HostFeatures.SupportsISA31 && FitsSigned34(SlotOffset)) {
      plxv(VDst, SlotOffset, r1);
    } else {
      LoadConstant(TMP1, static_cast<uint64_t>(static_cast<int64_t>(SlotOffset)));
      lvx(VDst, r1, TMP1);
    }
  } else {
    auto GDst = GetReg(DstRef);
    switch (IR::OpSizeToSize(IROp->Size)) {
    case 1: lbz(GDst, static_cast<int16_t>(SlotOffset), r1); break;
    case 2: lhz(GDst, static_cast<int16_t>(SlotOffset), r1); break;
    case 4: lwz(GDst, static_cast<int16_t>(SlotOffset), r1); break;
    case 8:
      if ((SlotOffset & 3) == 0 && SlotOffset >= -32768 && SlotOffset <= 32764) {
        ld(GDst, static_cast<int16_t>(SlotOffset), r1);
      } else if (CTX->HostFeatures.SupportsISA31 && FitsSigned34(SlotOffset)) {
        pld(GDst, SlotOffset, r1);
      } else {
        LoadConstant(TMP1, static_cast<uint64_t>(static_cast<int64_t>(SlotOffset)));
        ldx(GDst, r1, TMP1);
      }
      break;
    default: break;
    }
  }
}

// PPC64LE-only fused byte-reversed memory ops — the MOVBE lowering.
// EA = (Addr|0) + r0; Addr sits in the RA slot where 0 would mean literal
// zero, but GetReg can never hand back r0 (it is not in any allocation
// pool), and r0 == 0 is the backend invariant for RB. Op->TSO carries the
// frontend's IsTSOEnabled(GPR) decision for this access; the barriers must
// mirror LoadMemTSO (acquire: lwsync AFTER the load) and StoreMemTSO
// (release: lwsync BEFORE the store) exactly.
DEF_OP(LoadMemRev) {
  auto Op = IROp->C<IR::IROp_LoadMemRev>();
  auto Dst = GetReg(Node);
  auto Addr = GetReg(Op->Addr);
  switch (IROp->Size) {
  case IR::OpSize::i16Bit: lhbrx(Dst, Addr, r0); break;
  case IR::OpSize::i32Bit: lwbrx(Dst, Addr, r0); break;
  case IR::OpSize::i64Bit: ldbrx(Dst, Addr, r0); break;
  default: LOGMAN_MSG_A_FMT("LoadMemRev: unsupported size {}", IROp->Size); break;
  }
  if (Op->TSO) {
    lwsync();
  }
}

// ---------------------------------------------------------------------------
// Guest memory table (Context::SetGuestMemoryTable): entry -> host offset
// ---------------------------------------------------------------------------
//
// GuestTableOffset: Dst = Entry with bit 0 cleared, plus 2^62 when the entry's
// bit 0 is set and the bytes [0, Extent] from Addr leave Addr's 4 KiB page.
//
// The crossing half depends only on the guest address, so it is decided by a
// compare and a branch that resolve while the entry is still being loaded, and
// the path from the entry to the host address is this op's `rldicr` and the
// frontend's add. Before this op the frontend spelled the same thing as ALU
// ops behind the table load (and, shift, and-with-entry, shift, mask, two
// adds), four of them in a row on that path.
//
// CR7 is the backend's scratch field: nothing carries a value in it from one
// IR op to the next (ChainCompare's consumer is the CondJump right behind it).
// CR0 and XER hold the guest's NZCV and are not touched; cmpldi with BF=7
// writes CR7 alone, and the rotates are Rc=0.
//
// The cold arm does not rely on the entry's bits 1..11 being zero: it takes
// bit 0 alone to bit 62.
DEF_OP(GuestTableOffset) {
  const auto Op = IROp->C<IR::IROp_GuestTableOffset>();
  const auto Dst = GetReg(Node);
  const auto Entry = GetReg(Op->Entry);
  if (Op->Extent < 1 || Op->Extent > 4095) [[unlikely]] {
    ERROR_AND_DIE_FMT("GuestTableOffset: extent {} out of range", Op->Extent);
  }

  rldicl(TMP1, GetReg(Op->Addr), 0, 52);                       // offset in the 4 KiB page
  cmpldi(cr(7), TMP1, static_cast<uint16_t>(0x1000 - Op->Extent));

  auto& Stub = TableCrossStubs.emplace_back();
  Stub.SiteOffset = GetOffset();
  Stub.Dst = Dst;
  Stub.Source = Entry;
  bc(PPC64Emitter::Cond {4, 28}, &Stub.Entry);                 // bge cr7: offset + Extent >= 0x1000
  rldicr(Dst, Entry, 0, 62);                                   // Entry & ~1
  Bind(&Stub.Join);
}

// GuestTableReuse: Dst = Value, plus 2^62 when the bytes [0, Extent] from the
// guest address Addr + Bias leave that address's page and the page's table
// entry has bit 0 set. For an access that goes through an entry looked up
// earlier in the block (IRBuilder::GuestMemoryAddress): Addr + Bias is the
// address that entry was looked up for, Extent reaches this access's last byte.
//
// The hot path tests Addr's own page offset, with Bias folded into the limit
// when it is not negative, so it is three instructions and reads nothing but
// the guest register: offset(Addr) + Bias + Extent < 0x1000 means Addr, the
// entry's address and the last byte are all in one page. Anything else goes
// out of line, where the test is made exactly (the entry's address may be in
// the page after Addr's, and then the bytes may still all be in it) and, if
// they do leave the page, the entry is read from the table again for its flag.
// Reading it again is what lets the frontend keep one value alive per group
// instead of two; a table changed in between is the same race the lookup had.
DEF_OP(GuestTableReuse) {
  const auto Op = IROp->C<IR::IROp_GuestTableReuse>();
  const auto Dst = GetReg(Node);
  const auto Value = GetReg(Op->Value);
  const auto Addr = GetReg(Op->Addr);
  const int32_t Bias = Op->Bias;
  if (Op->Extent < 1 || Op->Extent > 4095 || Bias < -32768 || Bias + Op->Extent > 4095) [[unlikely]] {
    ERROR_AND_DIE_FMT("GuestTableReuse: extent {} bias {} out of range", Op->Extent, Bias);
  }
  // addi with RA = r0 adds to literal zero; an allocator register is never r0.
  if (Addr == r0) [[unlikely]] {
    ERROR_AND_DIE_FMT("GuestTableReuse: address register must not be r0");
  }

  rldicl(TMP1, Addr, 0, 52);
  if (Bias < 0) {
    // Below Addr: a page offset smaller than -Bias means the entry's address is in the page
    // before Addr's, which the unsigned compare sends out of line with everything else.
    addi(TMP1, TMP1, static_cast<int16_t>(Bias));
    cmpldi(cr(7), TMP1, static_cast<uint16_t>(0x1000 - Op->Extent));
  } else {
    cmpldi(cr(7), TMP1, static_cast<uint16_t>(0x1000 - Op->Extent - Bias));
  }

  // Positive control for the embedding probes (core_tablerules_probe reuse-notest): the test is
  // emitted and its branch is not, so an access that reuses an entry is never made to fault.
  // The probe must then read the wrong bytes, which is how we know the test is what it rests on.
  static const bool NoTest = getenv("POWERARM_TABLEREUSE_NOTEST") != nullptr;
  if (NoTest) {
    if (Dst != Value) {
      mr(Dst, Value);
    }
    return;
  }

  auto& Stub = TableCrossStubs.emplace_back();
  Stub.SiteOffset = GetOffset();
  Stub.Reuse = true;
  Stub.Dst = Dst;
  Stub.Source = Value;
  Stub.Addr = Addr;
  Stub.Bias = Bias;
  Stub.Extent = Op->Extent;
  Stub.IndexBits = Op->IndexBits;
  Stub.Table = Op->Table;
  bc(PPC64Emitter::Cond {4, 28}, &Stub.Entry);                 // bge cr7
  if (Dst != Value) {
    mr(Dst, Value);
  }
  Bind(&Stub.Join);
}

void PPC64JITCore::EmitTableCrossStubs(bool BranchOver) {
  if (TableCrossStubs.empty()) {
    return;
  }

  PPC64Emitter::Label Over {};
  if (BranchOver) {
    b(&Over);
  }
  for (auto& S : TableCrossStubs) {
    if (GetOffset() - S.SiteOffset > 32764) {
      // Cannot happen while kTableCrossStubFlushCount holds (see JITClass.h); checked, not assumed.
      ERROR_AND_DIE_FMT("PPC64 JIT: guest table crossing branch at +{:#x} cannot reach its stub at +{:#x}", S.SiteOffset, GetOffset());
    }
    Bind(&S.Entry);
    if (!S.Reuse) {
      rldicl(TMP1, S.Source, 0, 63);                           // the flag, bit 0 alone
      sldi(TMP1, TMP1, 62);
      rldicr(S.Dst, S.Source, 0, 62);                          // reads the entry last: Dst may be its register
      add(S.Dst, S.Dst, TMP1);
      b(&S.Join);
      continue;
    }
    // Every read of Addr and Source comes before the write of Dst, which may be either.
    PPC64Emitter::Label Poison {};
    if (S.Bias != 0) {
      addi(TMP1, S.Addr, static_cast<int16_t>(S.Bias));        // the address the entry belongs to
    } else {
      mr(TMP1, S.Addr);
    }
    rldicl(TMP2, TMP1, 0, 52);
    cmpldi(cr(7), TMP2, static_cast<uint16_t>(0x1000 - S.Extent));
    bc(PPC64Emitter::Cond {4, 28}, &Poison);                   // bge cr7: the bytes do leave its page
    if (S.Dst != S.Source) {
      mr(S.Dst, S.Source);
    }
    b(&S.Join);
    Bind(&Poison);
    rldicl(TMP1, TMP1, 52, 64 - S.IndexBits);                  // the lookup again, for the flag
    sldi(TMP1, TMP1, 3);
    LoadConstant(TMP2, S.Table);
    ldx(TMP1, TMP2, TMP1);
    rldicl(TMP1, TMP1, 0, 63);
    sldi(TMP1, TMP1, 62);
    add(S.Dst, S.Source, TMP1);
    b(&S.Join);
  }
  TableCrossStubs.clear();
  if (BranchOver) {
    Bind(&Over);
  }
}

PPC64JITCore::GuestStoreStub* PPC64JITCore::BeginGuestStoreCheck(PPC64Emitter::GPR Host) {
  auto& Stub = GuestStoreStubs.emplace_back();
  Stub.Host = Host;
  // Host >> Bits is the same number for every address of the region and for no other address.
  srdi(TMP1, Host, CTX->GuestStoreTrapBits);
  cmpldi(cr(7), TMP1, static_cast<uint16_t>(CTX->GuestStoreTrapBase >> CTX->GuestStoreTrapBits));
  Stub.SiteOffset = GetOffset();
  bc(PPC64Emitter::Cond {12, 30}, &Stub.Entry);                // beq cr7
  Bind(&Stub.Retry);
  return &Stub;
}

void PPC64JITCore::EmitGuestStoreStubs(bool BranchOver) {
  if (GuestStoreStubs.empty()) {
    return;
  }

  PPC64Emitter::Label Over {};
  if (BranchOver) {
    b(&Over);
  }
  for (auto& S : GuestStoreStubs) {
    if (GetOffset() - S.SiteOffset > 32764) {
      // Cannot happen while kGuestStoreStubFlushCount holds (see JITClass.h); checked, not assumed.
      ERROR_AND_DIE_FMT("PPC64 JIT: guest store check at +{:#x} cannot reach its stub at +{:#x}", S.SiteOffset, GetOffset());
    }
    Bind(&S.Entry);
    uint32_t SizeFlags = S.Size;
    switch (S.Kind) {
    case GuestStoreStub::ValueKind::Vector:
      // The bytes the store would have written, written to the frame's scratch instead, by the
      // same code. The address is in TMP4, which those helpers leave alone.
      addi(TMP4, STATE, static_cast<int16_t>(offsetof(FEXCore::Core::CpuStateFrame, JITScratch)));
      if (S.Size == 16) {
        StoreUnalignedV128(S.Vector, TMP4);
      } else {
        StoreFPRSized(S.Vector, TMP4, S.Size);
      }
      SizeFlags |= 0x100;
      break;
    case GuestStoreStub::ValueKind::Constant: LoadConstant(TMP2, S.Constant); break;
    case GuestStoreStub::ValueKind::Register: mr(TMP2, S.Value); break;
    }
    mr(TMP1, S.Host);
    li(TMP3, static_cast<int16_t>(SizeFlags));
    mflr(TMP4);
    ld(r0, static_cast<int16_t>(offsetof(FEXCore::Core::CpuStateFrame, Pointers.GuestStoreThunk)), STATE);
    mtctr(r0);
    bctrl();                                                   // returns with r0 = 0 again
    mtlr(TMP2);                                                // the thunk hands the block's LR back
    bc(PPC64Emitter::Cond {4, 30}, &S.Join);                   // bne cr7: the embedder made the store
    b(&S.Retry);
  }
  GuestStoreStubs.clear();
  if (BranchOver) {
    Bind(&Over);
  }
}

DEF_OP(StoreMemRev) {
  auto Op = IROp->C<IR::IROp_StoreMemRev>();
  auto Addr = GetReg(Op->Addr);
  auto Value = GetReg(Op->Value);
  if (Op->TSO) {
    lwsync();
  }
  switch (IROp->Size) {
  case IR::OpSize::i16Bit: sthbrx(Value, Addr, r0); break;
  case IR::OpSize::i32Bit: stwbrx(Value, Addr, r0); break;
  case IR::OpSize::i64Bit: stdbrx(Value, Addr, r0); break;
  default: LOGMAN_MSG_A_FMT("StoreMemRev: unsupported size {}", IROp->Size); break;
  }
}

// =========================================================================
// Static register save/restore (LoadRegister / StoreRegister)
// =========================================================================

DEF_OP(LoadRegister) {
  auto Op = IROp->C<IR::IROp_LoadRegister>();
  if (Op->Class == IR::RegClass::FPR) {
    auto Dst = GetVSXReg(Node);
    auto Src = GetSRAVSXReg(Op->Reg);
    if (Dst.idx != Src.idx) xxlor(Dst, Src, Src);
  } else {
    auto Dst = GetReg(Node);
    auto Src = StaticRegisters[Op->Reg];
    if (Dst != Src) mr(Dst, Src);
  }
}

DEF_OP(StoreRegister) {
  auto Op = IROp->C<IR::IROp_StoreRegister>();
  const auto Reg = IR::PhysicalRegister(Node);
  const auto RegClass = Reg.AsRegClass();
  if (RegClass == IR::RegClass::FPRFixed) {
    auto Dst = GetVSXReg(Reg);
    auto Src = GetVSXReg(Op->Value);
    if (Dst.idx != Src.idx) xxlor(Dst, Src, Src);
  } else {
    auto Dst = GetReg(Reg);
    auto Src = GetReg(Op->Value);
    if (Dst != Src) mr(Dst, Src);
  }
}

// =========================================================================
// Memory load/store (guest address)
// =========================================================================

// -------------------------------------------------------------------------
// Effective-address form selection for GPR load/store
// -------------------------------------------------------------------------
//
// EA = Base + Disp (D/DS-form) or EA = Base + Index (X-form); exactly one of
// the two is live. ComputeAddress collapses both into a single register, which
// costs an addi/add per access and then wastes the X-form's RB operand on r0.
// Keeping the shape lets the memory instruction absorb it.
//
// GetReg/IsInlineConstant are PPC64JITCore members, so the DEF_OP bodies do the
// operand extraction and these file-local helpers only emit — the change stays
// inside this translation unit.
struct MemAddrForm {
  GPR Base;
  GPR Index;      // meaningful only when HasIndex
  int64_t Disp;   // meaningful only when !HasIndex
  bool HasIndex;
};

// Offset operand as the caller sees it. Valid=false means "no offset operand".
struct MemOffsetOperand {
  bool Valid;
  bool IsConst;
  uint64_t Const;
  GPR Reg;        // meaningful only when Valid && !IsConst
  IR::MemOffsetType Type;
  uint8_t Scale;
};

// Scratch contract: writes TMP3 only, and only when the offset needs extension,
// scaling, or a wide-constant materialization. Matches ComputeAddress's old
// contract so callers' TMP assumptions are unchanged.
//
// ISA30 selects extswsli for a scaled SXTW offset; ISA31 keeps 34-bit signed
// displacements in Disp so D/DS/8ls/MLS forms and paddi can absorb them directly.
// The A64 frontend's register-offset loads and stores (`ldr w0, [x1, w2,
// sxtw #2]` and friends) are what feed the UXTW/SXTW arms -- before them only
// x86 reached this function, and x86 only ever asks for SXTX.
template<typename Emit>
static MemAddrForm MakeAddrForm(Emit& E, GPR Base, const MemOffsetOperand& Off, bool ISA30) {
  MemAddrForm A {Base, Base, 0, false};
  if (!Off.Valid) {
    return A;
  }
  if (Off.IsConst) {
    const int64_t sOff = static_cast<int64_t>(Off.Const) * Off.Scale;
    if ((sOff >= -32768 && sOff <= 32767) ||
        (E.HostSupportsISA31() && PPC64Emitter::Emitter::FitsSigned34(sOff))) {
      A.Disp = sOff;
      return A;
    }
    // Wider than any D/DS/MLS displacement: materialize and hand it to the X-form's
    // RB rather than folding it into Base with a separate add.
    E.LoadConstant(TMP3, static_cast<uint64_t>(sOff));
    A.Index = TMP3;
    A.HasIndex = true;
    return A;
  }
  GPR OffReg = Off.Reg;
  const uint32_t Shift = Off.Scale > 1 ? static_cast<uint32_t>(__builtin_ctz(Off.Scale)) : 0;
  if (Off.Type == IR::MemOffsetType::UXTW) {
    // rldic RA,RS,SH,MB is ROTL64(RS,SH) & MASK(MB, 63-SH). Taking MB = 32-SH
    // keeps exactly the rotated low word, i.e. RA = (uint32_t)RS << SH -- the
    // zero-extend AND the scale in one base-ISA instruction. SH <= 3 here, so
    // MB is always in range. At SH = 0 it degenerates to the rldicl this
    // replaces.
    E.rldic(TMP3, OffReg, Shift, 32 - Shift);
    A.Index = TMP3;
    A.HasIndex = true;
    return A;
  }
  if (Off.Type == IR::MemOffsetType::SXTW) {
    if (Shift == 0) {
      E.extsw(TMP3, OffReg);
    } else if (ISA30) {
      E.extswsli(TMP3, OffReg, Shift);
    } else {
      E.extsw(TMP3, OffReg);
      E.sldi(TMP3, TMP3, Shift);
    }
    A.Index = TMP3;
    A.HasIndex = true;
    return A;
  }
  // SXTX / UXTX: the index is the whole 64-bit register, scaled if asked.
  if (Shift) {
    E.sldi(TMP3, OffReg, Shift);
    OffReg = TMP3;
  }
  A.Index = OffReg;
  A.HasIndex = true;
  return A;
}

// Collapse to a single register. FPR/vector paths and any caller that needs an
// address register (rather than an addressing mode) go through this; it emits
// exactly what ComputeAddress used to, including landing in TMP3.
template<typename Emit>
static GPR MaterializeAddr(Emit& E, const MemAddrForm& A) {
  if (A.HasIndex) {
    E.add(TMP3, A.Base, A.Index);
    return TMP3;
  }
  if (A.Disp == 0) {
    return A.Base;
  }
  if (A.Disp >= -32768 && A.Disp <= 32767) {
    E.addi(TMP3, A.Base, static_cast<int16_t>(A.Disp));
    return TMP3;
  }
  if (E.HostSupportsISA31() && PPC64Emitter::Emitter::FitsSigned34(A.Disp)) {
    E.paddi(TMP3, A.Base, A.Disp);
    return TMP3;
  }
  E.LoadConstant(TMP3, static_cast<uint64_t>(A.Disp));
  E.add(TMP3, A.Base, TMP3);
  return TMP3;
}

// D-form is usable when there is no register index and the displacement fits.
// ld/std/lwa are DS-form: the low two displacement bits are the extended opcode,
// so the displacement must be a multiple of 4. Everything else is plain D-form
// and takes any signed 16-bit value.
static bool CanUseDForm(const MemAddrForm& A, IR::OpSize Size) {
  if (A.HasIndex) {
    return false;
  }
  if (A.Disp < -32768 || A.Disp > 32767) {
    return false;
  }
  if (Size == IR::OpSize::i64Bit && (A.Disp & 3) != 0) {
    return false;
  }
  return true;
}

// ISA 3.1 prefixed MLS/8ls forms take any signed 34-bit byte displacement
// (including non-4-byte-aligned 64-bit displacements that DS-form ld/std reject).
template<typename Emit>
static bool CanUsePForm(const Emit& E, const MemAddrForm& A) {
  return !A.HasIndex && E.HostSupportsISA31() && PPC64Emitter::Emitter::FitsSigned34(A.Disp);
}

// rA=0 in D/DS-form encodes the literal value zero, not r0's contents, so a
// base of r0 would silently become an absolute address. TMPs are r3-r6 and both
// RA pools start at r7, so this cannot happen — assert rather than assume.
static void AssertNonZeroBase(const MemAddrForm& A) {
  if (A.Base == r0) [[unlikely]] {
    ERROR_AND_DIE_FMT("PPC64 D-form base register must not be r0");
  }
}

// A displacement that no D/DS/MLS-form can hold must move into the X-form's RB;
// the X-form has no displacement field, so leaving it in the form would drop it
// silently. That is not hypothetical: `mov rbx, qword [data+2]` folds a
// displacement of 2, which DS-form ld cannot encode on pre-3.1 hosts.
template<typename Emit>
static MemAddrForm LegalizeForm(Emit& E, const MemAddrForm& A, IR::OpSize Size) {
  if (A.HasIndex || CanUseDForm(A, Size) || CanUsePForm(E, A)) {
    return A;
  }
  MemAddrForm R = A;
  E.LoadConstant(TMP3, static_cast<uint64_t>(A.Disp));
  R.Index = TMP3;
  R.HasIndex = true;
  return R;
}

// -------------------------------------------------------------------------
// There is no aligned lvx/stvx tier here any more
// -------------------------------------------------------------------------
//
// It existed for x86: a 128-bit LoadMem/StoreMem whose IR $Align certified a
// 16-byte boundary -- movaps/movapd/movdqa and every legacy-SSE m128 operand,
// i.e. exactly the encodings x86 #GPs on when misaligned -- was emitted as one
// lvx/stvx, which on POWER8 LE byte-reverses the whole quadword and so builds
// byte-for-byte the register image that lxvd2x + xxpermdi costs two
// instructions to build. It also MASKED the effective address to the boundary
// rather than faulting, which is why it carried a kill switch
// (POWERARM_DISABLEALIGNEDVECTORLDST) and a trap (POWERARM_ALIGNTRAP).
//
// Nothing can reach it in this emulator, and the three reasons are checkable
// rather than argued:
//
//   * The A64 frontend passes Align = OpSize::i8Bit at EVERY _LoadMem /
//     _StoreMem site -- all 27 of them, in TranslateLoadStore.cpp,
//     TranslateSIMDLoadStore.cpp and TranslateExclusive.cpp -- and i8Bit (1)
//     certifies nothing. It cannot do otherwise: AArch64 has no alignment
//     requirement to certify. IREmitter's own wrappers default the field to
//     i8Bit too.
//   * There is no other frontend. Interface/Core/ holds A64Frontend and
//     nothing that produces IR from x86; the x86 OpcodeDispatcher is not in
//     this tree.
//   * The tier was already gated on !SupportsISA30 (97b31fa57), because on
//     ISA 3.0 lxv/lxvx make the architecturally-correct path one instruction
//     too, and in the multiple-of-16 displacement shape strictly fewer.
//
// So the FPR 128-bit path is: lxvdsx (splat fusion), then
// Load/StoreUnalignedV128 -- lxv/lxvx on 3.0, lxvd2x + xxpermdi on 2.07, VSX
// on both levels -- and Load/StoreFPRSized below 128 bits. Every arm of all of
// them is VSX-form, which is what lets these four handlers be VSX-clean, and
// the kill switch and the trap went with the tier they instrumented. The
// vkcube history the switch's config entry recorded is in the commit that
// removed it.
//
// If an x86 frontend ever lands here, this comes back as a lowering decision
// of its own; it does not come back by leaving dead code in place.

// MemAddrForm -> the form the 128-bit access instruction consumes. The two
// are the same shape; this only adapts the spelling and keeps the
// displacement/index exclusivity in one place.
template<typename Emit>
static PPC64EmitterBase::V128AddrForm PrepV128Addr(Emit& E, const MemAddrForm& A) {
  return E.PrepareV128Addr(A.Base, A.Index, A.HasIndex, A.HasIndex ? 0 : A.Disp);
}

template<typename Emit>
static void EmitLoadGPR(Emit& E, IR::OpSize Size, GPR Dst, const MemAddrForm& A_) {
  const MemAddrForm A = LegalizeForm(E, A_, Size);
  if (CanUseDForm(A, Size)) {
    AssertNonZeroBase(A);
    const int16_t D = static_cast<int16_t>(A.Disp);
    switch (Size) {
    case IR::OpSize::i8Bit:  E.lbz(Dst, D, A.Base); break;
    case IR::OpSize::i16Bit: E.lhz(Dst, D, A.Base); break;
    case IR::OpSize::i32Bit: E.lwz(Dst, D, A.Base); break;
    case IR::OpSize::i64Bit: E.ld(Dst, D, A.Base);  break;
    default: break;
    }
    return;
  }
  if (CanUsePForm(E, A)) {
    AssertNonZeroBase(A);
    switch (Size) {
    case IR::OpSize::i8Bit:  E.plbz(Dst, A.Disp, A.Base); break;
    case IR::OpSize::i16Bit: E.plhz(Dst, A.Disp, A.Base); break;
    case IR::OpSize::i32Bit: E.plwz(Dst, A.Disp, A.Base); break;
    case IR::OpSize::i64Bit: E.pld(Dst, A.Disp, A.Base);  break;
    default: break;
    }
    return;
  }
  // X-form base+index. When there is no index the old shape's r0 stand-in is
  // still correct (r0 in RB reads GPR0's contents, and the backend holds r0==0).
  const GPR Index = A.HasIndex ? A.Index : r0;
  switch (Size) {
  case IR::OpSize::i8Bit:  E.lbzx(Dst, A.Base, Index); break;
  case IR::OpSize::i16Bit: E.lhzx(Dst, A.Base, Index); break;
  case IR::OpSize::i32Bit: E.lwzx(Dst, A.Base, Index); break;
  case IR::OpSize::i64Bit: E.ldx(Dst, A.Base, Index);  break;
  default: break;
  }
}

template<typename Emit>
static void EmitStoreGPR(Emit& E, IR::OpSize Size, GPR Src, const MemAddrForm& A_) {
  const MemAddrForm A = LegalizeForm(E, A_, Size);
  if (CanUseDForm(A, Size)) {
    AssertNonZeroBase(A);
    const int16_t D = static_cast<int16_t>(A.Disp);
    switch (Size) {
    case IR::OpSize::i8Bit:  E.stb(Src, D, A.Base); break;
    case IR::OpSize::i16Bit: E.sth(Src, D, A.Base); break;
    case IR::OpSize::i32Bit: E.stw(Src, D, A.Base); break;
    case IR::OpSize::i64Bit: E.std(Src, D, A.Base); break;
    default: break;
    }
    return;
  }
  if (CanUsePForm(E, A)) {
    AssertNonZeroBase(A);
    switch (Size) {
    case IR::OpSize::i8Bit:  E.pstb(Src, A.Disp, A.Base); break;
    case IR::OpSize::i16Bit: E.psth(Src, A.Disp, A.Base); break;
    case IR::OpSize::i32Bit: E.pstw(Src, A.Disp, A.Base); break;
    case IR::OpSize::i64Bit: E.pstd(Src, A.Disp, A.Base); break;
    default: break;
    }
    return;
  }
  const GPR Index = A.HasIndex ? A.Index : r0;
  switch (Size) {
  case IR::OpSize::i8Bit:  E.stbx(Src, A.Base, Index); break;
  case IR::OpSize::i16Bit: E.sthx(Src, A.Base, Index); break;
  case IR::OpSize::i32Bit: E.stwx(Src, A.Base, Index); break;
  case IR::OpSize::i64Bit: E.stdx(Src, A.Base, Index); break;
  default: break;
  }
}

// Helper: compute effective address = Base + Offset (immediate or register)
GPR PPC64JITCore::ComputeAddress(GPR Base, IR::OrderedNodeWrapper Offset,
                                  IR::MemOffsetType OffsetType, uint8_t OffsetScale) {
  // EA = Base + Offset (with optional UXTW/SXTW + scale).
  //
  // Historical note: 32-bit guest mode used to mask the final EA to 32 bits to
  // simulate x86 32-bit pointer wraparound. That was wrong — the same code
  // path is used for *host* pointer dereferences (e.g. LoadContextIndexed +
  // LoadMem to walk a 64-bit pointer to the GDT for segment loads). Masking
  // such addresses to 32 bits destroys the host pointer's high bits and
  // segfaults the host on the first segment-register load that hits
  // segment_arrays[]. Guest 32-bit pointer wrap is the dispatcher's
  // responsibility: i32-typed SSA values are already zero-extended when
  // written, so 64-bit Base+Offset arithmetic produces the correct address.
  uint64_t OffC = 0;
  const bool OffValid = !Offset.IsInvalid();
  const bool OffConst = OffValid && IsInlineConstant(Offset, &OffC);
  const MemOffsetOperand Off {OffValid, OffConst, OffC, (OffValid && !OffConst) ? GetReg(Offset) : r0,
                              OffsetType, OffsetScale};
  return MaterializeAddr(*this, MakeAddrForm(*this, Base, Off, CTX->HostFeatures.SupportsISA30));
}

DEF_OP_VSX(LoadMem) {
  auto Op   = IROp->C<IR::IROp_LoadMem>();
  auto Dst  = Node;
  // Op->Addr can be an inline constant per the IR's "Mem" inline form;
  // materialize into TMP4 first if so, otherwise use the SSA reg.
  GPR Addr;
  uint64_t Const;
  if (IsInlineConstant(Op->Addr, &Const)) {
    LoadConstant(TMP4, Const);
    Addr = TMP4;
  } else {
    Addr = GetReg(Op->Addr);
  }
  // Keep the addressing mode rather than collapsing it: the memory instruction
  // absorbs either a displacement (D/DS-form) or a register index (X-form).
  // GetReg/IsInlineConstant are core members, so the extraction is done here and
  // MakeAddrForm only emits.
  uint64_t OffC = 0;
  const bool OffValid = !Op->Offset.IsInvalid();
  const bool OffConst = OffValid && IsInlineConstant(Op->Offset, &OffC);
  const MemOffsetOperand Off {OffValid, OffConst, OffC, (OffValid && !OffConst) ? GetReg(Op->Offset) : r0,
                              Op->OffsetType, Op->OffsetScale};
  const MemAddrForm EAF = MakeAddrForm(*this, Addr, Off, CTX->HostFeatures.SupportsISA30);

  if (Op->Class == IR::RegClass::FPR) {
    // Load-and-splat fusion: CompileCode's pre-pass marked this node iff it
    // is a single-use f64 load whose only consumer is an FMA-family scalar
    // insert (see SplatCandidateLoads). lxvdsx puts the double in BOTH
    // doublewords (1 insn, honors LE per-element — compilers' own idiom for
    // vec_splats(*p)); the consumer skips its splat via SplatFormLoadNodes.
    // Never guest-architectural: single use means no StoreRegister writeback.
    if (IROp->Size == IR::OpSize::i64Bit && IsSplatCandidateLoad(Node)) {
      lxvdsx(GetVSXReg(Dst), MaterializeAddr(*this, EAF), r0);
      MarkSplatFormLoad(Node);
      return;
    }
    // Full-width: the access takes the addressing mode itself (X-form index,
    // or an ISA 3.0 DQ-form displacement) instead of MaterializeAddr
    // collapsing it into one register with an add/addi. This is the path every
    // AArch64 `ldr q` takes -- the frontend never certifies $Align, because
    // AArch64 has no alignment requirement to certify.
    if (IROp->Size == IR::OpSize::i128Bit) {
      LoadUnalignedV128(GetVSXReg(Dst), PrepV128Addr(*this, EAF));
      return;
    }
    // Honour Op->Size so a narrow `ldr b/h/s/d` does not read 16B and clobber
    // upper lanes.
    LoadFPRSized(GetVSXReg(Dst), MaterializeAddr(*this, EAF), IR::OpSizeToSize(IROp->Size));
    return;
  }
  EmitLoadGPR(*this, IROp->Size, GetReg(Dst), EAF);
}

// Materialize Addr + Offset into `scratch`, or return Addr unchanged when
// Offset==0. Used by [Load|Store]MemPair to recompute each pair-half's address
// from a non-clobbered base, since *UnalignedV128 internally trashes TMP1-TMP3.
template<typename Emit>
static GPR ComputeOffsetAddrInto(Emit& E, GPR Addr, int64_t Offset, GPR scratch) {
  if (Offset == 0) return Addr;
  if (Offset >= -32768 && Offset <= 32767) {
    E.addi(scratch, Addr, static_cast<int16_t>(Offset));
  } else if (E.HostSupportsISA31() && PPC64Emitter::Emitter::FitsSigned34(Offset)) {
    E.paddi(scratch, Addr, Offset);
  } else {
    E.LoadConstant(scratch, static_cast<uint64_t>(Offset));
    E.add(scratch, Addr, scratch);
  }
  return scratch;
}

DEF_OP_VSX(LoadMemPair) {
  auto Op   = IROp->C<IR::IROp_LoadMemPair>();
  auto Addr = GetReg(Op->Addr);
  uint32_t Stride = IR::OpSizeToSize(IROp->Size);

  // Op->Offset is u32 in IR.json but conceptually a signed displacement
  // (e.g. `vmovdqu %ymm,-0x20(...)` arrives as 0xffffffe0). Sign-extend.
  const int64_t Offset = static_cast<int32_t>(Op->Offset);

  if (Op->Class == IR::RegClass::GPR) {
    GPR Base = ComputeOffsetAddrInto(*this, Addr, Offset, TMP1);
    auto D1 = GetReg(Op->OutValue1);
    auto D2 = GetReg(Op->OutValue2);
    // D-form: Stride is 1/2/4/8, so the second half's displacement always
    // fits the 16-bit field, and 8 satisfies ld's DS-form 4-byte alignment.
    // The index registers this drops (an li of the stride, plus r0 for the
    // first half) were pure overhead in a sequence Mono runs in every
    // function prologue.
    const int16_t S = static_cast<int16_t>(Stride);
    switch (IROp->Size) {
    case IR::OpSize::i8Bit:  lbz(D1, 0, Base); lbz(D2, S, Base); break;
    case IR::OpSize::i16Bit: lhz(D1, 0, Base); lhz(D2, S, Base); break;
    case IR::OpSize::i32Bit: lwz(D1, 0, Base); lwz(D2, S, Base); break;
    case IR::OpSize::i64Bit: ld (D1, 0, Base); ld (D2, S, Base); break;
    default: break;
    }
  } else {
    // Recompute B2 from Addr after the first call rather than from B1, since
    // LoadFPRSized (like LoadUnalignedV128) clobbers TMP1-TMP3.
    auto D1 = GetVSXReg(Op->OutValue1);
    auto D2 = GetVSXReg(Op->OutValue2);
    if (Stride == 16) {
      // Both halves address off Addr directly: ISA 3.0's DQ-form takes the
      // displacement, so a pair whose offsets are multiples of 16 — which is
      // every AArch64 `ldp q`, since imm7 is scaled by 16 — costs two
      // instructions instead of two addis plus two loads.
      LoadUnalignedV128(D1, PrepareV128Addr(Addr, r0, false, Offset));
      LoadUnalignedV128(D2, PrepareV128Addr(Addr, r0, false, Offset + 16));
      return;
    }
    GPR B1 = ComputeOffsetAddrInto(*this, Addr, Offset, TMP1);
    LoadFPRSized(D1, B1, Stride);
    GPR B2 = ComputeOffsetAddrInto(*this, Addr, Offset + static_cast<int64_t>(Stride), TMP1);
    LoadFPRSized(D2, B2, Stride);
  }
}

DEF_OP_VSX(StoreMem) {
  auto Op   = IROp->C<IR::IROp_StoreMem>();
  GPR Addr;
  uint64_t Const;
  if (IsInlineConstant(Op->Addr, &Const)) {
    LoadConstant(TMP4, Const);
    Addr = TMP4;
  } else {
    Addr = GetReg(Op->Addr);
  }
  uint64_t OffC = 0;
  const bool OffValid = !Op->Offset.IsInvalid();
  const bool OffConst = OffValid && IsInlineConstant(Op->Offset, &OffC);
  const MemOffsetOperand Off {OffValid, OffConst, OffC, (OffValid && !OffConst) ? GetReg(Op->Offset) : r0,
                              Op->OffsetType, Op->OffsetScale};
  // A store the A64 frontend wants tested against the embedder's store trap region
  // (Context::SetGuestStoreTrapRegion; IR::GuestCheckedStoreAlign). The test comes first, so
  // everything from here on is the store as it always was, and the stub's two ways back are
  // "behind it" and "at its start".
  GuestStoreStub* Checked = nullptr;
  if (Op->Align == IR::GuestCheckedStoreAlign && CTX->GuestStoreTrapBits != 0 && !OffValid && Addr != TMP4) {
    Checked = BeginGuestStoreCheck(Addr);
    Checked->Size = static_cast<uint8_t>(IR::OpSizeToSize(IROp->Size));
    uint64_t Value {};
    if (Op->Class == IR::RegClass::FPR) {
      Checked->Kind = GuestStoreStub::ValueKind::Vector;
      Checked->Vector = GetVSXReg(Op->Value);
    } else if (IsInlineConstant(Op->Value, &Value)) {
      Checked->Kind = GuestStoreStub::ValueKind::Constant;
      Checked->Constant = Value;
    } else {
      Checked->Kind = GuestStoreStub::ValueKind::Register;
      Checked->Value = GetReg(Op->Value);
    }
  }
  struct BindJoin {
    PPC64VSXView& JIT;
    GuestStoreStub* Stub;
    ~BindJoin() {
      if (Stub) {
        JIT.Bind(&Stub->Join);
      }
    }
  } Join {*this, Checked};

  const MemAddrForm EAF = MakeAddrForm(*this, Addr, Off, CTX->HostFeatures.SupportsISA30);

  // Dispatch on the explicit RegisterClass field — IsFPR(Op->Value) reads the
  // *node's* class which can disagree with the store's class (e.g. an FPR-class
  // value stored as a GPR-sized chunk). Use the IR-declared class.
  if (Op->Class == IR::RegClass::FPR) {
    // Full-width: the store takes the addressing mode itself. Mirror of the
    // LoadMem arm above.
    if (IROp->Size == IR::OpSize::i128Bit) {
      StoreUnalignedV128(GetVSXReg(Op->Value), PrepV128Addr(*this, EAF));
      return;
    }
    // Honour Op->Size so a narrow `str b/h/s/d` does not write 16B and stomp
    // on adjacent stack slots (e.g. wiping [rsp+8] in __tls_init_tp).
    const auto Size = IR::OpSizeToSize(IROp->Size);

    // Splat-form values (see Passes/ScalarSplatChain.cpp) hold element 0's bits
    // replicated across the register, so doubleword 0 already equals doubleword
    // 1 and StoreFPRSized's xxpermdi(DM=2) staging permute is a no-op. Drop it
    // and issue the scalar-VSX store directly -- the movss store that ends a
    // guest scalar chain becomes one instruction.
    //
    // The accepted element sizes differ per store width and are checked here
    // rather than inherited from the pass: stxsiwx reads word 1 of doubleword
    // 0, which is element 0's word under an f32 splat and the low word of
    // element 0 under an f64 splat; stxsdx reads all of doubleword 0, which is
    // only element 0 under an f64 splat.
    const bool SplatSrc = (Size == 4 && (IsSplatFormValue(Op->Value, IR::OpSize::i32Bit) || IsSplatFormValue(Op->Value, IR::OpSize::i64Bit))) ||
                          (Size == 8 && IsSplatFormValue(Op->Value, IR::OpSize::i64Bit));
    if (SplatSrc) {
      const auto VSrc = GetVSXReg(Op->Value);
      const auto Ea = MaterializeAddr(*this, EAF);
      if (Size == 4) {
        stxsiwx(VSrc, Ea, r0);
      } else {
        stxsdx(VSrc, Ea, r0);
      }
      return;
    }

    StoreFPRSized(GetVSXReg(Op->Value), MaterializeAddr(*this, EAF), Size);
    return;
  }
  // Op->Value may be an inline constant (e.g. `mov [mem], 0`). GetReg on an
  // inline-constant node returns garbage; materialise into r0 (zero) or TMP1.
  GPR GSrc;
  uint64_t ValConst;
  if (IsInlineConstant(Op->Value, &ValConst)) {
    if (ValConst == 0) {
      GSrc = r0;
    } else {
      LoadConstant(TMP1, ValConst);
      GSrc = TMP1;
    }
  } else {
    GSrc = GetReg(Op->Value);
  }
  EmitStoreGPR(*this, IROp->Size, GSrc, EAF);
}

DEF_OP_VSX(StoreMemPair) {
  auto Op   = IROp->C<IR::IROp_StoreMemPair>();
  auto Addr = GetReg(Op->Addr);
  uint32_t Stride = IR::OpSizeToSize(IROp->Size);

  const int64_t Offset = static_cast<int32_t>(Op->Offset);

  if (Op->Class == IR::RegClass::GPR) {
    GPR Base = ComputeOffsetAddrInto(*this, Addr, Offset, TMP1);
    // Value1/Value2 are Inline:"Zero" in IR.json — an inline-zero operand has
    // no RA assignment and plain GetReg reads a stale register byte (same
    // class as the RmifNZCV STC bug). No current producer passes GPR inline
    // zeros here, but the IR contract permits it; map them to r0 (pinned 0).
    auto S1 = GetZeroableReg(Op->Value1);
    auto S2 = GetZeroableReg(Op->Value2);
    // D-form, same reasoning as LoadMemPair.
    const int16_t S = static_cast<int16_t>(Stride);
    switch (IROp->Size) {
    case IR::OpSize::i8Bit:  stb(S1, 0, Base); stb(S2, S, Base); break;
    case IR::OpSize::i16Bit: sth(S1, 0, Base); sth(S2, S, Base); break;
    case IR::OpSize::i32Bit: stw(S1, 0, Base); stw(S2, S, Base); break;
    case IR::OpSize::i64Bit: std(S1, 0, Base); std(S2, S, Base); break;
    default: break;
    }
  } else {
    auto S1 = GetVSXReg(Op->Value1);
    auto S2 = GetVSXReg(Op->Value2);
    if (Stride == 16) {
      // Mirror of LoadMemPair's full-width arm.
      StoreUnalignedV128(S1, PrepareV128Addr(Addr, r0, false, Offset));
      StoreUnalignedV128(S2, PrepareV128Addr(Addr, r0, false, Offset + 16));
      return;
    }
    GPR B1 = ComputeOffsetAddrInto(*this, Addr, Offset, TMP1);
    StoreFPRSized(S1, B1, Stride);
    GPR B2 = ComputeOffsetAddrInto(*this, Addr, Offset + static_cast<int64_t>(Stride), TMP1);
    StoreFPRSized(S2, B2, Stride);
  }
}

// =========================================================================
// TSO (total store order) variants — use barriers on PPC64
// =========================================================================

DEF_OP(LoadMemTSO) {
  auto Op   = IROp->C<IR::IROp_LoadMemTSO>();
  auto Dst  = Node;
  GPR Addr;
  uint64_t Const;
  if (IsInlineConstant(Op->Addr, &Const)) {
    LoadConstant(TMP4, Const);
    Addr = TMP4;
  } else {
    Addr = GetReg(Op->Addr);
  }
  // TSO loads carry the same Offset/OffsetType/OffsetScale fields as plain
  // LoadMem; without folding them in we silently drop the displacement (e.g.
  // the +0x4 in `mov %fs:0x4(%r8), …`), producing a bad effective address.
  uint64_t OffC = 0;
  const bool OffValid = !Op->Offset.IsInvalid();
  const bool OffConst = OffValid && IsInlineConstant(Op->Offset, &OffC);
  const MemOffsetOperand Off {OffValid, OffConst, OffC, (OffValid && !OffConst) ? GetReg(Op->Offset) : r0,
                              Op->OffsetType, Op->OffsetScale};
  const MemAddrForm EAF = MakeAddrForm(*this, Addr, Off, CTX->HostFeatures.SupportsISA30);

  // Acquire barrier: `lwsync` AFTER the load.
  //
  // This is now kept on MODEL grounds. It replaced a self-compare /
  // never-taken-branch / `isync` sequence, which the port originally chose
  // because it is cheaper and because GCC's rs6000 backend and LLVM's PPC
  // backend both emit it for a C++ acquire load. Per-load acquire cost is real —
  // it "cumulatively dominates runtime in libc / pthread tight loops" — so the
  // cheap construct had a real motivation.
  //
  // IT IS NOT A VALID SUBSTITUTE HERE, and an earlier version of this comment
  // was wrong to call it one. [MEASURED, `unittests/MemoryModel/check.sh
  // ctrlisync`]: the ctrl+`isync` mapping is 10 UNSOUND where today's is 6. The
  // four extra are read->write shapes (`WWC012/018`, `IRWIW008/012`) in which
  // the write the acquire load READ FROM must propagate before a later store.
  // That is A-cumulativity; `ppc-checks.cat` builds it only from `(rfe;fence)`
  // with `fence = sync|lwsync|eieio`, and ctrl+`isync` is a ppo relation, not a
  // fence. The local read->write edge is fine — it is the cumulativity that is
  // missing, and `lwsync` is carrying it. The two compilers can take the cheap
  // form because C++ acquire only synchronizes with a *release* store, so its
  // cumulativity arrives from the other side; AArch64's LDAR/LDAPR is
  // other-multi-copy-atomic and promises it unconditionally. The full argument is
  // in `unittests/MemoryModel/ctrlisync.known`. A bare `isync` is not a route
  // either: per 35f48f28b it adds no ordering at all without the dependency.
  //
  // `LockOnlyTSO` also exists in the config for the cost reason, but it is NOT an
  // alternative to getting this right: it is measurably unsound (see the block at
  // the end of this function), and must not be treated as a way to buy back the
  // cost of a barrier here.
  //
  // HONEST STATUS OF THE EVIDENCE, because an earlier version of this comment
  // overstated it twice and the corrections matter more than the conclusion:
  //
  //   * A campaign of ~240 runs appeared to show this change roughly halving a
  //     memory-corruption rate (~30% to 13.3%) in a Mono `mcs` workload. Those
  //     numbers do not survive. Every run in that campaign died early on an
  //     unrelated failure — a missing rootfs library, diagnosed later — so the
  //     whole matrix measured crash behaviour on an error path rather than on
  //     real work. It does not establish that this construct is better, or that
  //     the previous one was defective.
  //   * A 15-run sample of this change once read 0/15, which was luck rather
  //     than a result: at a 13% rate, P(0 in 15) is about 12%.
  //
  // So: no verified defect is fixed here, and no verified regression is
  // introduced. The change stands because it is the more obviously-correct of
  // two correct options, and the performance cost of choosing it is UNMEASURED
  // — SMT was misconfigured for every attempt at a comparable number.
  //
  // What is owed, for whoever picks this up:
  //   1. Re-measure with a workload that actually runs, now that the rootfs
  //      library gap is closed. That decides whether either construct matters.
  //   2. Get a recipe-compliant benchmark (SMT2, node-pinned) for the cost of
  //      `lwsync` per guest load. That number is still worth having — but it can
  //      no longer be spent on the cheap construct, because the premise this item
  //      used to carry ("neither construct affects correctness") is false: see the
  //      model result above. Any replacement has to clear `check.sh` at 6 unsound
  //      or better first, and a cheaper lowering that is still a cumulative fence
  //      is the only shape that can.
  //   3. Do not accept a zero-event run as proof of anything: at these rates 15
  //      trials cannot establish a zero, and 30 only rules out a true rate above
  //      about 10%.
  //
  // `LockOnlyTSO` IS NOT A CANDIDATE ANSWER TO (2). An earlier version of this
  // comment said it "becomes the better lever than either". That was wrong, and
  // the correction is not a matter of taste — it is measured. `FEX_LOCKONLYTSO=1`
  // drops the barrier emitted here from every non-`LOCK` guest load and store,
  // and that produces memory-ordering outcomes x86 forbids:
  //
  //   [MEASURED] AC922, same guest binary, only the env var changed
  //   (powerpc64le-handbook/probes/atomics_litmus.c — the MP shape is the
  //   discriminator; run via atomics_litmus_x86 under FEX):
  //
  //     default            MP  0 / 150000 rounds total (0/30000, 0/60000, 0/60000)
  //     FEX_LOCKONLYTSO=1  MP  659 / 30000, then 12 / 30000, then 51 / 30000
  //
  //   MP is architecturally forbidden on x86 (no store-store or load-load
  //   reordering visible to another processor), so every one of those is a guest-
  //   visible violation of the memory model FEX claims to emulate. The rate swings
  //   ~50x between repetitions, so no particular number means anything; 0/150000
  //   against nonzero-every-time is the result.
  //
  //   powerpc64le-handbook/probes/seqcst_discriminator.c does NOT catch it —
  //   0/60000 both ways [MEASURED] — because `LOCK` operations keep their full
  //   fence. It is exactly the plain loads and stores that lose ordering, which
  //   is why a seq_cst-shaped test passing is not evidence of anything here.
  //
  // It buys roughly 1.6x. It is a knowingly-unsound speed/correctness trade for a
  // single-threaded-ish workload the user is prepared to have corrupt itself, not
  // an engineering answer to barrier cost. Fixing the cost properly means a
  // cheaper *correct* lowering, not deleting the barrier.
  if (Op->Class == IR::RegClass::FPR) {
    if (IROp->Size == IR::OpSize::i128Bit) {
      LoadUnalignedV128(GetVReg(Dst), PrepV128Addr(*this, EAF));
    } else {
      LoadFPRSized(GetVReg(Dst), MaterializeAddr(*this, EAF), IR::OpSizeToSize(IROp->Size));
    }
    lwsync();
    return;
  }

  // X-form fallback puts the address in RA and r0 in RB. Power's literal-zero
  // rule covers RA only, so that reads GPR0's *contents* as the index and
  // depends on an r0==0 invariant. Nothing in this backend writes r0 without
  // restoring it, so the invariant holds — but it is an invariant, not an
  // architectural guarantee. Contrast `PPC64.cpp:222-224`, which puts r0 in RA
  // where the rule genuinely applies. The D/DS-form selection has the mirror
  // constraint on the *base*, checked in AssertNonZeroBase.
  EmitLoadGPR(*this, IROp->Size, GetReg(Dst), EAF);
  // Barrier placement unchanged: acquire is still the lwsync after the load.
  lwsync();
}

DEF_OP(StoreMemTSO) {
  auto Op   = IROp->C<IR::IROp_StoreMemTSO>();
  GPR Addr;
  uint64_t Const;
  if (IsInlineConstant(Op->Addr, &Const)) {
    LoadConstant(TMP4, Const);
    Addr = TMP4;
  } else {
    Addr = GetReg(Op->Addr);
  }
  // Fold in Offset/OffsetType/OffsetScale (mirrors StoreMem). Must happen
  // before the lwsync so the displacement add is also release-ordered with
  // respect to the store; ComputeAddress only does a couple of arithmetic
  // ops on TMP3, no memory ops, so it's safe either side of the barrier.
  uint64_t OffC = 0;
  const bool OffValid = !Op->Offset.IsInvalid();
  const bool OffConst = OffValid && IsInlineConstant(Op->Offset, &OffC);
  const MemOffsetOperand Off {OffValid, OffConst, OffC, (OffValid && !OffConst) ? GetReg(Op->Offset) : r0,
                              Op->OffsetType, Op->OffsetScale};
  const MemAddrForm EAF = MakeAddrForm(*this, Addr, Off, CTX->HostFeatures.SupportsISA30);

  // ---------------------------------------------------------------------
  // Leading-barrier elision (FEX_TSOPAIRELIDE=0 kill switch; prepass in
  // JIT.cpp ComputeTSOPairElision, node set in JITClass.h).
  //
  // Soundness argument. TSO requires exactly {Load->Load, Load->Store,
  // Store->Store} ordering; x86 permits Store->Load reordering, so no barrier
  // is ever needed in that direction. lwsync provides exactly those three
  // orderings across itself for accesses in program order on the executing
  // hart. This store's leading lwsync is therefore redundant precisely when
  // an lwsync has already been emitted since the last memory-access host
  // instruction of any kind — every access before that barrier is ordered
  // before this store by that barrier, and there is no access after it to
  // order. The prepass proves that shape per node: the previous memory-
  // touching IR op in this block is a LoadMemTSO (both of whose legs end
  // with an unconditional trailing lwsync), and every IR op between it and
  // this store is on a whitelist of handlers verified to emit zero memory-
  // access host instructions. This handler's own pre-barrier emission
  // (LoadConstant / MakeAddrForm) is arithmetic-only, preserving the shape.
  //
  // Why the intervening non-memory instructions don't matter: barrier
  // semantics are program-order-relative on the hart; register/CR/XER
  // operations neither participate in nor reorder around storage ordering.
  // Why observers can't tell: no label binds between the load's barrier and
  // this store (IR edges only target block heads, and the whitelisted
  // handlers bind no external labels), so every execution reaching this
  // store executed that lwsync first. If this store faults (SMC tracking,
  // guard pages) or a signal delivers before it retires, the store has not
  // been performed; whenever it is eventually re-executed on this hart the
  // earlier lwsync still orders it after all pre-barrier accesses — lwsync
  // ordering is not consumed by intervening handler/kernel activity (which
  // itself synchronizes via sc/rfid and its own barriers).
  // ---------------------------------------------------------------------
  const bool ElideLeadingBarrier = TSOStoreLeadingBarrierElided(Node);

  if (Op->Class == IR::RegClass::FPR) {
    // Materialize before the barrier so the FPR path's instruction order across
    // the lwsync is exactly what it was; the GPR path now folds the
    // displacement into the store itself and needs no address arithmetic at all.
    //
    // The full-width VSX form's address is decided on this side of the barrier
    // too. PrepareV128Addr emits at most one arithmetic instruction and never a
    // memory access, so the elision prepass's "everything this handler emits
    // before the barrier is arithmetic-only" premise holds for it exactly as it
    // does for MaterializeAddr. Only the access instruction sits after the
    // barrier, and the barrier itself is untouched on every arm.
    const bool FullWidthV128 = IROp->Size == IR::OpSize::i128Bit;
    V128AddrForm V128A {r0, r0, 0};
    GPR EA = r0;
    if (FullWidthV128) {
      V128A = PrepV128Addr(*this, EAF);
    } else {
      EA = MaterializeAddr(*this, EAF);
    }
    // x86 TSO stores are release stores. lwsync before the store provides
    // StoreStore + LoadStore release ordering relative to prior memory ops —
    // already provided by the adjacent TSO load's trailing lwsync when the
    // prepass proved this pair (see the block comment above).
    if (!ElideLeadingBarrier) {
      lwsync();
    }
    if (FullWidthV128) {
      StoreUnalignedV128(GetVReg(Op->Value), V128A);
      return;
    }
    // Size-aware so TSO `vmovd m32, %xmm` writes 4B not 16B.
    StoreFPRSized(GetVReg(Op->Value), EA, IR::OpSizeToSize(IROp->Size));
    return;
  }

  // Release barrier before the store — placement unchanged when not proven
  // covered by the adjacent TSO load's trailing lwsync (block comment above).
  if (!ElideLeadingBarrier) {
    lwsync();
  }

  // Same inline-constant-Value handling as StoreMem (e.g. TSO `mov [m], 0`).
  GPR GSrc;
  uint64_t ValConst;
  if (IsInlineConstant(Op->Value, &ValConst)) {
    if (ValConst == 0) {
      GSrc = r0;
    } else {
      LoadConstant(TMP1, ValConst);
      GSrc = TMP1;
    }
  } else {
    GSrc = GetReg(Op->Value);
  }
  EmitStoreGPR(*this, IROp->Size, GSrc, EAF);
}

// =========================================================================
// Stack push/pop
// =========================================================================

DEF_OP(Push) {
  // Push:  GPR:$Addr = Push OpSize:#Size, OpSize:$ValueSize, GPR:$Value, GPR:$Addr
  // TiedSource:1 — destination shares the Addr operand's register, so decrement
  // happens in place. Don't hardcode RSP: the IR may use any GPR (e.g. the
  // generic stack helpers re-use Push for non-RSP addresses).
  auto Op    = IROp->C<IR::IROp_Push>();
  auto Src   = GetReg(Op->Value);
  auto Addr  = GetReg(Op->Addr);
  auto Dst   = GetReg(Node);
  uint32_t SZ = IR::OpSizeToSize(Op->ValueSize);

  // ALWAYS stash Src into TMP1 before any address arithmetic. Eliminates the
  // aliasing variable.
  mr(TMP1, Src);
  GPR Stored = TMP1;

  if (Dst != Addr) mr(Dst, Addr);

  addi(Dst, Dst, -static_cast<int16_t>(SZ));
  // 32-bit guest: wrap the new stack pointer at the 32-bit boundary.  This
  // serves two purposes: (1) the immediate stb/sth/stw/stdx below uses Dst as
  // its base, so a 0xFFFFFFFFFFFFFFFC value must become 0x00000000FFFFFFFC;
  // (2) the new RSP fed back to SRA stays canonical 32-bit, matching how
  // SpillStaticRegs/FillStaticRegs round-trip 32-bit GPRs.
  switch (SZ) {
  case 1: stb(Stored, 0, Dst); break;
  case 2: sth(Stored, 0, Dst); break;
  case 4: stw(Stored, 0, Dst); break;
  case 8: stdx(Stored, Dst, r0); break;
  }
}

DEF_OP(PushTwo) {
  // PushTwo OpSize:#Size, OpSize:$ValueSize, GPR:$Value1, GPR:$Value2, GPR:$Addr
  // The op has no destination ("Fused post-RA so doesn't have a destination"),
  // so the inline header `Size` (= IROp->Size) is unset/zero — reading it gives
  // SZ=0, producing a no-op `addi r11,r11,0` and skipping the case-8 stores.
  // The actual element width is the explicit `ValueSize` argument.
  //
  // RA fusion gates on `ValueSize >= OpSize::i32Bit`, so SZ ∈ {4, 8}. The
  // 32-bit case is required for i686 guest mode — without it, every fused
  // push pair silently dropped both stores (RSP decremented but memory
  // unchanged), corrupting any stack frame whose prologue had two adjacent
  // pushes (notably _start's `push $0; push %ecx` argv setup).
  auto Op = IROp->C<IR::IROp_PushTwo>();
  uint32_t SZ = IR::OpSizeToSize(Op->ValueSize);
  auto RSP = StaticRegisters[a64::SRA_SP_SLOT];
  addi(RSP, RSP, -static_cast<int16_t>(SZ * 2));
  // 32-bit guest: mask the new RSP, same rationale as Push above.
  auto S1 = GetReg(Op->Value1);
  auto S2 = GetReg(Op->Value2);
  switch (SZ) {
  case 4:
    stw(S1, 0, RSP);
    stw(S2, 4, RSP);
    break;
  case 8:
    std(S1, 0, RSP);
    std(S2, 8, RSP);
    break;
  default:
    LOGMAN_MSG_A_FMT("PushTwo: unsupported ValueSize {}", SZ);
    break;
  }
}

DEF_OP(Pop) {
  // Pop: GPR:$Addr, GPR:$Value = Pop OpSize:$Size, GPR:$Addr
  // Two outputs: the new (post-increment) Addr and the popped Value.
  // RA should guarantee Addr != Value (ARM64 backend asserts this).  If they
  // alias (e.g. extreme register pressure), use TMP4 as a temporary to avoid
  // clobbering Addr before the increment.
  auto Op    = IROp->C<IR::IROp_Pop>();
  auto Addr  = GetReg(Op->InoutAddr);
  auto Value = GetReg(Op->OutValue);
  uint32_t SZ = IR::OpSizeToSize(Op->Size);

  GPR LoadDst = (Value == Addr) ? TMP4 : Value;

  // 32-bit guest: mask the load EA. We can't safely mutate Addr in place since
  // it's also the SRA-bound RSP and the post-increment must use the same base.
  // Use TMP3 to hold the masked load EA when in 32-bit mode.
  GPR LoadAddr = Addr;
  switch (SZ) {
  case 1: lbzx(LoadDst, LoadAddr, r0); break;
  case 2: lhzx(LoadDst, LoadAddr, r0); break;
  case 4: lwzx(LoadDst, LoadAddr, r0); break;
  case 8: ldx (LoadDst, LoadAddr, r0); break;
  }
  addi(Addr, Addr, static_cast<int16_t>(SZ));
  // Re-mask the new RSP so SRA stays 32-bit-canonical.
  if (LoadDst != Value) mr(Value, LoadDst);
}

DEF_OP(PopTwo) {
  // PopTwo's IR signature is `OpSize:$Size, GPR:$Addr` — the Addr is an RMW
  // input that gets post-incremented by 2*Size and lives in a RA-assigned
  // GPR (typically but not always the SRA REG_RSP slot).
  //
  // CRITICAL: do NOT hardcode StaticRegisters[REG_RSP] as the load base. The
  // IR pass chains Pop and PopTwo ops via an RMWHandle SSA value seeded from
  // REG_RSP; the RMW handle's allocation may be a DIFFERENT physical register
  // than the SRA-RSP slot. Pop operates on the RMW reg (advancing it) while
  // the SRA-RSP register stays unchanged. If PopTwo then loads from
  // SRA-RSP, the load EA is stale and PopTwo reads the wrong stack slots.
  //
  // Bash $() doesn't hit this because $() unwinds linearly without
  // re-popping a chained RSP. IRET (Primary_CF) DOES: it emits
  // PopTwo + Pop + PopTwo with the IR-RMW SSA Addr chained across all three;
  // the middle Pop advances the RMW reg but the second PopTwo, hardcoded
  // to SRA-RSP, reads from the original RSP+16 (RFLAGS slot) instead of
  // RSP+24 (the actual RSP-slot to pop). The popped value ends up being
  // RFLAGS (0x202) instead of the saved RSP (0xe0000030).
  //
  // Use Op->InoutAddr like DEF_OP(Pop) does. The RA pass should keep this
  // bound to SRA-RSP in trivial cases (RMWHandle becomes a no-op), and even
  // when not, the chain is correct because all three Pops use the same SSA.
  auto Op = IROp->C<IR::IROp_PopTwo>();
  auto Addr = GetReg(Op->InoutAddr);
  auto D1 = GetReg(Op->OutValue1);
  auto D2 = GetReg(Op->OutValue2);
  uint32_t SZ = IR::OpSizeToSize(Op->Size);
  // 32-bit guest: mask the load base so EA wraps at 4 GiB.
  GPR LoadBase = Addr;
  switch (SZ) {
  case 4:
    lwz(TMP1, 0, LoadBase);            // TMP1 = [Addr+0]
    lwz(TMP2, 4, LoadBase);            // TMP2 = [Addr+SZ]
    break;
  case 8:
    ld(TMP1, 0, LoadBase);
    ld(TMP2, 8, LoadBase);
    break;
  default:
    LOGMAN_MSG_A_FMT("PopTwo: unsupported Size {}", SZ);
    break;
  }
  addi(Addr, Addr, static_cast<int16_t>(SZ * 2));
  // Writeback Value1 / Value2. If D1 happens to equal Addr (the IR can wire
  // OutValue1 to REG_RSP directly when the last popped slot IS the new RSP
  // — that's exactly the IRET case), the mr overwrites Addr's post-increment
  // with the loaded data, which is the intended semantic (the new RSP IS
  // the popped value, NOT the post-incremented value).
  if (D1 != TMP1) mr(D1, TMP1);
  if (D2 != TMP2) mr(D2, TMP2);
}

// =========================================================================
// RMW (read-modify-write) handle
// =========================================================================

DEF_OP(RMWHandle) {
  // RA marks this trivial (and eliminates it) when the output register is the
  // same as the source.  When register pressure forces a different assignment
  // we still need to move the value.  Match ARM64 backend: unconditional copy.
  auto Dst = GetReg(Node);
  auto Src = GetReg(IROp->Args[0]);
  if (Dst != Src) mr(Dst, Src);
}

// =========================================================================
// MemSet / MemCpy (use C runtime)
// =========================================================================

// REP-prefixed string ops: emit a software loop. The IR contract requires
// us to return the FINAL address(es) after the copy, not just call libc and
// hope the SRA registers happen to land in the right place. The loop is
// linear in element count but the elements are typically small.
DEF_OP(MemSet) {
  auto Op = IROp->C<IR::IROp_MemSet>();
  // x86 REP STOS preserves flags per Intel SDM. Save CR0 (packed-NZCV) into
  // volatile CR1 before the loop's cmpdi clobbers it (avoids touching r1-8).
  mcrf(1, 0);
  GPR AddrIn = GetReg(Op->Addr);
  // Op->Value is annotated "Inline: Any" in IR.json — IsInlineConstant may
  // return true and GetReg(Op->Value) would index the RA pool with a stale
  // Reg byte, producing a garbage host reg as the store source. ARM64 uses
  // GetZeroableReg here for the zero case; we materialise non-zero inline
  // constants into TMP2 and use r0 (zero register) for the zero case.
  GPR ValIn;
  uint64_t ValConst;
  if (IsInlineConstant(Op->Value, &ValConst)) {
    if (ValConst == 0) {
      ValIn = r0;
    } else {
      LoadConstant(TMP2, ValConst);
      ValIn = TMP2;
    }
  } else {
    ValIn = GetReg(Op->Value);
  }
  GPR LenIn  = GetReg(Op->Length);
  GPR Out    = GetReg(Node);
  uint32_t Sz = IR::OpSizeToSize(Op->Size);

  // Honour Op->Prefix: when valid, the effective base address is Prefix+Addr
  // (mirrors ARM64 backend). Compute into TMP1 up-front so the loop body
  // doesn't need to know about it.
  GPR Base;
  if (Op->Prefix.IsInvalid()) {
    Base = AddrIn;
  } else {
    // Prefix is Inline:"Zero" in IR.json — an inlined zero segment base has no
    // RA assignment, so plain GetReg reads a stale register byte and the fill
    // address gets a garbage offset. GetZeroableReg maps it to r0 (pinned 0).
    GPR Prefix = GetZeroableReg(Op->Prefix);
    add(TMP1, Prefix, AddrIn);
    Base = TMP1;
  }

  // Direction is a byte: 0xFF backward / 0x01 forward — sign-extend low byte
  // to a 64-bit signed step (-1 / +1) before scaling by Sz.
  uint64_t DirConst;
  if (IsInlineConstant(Op->Direction, &DirConst)) {
    int64_t Signed = static_cast<int64_t>(static_cast<int8_t>(DirConst));
    LoadConstant(TMP3, static_cast<uint64_t>(Signed * static_cast<int64_t>(Sz)));
  } else {
    GPR DirReg = GetReg(Op->Direction);
    extsb(TMP3, DirReg);
    if (Sz != 1) {
      LoadConstant(TMP4, Sz);
      mulld(TMP3, TMP3, TMP4);
    }
  }

  // Fast path: REP STOSB, forward, 64-bit guest. This is libc/Mono memset —
  // measured as the Hard West main thread's hottest block (Mono zeroes every
  // allocation through it; the generic loop below costs ~6 host insns per
  // BYTE). Byte-store to 8-byte alignment, then aligned std chunks (splat via
  // one mulld), then byte tail. Aligned stds cannot cross a page, so a fault
  // mid-set still leaves byte-granular-consistent memory, and guest RCX/RDI
  // are only written back at op end in both paths — fault-visible state is
  // unchanged from the generic loop. 32-bit guests keep the generic loop (the
  // 4 GiB pointer wrap is per-store); backward direction likewise. When the
  // direction is NOT an inline constant (guest DF loaded from state — Hard
  // West's second-hottest stos site), the forward/backward split is decided
  // at runtime on the computed step in TMP3.
  // Follow-up candidate (not done): dcbz 128-byte chunks for the zero case.
  const bool ConstDir = IsInlineConstant(Op->Direction, &DirConst);
  // Eligibility must fold in size/bitness: AlwaysFast may only suppress the
  // generic loop when the fast path was actually emitted for this op —
  // getting this wrong makes constant-forward stosw/d/q emit NO loop at all.
  const bool FastEligible = Sz == 1 && !(ConstDir && static_cast<int8_t>(DirConst) != 1);
  const bool AlwaysFast = FastEligible && ConstDir && static_cast<int8_t>(DirConst) == 1;
  PPC64Emitter::Label generic_path, out;
  if (FastEligible) {
    if (!AlwaysFast) {
      // TMP3 holds the sign-extended step; +1 selects the fast path.
      cmpdi(TMP3, 1);
      bc(CC_NE, &generic_path);
    }
    if (Base != TMP1) mr(TMP1, Base);
    // Splat the fill byte across 64 bits. Zero case stores r0 directly (the
    // JIT keeps r0 == 0). Tail/align stores use the splat's low byte, which
    // equals the fill byte, so TMP2 is always free as the alignment scratch
    // even when ValIn aliases it.
    GPR Splat = r0;
    if (ValIn != r0) {
      andi_(TMP3, ValIn, 0xFF);
      LoadConstant(TMP4, 0x0101010101010101ULL);
      mulld(TMP3, TMP3, TMP4);
      Splat = TMP3;
    }
    mr(TMP4, LenIn);

    // dcbz block-zero path, zero fill only. dcbz clears one d-cache block per
    // instruction with no store-queue traffic, so a large memset(0) runs at
    // roughly cache-fill bandwidth instead of one store per 8 bytes.
    //
    // Line size comes from HostFeatures.DCacheLineSize, which is
    // AT_DCACHEBSIZE as the kernel reports it (Source/Common/HostFeatures.cpp
    // :731-736, with a 128 fallback) -- never a hardcoded constant, because
    // dcbz's block size *is* that value and getting it wrong zeroes the wrong
    // span. We additionally require a power of two in [32, 256] so the
    // align-up mask and the shift below are well-formed, and bail to the plain
    // std path otherwise.
    //
    // CACHE-INHIBITED STORAGE. dcbz on caching-inhibited or write-through
    // memory takes an alignment interrupt rather than zeroing. Guest heap,
    // stack and anonymous mappings -- everything a memset(0) of >= 2 blocks
    // realistically targets -- are ordinary cacheable memory; POWER glibc's
    // own memset uses dcbz on arbitrary user pointers for exactly this reason.
    // The guard is kept narrow anyway: 64-bit guest, forward direction, byte
    // element, zero fill value, and at least two full blocks remaining.
    // Anything else keeps the std loop.
    //
    // The zero test is a *runtime* compare on the splat, not a compile-time
    // one. Keying it on `Splat == r0` (the inline-constant-zero case) looked
    // natural but is dead code in practice: measured with a JIT-time probe on
    // the ASM tests, every `xor eax,eax; rep stosb` still arrives here with
    // Value as a live register, so the fill byte is only known at run time.
    // One cmpdi+bc per rep-stos op is nothing against a >= 256-byte fill.
    //
    // FAULT GRANULARITY is unchanged from the std path: TMP1 is block-aligned
    // before the loop, a block is a power of two no larger than a page, so a
    // dcbz can neither cross a page nor partially write, and blocks are zeroed
    // in increasing address order -- on a fault the destination still holds a
    // byte-exact prefix, and RCX/RDI are still written back only at op end.
    // FEX_MEMSETDCBZ=0 kill-switch, default on. Still on where it has always
    // been on; the open question this comment used to carry -- "whether SAO
    // should turn it off the way it turns off the memcpy tier" -- is now
    // answered yes, and the tier is HARD-GATED ON HARDWARE TSO exactly like
    // UseDcbzCopy below.
    //
    // The evidence, and honestly what kind it is. Two things were measured on
    // op4k 2026-08-15: `rep stosb` loses 7x under PROT_SAO (92.5 -> 13.3 GB/s)
    // where `rep movsb` loses only 2.15x, and the memcpy dcbz tier under
    // FEX_HWTSO=1 is a large REGRESSION (64K 26.2 -> 9.59 GB/s, 1M 12.5 ->
    // 6.37) against +18.6% / -0.3% with SAO off. What was NOT run is a direct
    // memset-tier-on/off A/B under HWTSO. It does not need to be: the two paths
    // differ only in what establishes the destination line, both establish it
    // with dcbz, and SAO's penalty falls on the dcbz -- which is why the fill
    // that is almost entirely dcbz (stosb, 7x) loses more than the copy that
    // is dcbz plus loads and stores (movsb, 2.15x). The memset case is the
    // a-fortiori one; leaving it on under SAO would have been keeping the
    // worse half of a trade already measured as bad in its milder form.
    // If someone does run that A/B and it comes out the other way, this gate
    // is the one line to delete.
    //
    // HWTSO is already in the code-cache config hash, so a cache built either
    // way stays consistent and this gate needs no hash entry of its own.
    const uint32_t DBlock = CTX->HostFeatures.DCacheLineSize;
    const bool UseDcbz = MemSetDcbzEnabled && !CTX->IsHardwareTSOSupported() && DBlock >= 32 && DBlock <= 256 &&
                         (DBlock & (DBlock - 1)) == 0;
    const uint32_t DBlockShift = UseDcbz ? static_cast<uint32_t>(std::countr_zero(DBlock)) : 0;

    PPC64Emitter::Label align_loop, chunk_setup, chunk_loop, tail_loop, done;
    PPC64Emitter::Label dcbz_entry, dcbz_align, dcbz_setup, dcbz_loop;
    Bind(&align_loop);
    cmpdi(TMP4, 0);
    bc(CC_EQ, &done);
    andi_(TMP2, TMP1, 7);
    bc(CC_EQ, UseDcbz ? &dcbz_entry : &chunk_setup);
    stb(Splat, 0, TMP1);
    addi(TMP1, TMP1, 1);
    addi(TMP4, TMP4, -1);
    b(&align_loop);

    if (UseDcbz) {
      Bind(&dcbz_entry);
      // Non-zero fill, or fewer than two blocks left (where the block align-up
      // would dominate): stay on the std chunk loop.
      if (Splat != r0) {
        cmpdi(Splat, 0);
        bc(CC_NE, &chunk_setup);
      }
      cmpldi(TMP4, static_cast<uint16_t>(2 * DBlock));
      bc(CC_ULT, &chunk_setup);

      // Align up to a block boundary with 8-byte stores. TMP1 is already
      // 8-byte aligned here, so this runs at most DBlock/8 - 1 times and
      // consumes at most DBlock-8 bytes -- leaving at least one whole block.
      Bind(&dcbz_align);
      andi_(TMP2, TMP1, static_cast<uint16_t>(DBlock - 1));
      bc(CC_EQ, &dcbz_setup);
      std(Splat, 0, TMP1);
      addi(TMP1, TMP1, 8);
      addi(TMP4, TMP4, -8);
      b(&dcbz_align);

      Bind(&dcbz_setup);
      srdi(TMP2, TMP4, DBlockShift);   // number of whole blocks left
      mtctr(TMP2);
      andi_(TMP4, TMP4, static_cast<uint16_t>(DBlock - 1));
      Bind(&dcbz_loop);
      // r0 in the RA slot of an X-form cache op is the literal-zero form, so
      // the effective address is exactly TMP1 -- and TMP1 is block-aligned, so
      // dcbz's truncation to a block boundary is a no-op.
      dcbz(r(0), TMP1);
      addi(TMP1, TMP1, static_cast<int16_t>(DBlock));
      bdnz(&dcbz_loop);
      // Falls through with TMP4 < DBlock: the std chunk loop and byte tail
      // finish the remainder.
    }

    // CTR-counted chunk loop: 2 instructions + one CTR back-edge per 8 bytes,
    // versus the previous cmpldi/bc/std/addi/addi/b (6 insns + 2 branches). CTR
    // is free mid-block here (the JIT only loads it at block exits for bctr).
    //
    // stdu Splat,8(ptr) writes to ptr+8 and then sets ptr = ptr+8, so ptr is
    // pre-biased by -8 before entering. After N iterations ptr = base+8*(N-1),
    // hence the +8 fixup on exit. Both the aligned-store and the
    // fault-visibility argument above are preserved: TMP1 enters the loop
    // 8-byte aligned so ptr-8 is too, every EA is 8-byte aligned and cannot
    // cross a page, and on a faulting update-form store RA is architecturally
    // left unmodified (and TMP1 is not guest-visible until op end regardless).
    Bind(&chunk_setup);
    srdi(TMP2, TMP4, 3);      // chunk count = len >> 3
    cmpdi(TMP2, 0);
    bc(CC_EQ, &tail_loop);
    mtctr(TMP2);
    andi_(TMP4, TMP4, 7);     // remaining tail length after the chunks
    addi(TMP1, TMP1, -8);
    Bind(&chunk_loop);
    stdu(Splat, 8, TMP1);
    bdnz(&chunk_loop);
    addi(TMP1, TMP1, 8);

    Bind(&tail_loop);
    cmpdi(TMP4, 0);
    bc(CC_EQ, &done);
    stb(Splat, 0, TMP1);
    addi(TMP1, TMP1, 1);
    addi(TMP4, TMP4, -1);
    b(&tail_loop);
    Bind(&done);
    if (!AlwaysFast) {
      b(&out);
    }
  }
  if (!AlwaysFast) {
    Bind(&generic_path);
    // Loop pointer in TMP1 (TMP1 may already hold Base if prefix was applied).
    if (Base != TMP1) mr(TMP1, Base);
    mr(TMP4, LenIn);

    PPC64Emitter::Label loop, done;
    Bind(&loop);
    cmpdi(TMP4, 0);
    bc(CC_EQ, &done);
    // 32-bit guest: wrap pointer at 4 GiB before each store iteration.
    switch (Sz) {
    case 1: stb(ValIn, 0, TMP1); break;
    case 2: sth(ValIn, 0, TMP1); break;
    case 4: stw(ValIn, 0, TMP1); break;
    case 8: std(ValIn, 0, TMP1); break;
    }
    add(TMP1, TMP1, TMP3);
    addi(TMP4, TMP4, -1);
    b(&loop);
    Bind(&done);
  }
  Bind(&out);

  // Restore CR0 (saved in CR1 at op entry) — REP STOS preserves flags.
  mcrf(0, 1);

  // Final pointer may sit in upper-half-dirty form for 32-bit guest; mask
  // before writing back to the SSA destination.
  mr(Out, TMP1);
}

DEF_OP(MemCpy) {
  // x86 REP MOVS preserves flags per Intel SDM. Save CR0 (packed-NZCV) into
  // volatile CR1 before the loop's cmpdi clobbers it (the loop uses CR0/5/6/7
  // only, never CR1; avoids touching r1-8).
  mcrf(1, 0);
  auto Op = IROp->C<IR::IROp_MemCpy>();
  GPR DestIn = GetReg(Op->Dest);
  GPR SrcIn  = GetReg(Op->Src);
  GPR LenIn  = GetReg(Op->Length);
  GPR OutDst = GetReg(Op->OutDstAddress);
  GPR OutSrc = GetReg(Op->OutSrcAddress);
  uint32_t Sz = IR::OpSizeToSize(Op->Size);

  // Two-stage: get Direction's value into TMP3, then multiply by Sz.
  // OrderedNodeWrapper "IsImmediate" here means "post-RA: holds a
  // PhysicalRegister directly" — NOT "is an inline constant". For an
  // InlineConstant SSA op, the wrapper is a Pointer (IsImmediate=false), and
  // IsInlineConstant returns the constant. For a regular register (post-RA
  // immediate-encoded wrapper), GetReg returns the assigned host register
  // which already holds the materialized value (the IR codegen emits a
  // Constant op writing to the register before this op).
  // Direction is loaded by FEX as a byte from the DF context slot:
  //   forward: 0x01,  backward: 0xFF.
  // Used here as a signed step (-1 or +1), so sign-extend the low byte
  // *before* multiplying by Sz.  Without extsb, 0xFF becomes 255 and we'd
  // step forward by Sz*255 instead of backward by Sz.
  uint64_t DirConst;
  if (IsInlineConstant(Op->Direction, &DirConst)) {
    LoadConstant(TMP3, static_cast<int64_t>(static_cast<int8_t>(DirConst)));
  } else {
    GPR DirReg = GetReg(Op->Direction);
    extsb(TMP3, DirReg);
  }
  if (Sz != 1) {
    LoadConstant(TMP4, Sz);
    mulld(TMP3, TMP3, TMP4);
  }
  GPR Step = TMP3;

  // Fast path: REP MOVSB, forward, 64-bit guest. Guest glibc 2.44 lowers every
  // copy >= 2KB to `rep movsb` because the port advertises ERMS, and the
  // generic loop below costs ~8 host instructions per BYTE. Byte-copy to
  // 8-byte DST alignment, then ld/std chunks, then byte tail.
  //
  // Register allocation on the fast path (same three loop registers as the
  // generic loop, so the OutDst/OutSrc writeback below is correct on every
  // path):
  //   TMP1 = running dst, TMP2 = running src, TMP4 = remaining count,
  //   TMP3 = dead after the direction test, reused as the delta/alignment
  //          scratch, r0 = data scratch (restored to 0 at op end, both paths).
  //
  // OVERLAP GUARD. x86 forward `rep movsb` with dst inside (src, src+len) is a
  // legal self-replicating pattern fill: byte-by-byte forward semantics are
  // architecturally required there. With delta = dst - src (mod 2^64), chunked
  // and byte-forward copies agree exactly when delta == 0 or delta >= 8
  // unsigned. Proof sketch: byte i of a chunk reads memory that the store
  // covering it wrote in chunk floor((i-delta)/8); that chunk index is strictly
  // less than the current one iff delta > (i mod 8) - ((i-delta) mod 8), whose
  // range is [-7,7], so delta >= 8 always satisfies it and 0 < delta < 8 fails
  // it for the byte where the difference equals delta. dst < src makes the
  // unsigned delta enormous (guest addresses are far below 2^63), so it passes.
  // The single unsigned test `delta >= 8` therefore covers both safe cases and
  // sends only 0 <= delta < 8 to the generic loop — delta == 0 (dst == src) is
  // correct either way but is rare enough not to be worth a second test.
  //
  // FAULT GRANULARITY. The chunk stores are 8-byte aligned, so they cannot
  // cross a page and cannot partially fault. The chunk loads may be unaligned
  // and may fault mid-chunk, but a faulting load modifies no memory. So on any
  // fault the destination holds a byte-exact prefix of the copy, exactly like
  // the generic loop, and guest RCX/RSI/RDI are written back only at op end on
  // both paths — the guest-visible state at fault time is unchanged.
  //
  // Gating: 32-bit guests keep the generic loop (the 4 GiB pointer wrap is
  // per-element). Sz != 1 keeps the generic loop. The generic loop is emitted
  // UNCONDITIONALLY whenever the fast path exists, because the runtime overlap
  // guard branches into it even when the direction is a compile-time forward
  // constant — a size/bitness-blind "fast path always taken" predicate is what
  // made constant-forward REP STOSW/D/Q emit no loop at all (acbbb3405).
  const bool ConstDir = IsInlineConstant(Op->Direction, &DirConst);
  const bool FastEligible = Sz == 1 && !(ConstDir && static_cast<int8_t>(DirConst) != 1);
  const bool ConstForward = FastEligible && ConstDir && static_cast<int8_t>(DirConst) == 1;
  PPC64Emitter::Label generic_path, out;
  if (FastEligible) {
    if (!ConstForward) {
      // Step (TMP3) is the sign-extended direction; +1 selects forward.
      cmpdi(TMP3, 1);
      bc(CC_NE, &generic_path);
    }
    mr(TMP1, DestIn);
    mr(TMP2, SrcIn);
    mr(TMP4, LenIn);

    // delta = dst - src; subf rt,ra,rb computes rb - ra. Computed into r0, NOT
    // TMP3: this branch can still fall through to the generic loop, which needs
    // Step alive in TMP3. r0 is already the op's declared data scratch and is
    // restored to 0 at op end on every path. cmpldi reads RA's contents (the
    // "(RA|0)" literal-zero rule is a load/store + addi rule), so r0 is legal
    // as its operand.
    subf(r(0), TMP2, TMP1);
    cmpldi(r(0), 8);
    bc(CC_ULT, &generic_path);

    // 16B-tier overlap gate: stage `delta >= 16` into CR6 NOW, while delta is
    // still live in r0 — the alignment loop below reuses r0 as its data
    // scratch. Every other compare in this op targets CR0, and the guest's
    // packed-NZCV CR0 snapshot/restore brackets the whole op, so parking a
    // predicate in CR6 across the alignment loop is free. Same proof shape as
    // the delta >= 8 argument above with chunk size 16: byte-forward and
    // 16B-chunked copies agree exactly when delta == 0 or delta >= 16, so
    // deltas in [8, 16) must stay on the 8B tier.
    cmpldi(cr(6), r(0), 16);
    // 32B-tier overlap gate, same staging trick one CR field up: byte-forward
    // and 32B-chunked copies agree exactly when delta == 0 or delta >= 32, so
    // deltas in [16, 32) must stay on the 16B tier.
    cmpldi(cr(7), r(0), 32);

    // FEX_MEMCPYDCBZ cache-line tier (contract at MemCpyDcbzEnabled in
    // JITClass.h). Line size comes from HostFeatures.DCacheLineSize, which is
    // the kernel's AT_DCACHEBSIZE -- dcbz's block size *is* that value, so it
    // is never hardcoded here either (same rule as the memset dcbz path). A
    // power of two in [64, 256] keeps the align mask, the shift and the
    // 32-byte unroll below well-formed; anything else compiles the tier out.
    // ★ HARD GATE ON HARDWARE TSO. Measured on op4k 2026-08-15, rep movsb,
    // 3 interleaved runs at +-0.5%: with FEX_HWTSO=1 this tier is a large
    // REGRESSION -- 64K 26.2 -> 9.59 GB/s (-63%), 1M 12.5 -> 6.37 (-49%) --
    // where without it the same code is +18.6% / -0.3%. PROT_SAO penalises
    // dcbz far harder than ordinary stores (stosb loses 7x under SAO against
    // movsb's 2.15x), so establishing a line with dcbz stops being a shortcut
    // and becomes the bottleneck. HWTSO is already in the code-cache config
    // hash, so a cache built either way stays consistent.
    const uint32_t CBlock = CTX->HostFeatures.DCacheLineSize;
    const bool UseDcbzCopy = MemCpyDcbzEnabled && !CTX->IsHardwareTSOSupported() && CBlock >= 64 && CBlock <= 256 &&
                             (CBlock & (CBlock - 1)) == 0;
    const uint32_t CBlockShift = UseDcbzCopy ? static_cast<uint32_t>(std::countr_zero(CBlock)) : 0;

    if (UseDcbzCopy) {
      // TWO-SIDED distance gate, unlike every tier above. Those chunk loops
      // read a chunk before they write it, so `dst < src` is safe for free and
      // the unsigned `delta >= N` test passes it trivially. The dcbz tier
      // WRITES (zeroes) the destination line BEFORE the matching source loads
      // run, so a source that sits inside the line being zeroed is destroyed:
      // dst == 0x1000 / src == 0x1040 would zero 0x1040..0x1080 before reading
      // it. Both directions therefore need real separation, |delta| >= CBlock,
      // which also makes the per-iteration source and destination lines
      // disjoint for every iteration (both advance in lockstep by CBlock).
      //
      // |x| >= K, unsigned and branch-free: |x| < K iff x is in
      // [-(K-1), K-1] iff (uint64)(x + K - 1) <= 2K-2, so one biased unsigned
      // compare decides it. delta is recomputed into TMP3 rather than read out
      // of r0 because `addi RT,r0,SI` means the LITERAL zero, not register r0.
      // TMP3 is free from here on (Step is dead once the generic-loop branch
      // above is behind us) and CR5 survives the alignment loop, which is what
      // the CR6/CR7 staging trick above is doing for the other tiers.
      subf(TMP3, TMP2, TMP1);                                          // delta
      addi(TMP3, TMP3, static_cast<int16_t>(CBlock - 1));              // delta + K-1
      cmpldi(cr(5), TMP3, static_cast<uint16_t>(2 * CBlock - 1));      // CR5.LT iff |delta| < K
    }

    PPC64Emitter::Label align_loop, chunk_setup, chunk8_setup, chunk16_setup, chunk16_go, chunk16_loop, chunk32_loop, chunk_loop, tail_loop, done;
    PPC64Emitter::Label dcbz_skip, dcbz_align, dcbz_setup, dcbz_loop;
    Bind(&align_loop);
    cmpdi(TMP4, 0);
    bc(CC_EQ, &done);
    andi_(TMP3, TMP1, 7);
    bc(CC_EQ, &chunk_setup);
    lbz(r(0), 0, TMP2);
    stb(r(0), 0, TMP1);
    addi(TMP1, TMP1, 1);
    addi(TMP2, TMP2, 1);
    addi(TMP4, TMP4, -1);
    b(&align_loop);

    // CTR-counted chunk loop: ldu/stdu + one CTR back-edge per 8 bytes, versus
    // the previous cmpldi/bc/ld/std/addi/addi/addi/b. Both pointers are
    // pre-biased by -8 because the update forms compute EA = RA+8 and then set
    // RA = EA; after N iterations each sits at base+8*(N-1), hence the +8
    // fixups on exit. TMP3 is dead here (the direction test and the overlap
    // guard are both behind us, and no path from inside these loops reaches
    // the generic loop, which is the only consumer of Step).
    //
    // Source may be unaligned: POWER8 handles unaligned cacheable loads in
    // hardware, and the DS-form constraint is on the immediate (8, 4-aligned),
    // not on the address. The stores stay 8-byte aligned, so the fault
    // granularity argument above is unchanged; a faulting update-form access
    // also leaves RA architecturally unmodified.
    Bind(&chunk_setup);
    // 16-byte VSX tier. Gates, in order:
    //   - CR6.LT set (delta < 16, staged before the alignment loop): a
    //     forward delta in [8, 16) is a legal self-replicating pattern for
    //     16B chunks to break, but the 8B tier below is still exact there.
    //   - remaining length < 32: not worth the 16-alignment step plus loop
    //     setup; the 8B tier handles short copies fine.
    bc(Cond {12, 24}, &chunk8_setup); // CR6.LT (BI = 6*4 + 0)
    cmpdi(TMP4, 32);
    bc(CC_LT, &chunk8_setup);

    // Destination is 8-aligned here (align_loop above); one 8-byte unit
    // reaches 16-alignment when bit 3 is set. The 16B *stores* below are then
    // 16-aligned, so they can never cross a page and never partially fault —
    // the fault-granularity argument above carries over to this tier
    // unchanged (the unaligned loads may still fault; they modify no memory).
    andi_(TMP3, TMP1, 8);
    bc(CC_EQ, &chunk16_setup);
    ld(r(0), 0, TMP2);
    std(r(0), 0, TMP1);
    addi(TMP1, TMP1, 8);
    addi(TMP2, TMP2, 8);
    addi(TMP4, TMP4, -8);

    Bind(&chunk16_setup);
    // Delta (r0) is dead once CR6/CR7 are staged; restore the JIT's r0=0
    // zero-index invariant early so lxvd2x/stxvd2x can use r0 as their RB
    // index. len >= 24 here (>= 32 gated, minus at most one 8B alignment
    // step), so the 16B CTR count is >= 1 and mtctr 0 is impossible.
    li(r(0), 0);

    if (UseDcbzCopy) {
      // Cache-line tier. Sits ahead of the 32B tier because it subsumes it for
      // long copies and leaves a < CBlock remainder that the tiers below
      // finish. Everything it needs is already true here: dst is 16-aligned,
      // r0 == 0, TMP3 is scratch, VTMP1/VTMP2 are per-op scratch.
      bc(Cond {12, 20}, &dcbz_skip);  // CR5.LT (BI = 5*4 + 0): |delta| < CBlock
      // Below two blocks the align-up would dominate, and the bound is also
      // what makes the CTR count below provably >= 1: alignment eats at most
      // CBlock-16 bytes, leaving >= CBlock+16.
      cmpldi(TMP4, static_cast<uint16_t>(2 * CBlock));
      bc(CC_ULT, &dcbz_skip);

      // Align dst up to a line with 16B copies (dst is 16-aligned already, so
      // this runs at most CBlock/16 - 1 times). These stores stay 16-aligned
      // and read before they write, so the byte-exact-prefix fault property
      // still holds for everything the tier copies BEFORE the first dcbz.
      Bind(&dcbz_align);
      andi_(TMP3, TMP1, static_cast<uint16_t>(CBlock - 1));
      bc(CC_EQ, &dcbz_setup);
      lxvd2x(VTMP1, TMP2, r(0));
      stxvd2x(VTMP1, TMP1, r(0));
      addi(TMP1, TMP1, 16);
      addi(TMP2, TMP2, 16);
      addi(TMP4, TMP4, -16);
      b(&dcbz_align);

      Bind(&dcbz_setup);
      srdi(TMP3, TMP4, CBlockShift);                          // whole lines left
      mtctr(TMP3);
      andi_(TMP4, TMP4, static_cast<uint16_t>(CBlock - 1));   // remainder for the tiers below
      li(TMP3, 16);                                           // second-lane RB index
      Bind(&dcbz_loop);
      // TMP1 is line-aligned here, so dcbz's truncation to a block boundary is
      // a no-op and the line it establishes is exactly the one the CBlock/32
      // store pairs below overwrite in full -- no destination read, and no
      // byte of the line is left holding the zeroes.
      dcbz(r(0), TMP1);
      for (uint32_t Offset = 0; Offset < CBlock; Offset += 32) {
        lxvd2x(VTMP1, TMP2, r(0));
        lxvd2x(VTMP2, TMP2, TMP3);
        stxvd2x(VTMP1, TMP1, r(0));
        stxvd2x(VTMP2, TMP1, TMP3);
        addi(TMP1, TMP1, 32);
        addi(TMP2, TMP2, 32);
      }
      bdnz(&dcbz_loop);
      // Falls through with TMP4 < CBlock and dst still line- (hence 32/16/8-)
      // aligned. The tiers below are NOT entered unconditionally from here:
      // chunk16_go does `srdi count,len,4; mtctr; bdnz` with no zero check,
      // because its only other predecessor guarantees len >= 24. A line-exact
      // copy leaves len == 0, and mtctr 0 makes bdnz run 2^64 times -- a
      // 16-byte-per-iteration walk straight off the end of the mapping. Route
      // anything below one 16B chunk to chunk8_setup, which does test for a
      // zero count (and whose byte tail tests for zero too).
      cmpldi(TMP4, 16);
      bc(CC_ULT, &chunk8_setup);
      // len >= 16 here, so chunk16_go's count is >= 1; the 32B tier keeps its
      // own len >= 64 gate, so its count is still >= 2.
      Bind(&dcbz_skip);
    }

    // 32B tier: 2x-unrolled lxvd2x/stxvd2x. Gates mirror the 16B tier's:
    //   - CR7.LT set (delta < 32): a forward delta in [16, 32) is a legal
    //     self-replicating pattern for 32B chunks to break; the 16B tier is
    //     still exact there.
    //   - remaining length < 64: not worth the extra setup; and it keeps the
    //     32B CTR count >= 2, so mtctr 0 is impossible here too.
    // Both 16B stores stay 16-aligned, so neither can cross a page: on any
    // fault the destination holds a byte-exact 16B-granular prefix and the
    // fault-granularity argument above carries over unchanged. Both loads of
    // a chunk issue before either store, so each 32B chunk reads strictly
    // before it writes, matching the delta >= 32 exactness proof.
    bc(Cond {12, 28}, &chunk16_go); // CR7.LT (BI = 7*4 + 0)
    cmpdi(TMP4, 64);
    bc(CC_LT, &chunk16_go);
    srdi(TMP3, TMP4, 5);      // 32B chunk count = len >> 5
    mtctr(TMP3);
    andi_(TMP4, TMP4, 31);    // remainder: one optional 16B step + 8B tier + tail
    li(TMP3, 16);             // second-lane RB index; TMP3 is dead here (see 8B tier note)
    Bind(&chunk32_loop);
    lxvd2x(VTMP1, TMP2, r(0));
    lxvd2x(VTMP2, TMP2, TMP3);
    stxvd2x(VTMP1, TMP1, r(0));
    stxvd2x(VTMP2, TMP1, TMP3);
    addi(TMP1, TMP1, 32);
    addi(TMP2, TMP2, 32);
    bdnz(&chunk32_loop);
    // The remainder is < 32 with dst still 16-aligned: peel at most one 16B
    // chunk here rather than falling into chunk16_setup, whose mtctr would
    // spin 2^64 times on a zero count.
    andi_(TMP3, TMP4, 16);
    bc(CC_EQ, &chunk8_setup);
    lxvd2x(VTMP1, TMP2, r(0));
    stxvd2x(VTMP1, TMP1, r(0));
    addi(TMP1, TMP1, 16);
    addi(TMP2, TMP2, 16);
    addi(TMP4, TMP4, -16);
    b(&chunk8_setup);

    Bind(&chunk16_go);
    srdi(TMP3, TMP4, 4);      // 16B chunk count = len >> 4
    mtctr(TMP3);
    andi_(TMP4, TMP4, 15);    // remainder for the 8B tier + byte tail
    // lxvd2x/stxvd2x pair on the SAME VSR: both perform the LE doubleword
    // swap, so the swaps cancel and the 16 bytes are copied verbatim — no
    // xxpermdi needed, unlike LoadUnalignedV128 (whose TMP1-TMP3 clobber
    // contract would also collide with the loop registers here). VTMP1/VTMP2
    // are per-op scratch, dead across ops, same as their other DEF_OP uses.
    // No update forms exist for these, so the pointers step by explicit addi;
    // both end exactly at the end of the chunked region.
    Bind(&chunk16_loop);
    lxvd2x(VTMP1, TMP2, r(0));
    stxvd2x(VTMP1, TMP1, r(0));
    addi(TMP1, TMP1, 16);
    addi(TMP2, TMP2, 16);
    bdnz(&chunk16_loop);
    // Fall into the 8B tier for the 8..15-byte remainder: dst is still
    // 16-aligned (hence 8-aligned) and TMP4 < 16, so it runs 0 or 1 chunks
    // plus the byte tail.

    Bind(&chunk8_setup);
    srdi(TMP3, TMP4, 3);      // chunk count = len >> 3
    cmpdi(TMP3, 0);
    bc(CC_EQ, &tail_loop);
    mtctr(TMP3);
    andi_(TMP4, TMP4, 7);     // remaining tail length after the chunks
    addi(TMP1, TMP1, -8);
    addi(TMP2, TMP2, -8);
    Bind(&chunk_loop);
    ldu(r(0), 8, TMP2);
    stdu(r(0), 8, TMP1);
    bdnz(&chunk_loop);
    addi(TMP1, TMP1, 8);
    addi(TMP2, TMP2, 8);

    Bind(&tail_loop);
    cmpdi(TMP4, 0);
    bc(CC_EQ, &done);
    lbz(r(0), 0, TMP2);
    stb(r(0), 0, TMP1);
    addi(TMP1, TMP1, 1);
    addi(TMP2, TMP2, 1);
    addi(TMP4, TMP4, -1);
    b(&tail_loop);
    Bind(&done);
    b(&out);
  }

  Bind(&generic_path);
  {
    // Loop state: TMP1 = current Dst, TMP2 = current Src, TMP4 = remaining count.
    mr(TMP1, DestIn);
    mr(TMP2, SrcIn);
    mr(TMP4, LenIn);

    PPC64Emitter::Label loop, done;
    Bind(&loop);
    cmpdi(TMP4, 0);
    bc(CC_EQ, &done);
    // 32-bit guest: wrap pointers at 4 GiB before each iteration's load+store.
    switch (Sz) {
    case 1: lbz(r(0), 0, TMP2); stb(r(0), 0, TMP1); break;
    case 2: lhz(r(0), 0, TMP2); sth(r(0), 0, TMP1); break;
    case 4: lwz(r(0), 0, TMP2); stw(r(0), 0, TMP1); break;
    case 8: ld(r(0), 0, TMP2);  std(r(0), 0, TMP1); break;
    }
    add(TMP1, TMP1, Step);
    add(TMP2, TMP2, Step);
    addi(TMP4, TMP4, -1);
    b(&loop);
    Bind(&done);
  }
  Bind(&out);

  mr(OutDst, TMP1);
  mr(OutSrc, TMP2);
  // r0 was clobbered as the value scratch above; restore the JIT's r0=0
  // zero-index invariant before subsequent indexed mem ops.
  li(r(0), 0);
  // Restore CR0 (saved in CR1 at op entry) — REP MOVS preserves flags.
  mcrf(0, 1);
}

// =========================================================================
// Cache control
// =========================================================================

DEF_OP(CacheLineClear)  {
  GPR Addr = GetReg(IROp->C<IR::IROp_CacheLineClear>()->Addr);
  dcbst(r0, Addr);
  sync(0);
}

DEF_OP(CacheLineClean)  {
  GPR Addr = GetReg(IROp->C<IR::IROp_CacheLineClean>()->Addr);
  dcbt(r0, Addr);
}

DEF_OP(CacheLineZero)   {
  // POWERARM-M0-TODO(backend): was CPUIDEmu::CACHELINE_SIZE (the x86 CLFLUSH/CLZERO line size); A64 DC ZVA zeroes DCZID_EL0-sized blocks, which is a guest-ABI decision.
  constexpr uint64_t GuestCacheLineSize = 64;
  GPR Addr = GetReg(IROp->C<IR::IROp_CacheLineZero>()->Addr);

  if (CTX->HostFeatures.DCacheLineSize == GuestCacheLineSize) {
    // Fast path: dcbz zeroes exactly one host d-cache line, at an effective
    // address truncated to that line. That is the semantics x86 CLZERO wants
    // only when the host line is 64 bytes.
    //
    // NEVER TAKEN ON POWER8/9 -- their line is 128 bytes, and HostFeatures.cpp
    // :722-729 reports the kernel's AT_DCACHEBSIZE (measured 128) with a 128
    // fallback. Written as a guarded branch anyway so the intent is legible
    // and so the instruction does not merely look forgotten.
    dcbz(r0, Addr);
  } else {
    // We must walk the cacheline ourselves.
    //
    // x86 CLZERO zeroes 64 bytes at a 64-byte-truncated effective address. A
    // bare dcbz on POWER zeroes 128 bytes at a 128-byte-truncated address, so
    // it destroys up to 64 bytes of unrelated guest memory before and/or after
    // the intended region -- silent guest heap corruption, not a fault.
    //
    // Mirrors ARM64's non-CLZERO path (JIT/MemoryOps.cpp:2451-2460), including
    // the forced alignment: the guest address is not required to be aligned and
    // CLZERO truncates rather than faulting.
    clrrdi(TMP1, Addr, 6);  // EA & ~63
    if (CTX->HostFeatures.SupportsISA30 && (GuestCacheLineSize % 16) == 0) {
      // Zero VTMP3_VSX from VZERO_VSX's call-preserved dw0 (see PPC64Emitter.h
      // VZERO_VSX dw1 volatility rule) and store 16 bytes per stxv: 6 insns and
      // 4.53 cyc/line on POWER9 vs 9 insns and 7.99 cyc/line for 8x std.
      xxpermdi(VTMP3_VSX, VZERO_VSX, VZERO_VSX, 0);
      for (int16_t Offset = 0; Offset < static_cast<int16_t>(GuestCacheLineSize); Offset += 16) {
        stxv(VTMP3_VSX, Offset, TMP1);
      }
    } else {
      for (int16_t Offset = 0; Offset < static_cast<int16_t>(GuestCacheLineSize); Offset += 8) {
        // r0 in the RS slot reads the register, which the backend's r0 == 0 block
        // invariant holds at zero (see MemoryOps.cpp:705, ALUOps.cpp:3275).
        std(r0, Offset, TMP1);
      }
    }
  }
}

DEF_OP(Fence) {
  auto Op = IROp->C<IR::IROp_Fence>();
  switch (Op->Fence) {
  case IR::FenceType::Load:             lwsync(); isync(); break;
  case IR::FenceType::LoadStore:        hwsync(); break;
  // Store: DMB ISHST, the only producer (Barrier() in
  // TranslateBranchSystem.cpp). `lwsync` gives the LOCAL order this asks for --
  // stores before the barrier reach memory before stores after it -- but not
  // the CUMULATIVITY. An AArch64 barrier's ordering is cumulative over
  // coherence order as well as over reads-from, because AArch64 is
  // other-multi-copy-atomic; lwsync's is not, and ppc.cat therefore allows the
  // R shape where P0's post-barrier store loses the coherence race to P1 and
  // P1's later load still misses P0's pre-barrier store. `sync` is cumulative
  // over co and forbids it. unittests/MemoryModel/check.sh pins this with two
  // hand-built controls (CO-R1, CO-R2) that contain no exclusive at all, so a
  // regression here cannot be mistaken for a reservation-lowering bug.
  case IR::FenceType::Store:            hwsync(); break;
  // Acquire: prior loads ordered before every later load and store, and no
  // more -- the A64 frontend's LDAR/LDAPR trailing fence and DMB ISHLD. lwsync
  // alone gives exactly that on POWER (it orders load->load and load->store).
  // Load's extra isync is the x86 LFENCE half, a speculation barrier AArch64
  // acquire does not ask for; it cost one more barrier on every LDAR, which a
  // V8 run executes ~17M times (checklist P7). Validated by
  // unittests/A64Frontend/litmus.c: with this case emitting nothing,
  // mp+dmb.ishst+dmb.ishld fails on every run.
  case IR::FenceType::Acquire:          lwsync(); break;
  default:                              hwsync(); break;
  }
}

DEF_OP(Prefetch) {
  auto Op = IROp->C<IR::IROp_Prefetch>();
  // The op carries an addressing mode, not a finished address: the A64
  // frontend's PRFM hands over the base with the guest's own displacement or
  // index+extend, exactly as its loads and stores do. dcbt/dcbtst are X-form
  // (EA = (RA|0) + RB) with no displacement, so an index is free and a
  // displacement costs the addi MaterializeAddr emits. This used to read
  // Op->Addr alone and silently prefetch the base, which for the unsigned
  // offset form -- the overwhelming majority of guest PRFMs -- is a different
  // cache line from the one the guest asked for.
  uint64_t OffC = 0;
  const bool OffValid = !Op->Offset.IsInvalid();
  const bool OffConst = OffValid && IsInlineConstant(Op->Offset, &OffC);
  const MemOffsetOperand Off {OffValid, OffConst, OffC, (OffValid && !OffConst) ? GetReg(Op->Offset) : r0, Op->OffsetType, Op->OffsetScale};
  const MemAddrForm EAF = MakeAddrForm(*this, GetReg(Op->Addr), Off, CTX->HostFeatures.SupportsISA30);
  // PREFETCHW / prefetch-for-store is `dcbtst`, a DIFFERENT OPCODE (XO 246),
  // not a TH encoding of dcbt. This used to emit `dcbt RA,RB,16`, which the
  // assembler spells `dcbtt` — a non-transient LOAD touch. The line arrived
  // shared, so the store the guest was prefetching for still paid the full
  // read-for-ownership; the store hint was silently dropped. CacheLevel and
  // Stream stay advisory and unused (their dcbt/dcbtst TH stream encodings
  // want a measured depth, which we do not have).
  //
  // A touch cannot raise a data storage exception: an unmapped, protected or
  // mtrack-write-protected address is dropped by the hardware. Nothing here
  // needs a fault path.
  if (EAF.HasIndex) {
    // Base in RA (GetReg never returns r0, so RA is never the literal zero)
    // and the index in RB.
    if (Op->ForStore) {
      dcbtst(EAF.Base, EAF.Index);
    } else {
      dcbt(EAF.Base, EAF.Index);
    }
    return;
  }
  const GPR Addr = MaterializeAddr(*this, EAF);
  if (Op->ForStore) {
    dcbtst(r0, Addr);
  } else {
    dcbt(r0, Addr);
  }
}

// =========================================================================
// Non-temporal store
// =========================================================================

DEF_OP(VStoreNonTemporal) {
  auto Op   = IROp->C<IR::IROp_VStoreNonTemporal>();
  auto Src  = GetVReg(Op->Value);
  auto Addr = GetReg(Op->Addr);
  li(TMP4, Op->Offset);
  stvxl(Src, Addr, TMP4);  // LRU hint = non-temporal
}

DEF_OP(VStoreNonTemporalPair) {
  auto Op   = IROp->C<IR::IROp_VStoreNonTemporalPair>();
  auto Addr = GetReg(Op->Addr);
  li(TMP4, 0);
  stvxl(GetVReg(Op->ValueLow), Addr, TMP4);
  li(TMP4, 16);
  stvxl(GetVReg(Op->ValueHigh), Addr, TMP4);
}

DEF_OP(VLoadNonTemporal) {
  auto Op   = IROp->C<IR::IROp_VLoadNonTemporal>();
  auto Dst  = GetVReg(Node);
  auto Addr = GetReg(Op->Addr);
  li(TMP4, Op->Offset);
  lvxl(Dst, Addr, TMP4);
}

// =========================================================================
// Context clear (zero out x86 registers)
// =========================================================================

DEF_OP(ContextClear) {
  // Zero `Length` bytes of context state at `STATE + Offset`. The IR uses this
  // to wipe ranges like avx_high[..] after vzeroupper / VEX-encoded ops on
  // YMM. The previous implementation wiped *every* SRA register (incl. RSP) —
  // catastrophic when the IR only meant to clear avx_high.
  auto Op = IROp->C<IR::IROp_ContextClear>();
  const int32_t Offset = static_cast<int32_t>(Op->Offset);
  const int32_t Length = static_cast<int32_t>(Op->Size);

  vspltisw(VTMP1, 0);                          // VTMP1 = {0}
  int32_t Pos = 0;
  // 16-byte chunks via stvx (Length is typically a multiple of 16 for AVX clears).
  while (Pos + 16 <= Length) {
    LoadConstant(TMP1, static_cast<uint32_t>(Offset + Pos));
    stvx(VTMP1, STATE, TMP1);
    Pos += 16;
  }
  // Tail in 8-byte chunks.
  while (Pos + 8 <= Length) {
    if (Offset + Pos >= -32768 && Offset + Pos <= 32764 && ((Offset + Pos) & 3) == 0) {
      std(r0, static_cast<int16_t>(Offset + Pos), STATE);
    } else {
      LoadConstant(TMP1, static_cast<uint32_t>(Offset + Pos));
      stdx(r0, STATE, TMP1);
    }
    Pos += 8;
  }
  // Trailing bytes (rare).
  while (Pos < Length) {
    if (Offset + Pos >= -32768 && Offset + Pos <= 32767) {
      stb(r0, static_cast<int16_t>(Offset + Pos), STATE);
    } else {
      LoadConstant(TMP1, static_cast<uint32_t>(Offset + Pos));
      stbx(r0, STATE, TMP1);
    }
    Pos += 1;
  }
}

// =========================================================================
// Masked vector loads/stores
// =========================================================================
//
// VLoad/StoreVectorMasked back x86 VPMASKMOV/VMASKMOV (AVX/AVX2). We handle
// only the 128-bit case here; 256-bit lowers to two 128-bit ops via the
// AVX-128 path. Per-element conditional load/store: for each LE element i,
// if the high bit of MaskReg's element i is set, copy element i between
// memory[Addr + Offset + i*ElemSz] and the vector. Loaded elements are
// zero on mask=0; stored elements leave memory untouched on mask=0.
//
// The implementation spills the vector to the stack scratch slot, then
// loops scalar over each element with a per-element mask test branch.
// This is slow but correct, and matches the ARM64 fallback path used when
// SVE is unavailable.

// Helper: set CR1.EQ = (sign bit of the loaded mask element is clear), so the
// caller can branch to its Skip label with MaskTestSkipCC. Result of load
// already in TMP1 (zero-extended by the lbz/lhz/lwz/ld above); sz is the
// element size in bytes.
//
// The test lands in CR1, not CR0, and uses no record form. The record forms
// (andi., rlwinm., rldicl.) that this used to emit write CR0 — and CR0 is
// where the backend keeps the guest's packed N/Z (N = CR0.LT, Z = CR0.EQ,
// ALUOps.cpp DEF_OP(LoadNZCV)). A masked vector load/store is not a
// flag-setting guest instruction, so guest NZCV is live across it and those
// record forms clobbered N and Z, exactly like the andi. that used to sit in
// DEF_OP(LoadFPSR). The earlier note here worried about XER.CA for the
// 64-bit case and picked rldicl. over sradi. for it; CR0 needed the same
// care. Same shape as VUShrSWide & co. in VectorOps.cpp, which compare into
// cr(1) for this reason.
//
// rldicl RA,RS,64-b,63 rotates the sign bit (LE bit b = sz*8-1) down to bit 0
// and masks everything else away; cmpdi then reads it into CR1. Rc=0
// throughout, and rldicl/cmpdi touch no XER bit either, so the guest's C and
// V (XER.CA/OV) survive as before.
static constexpr PPC64Emitter::Cond MaskTestSkipCC = {12, 4 * 1 + 2};  // beq cr1

static void EmitMaskBitTestSkip(PPC64JITCore* j, int sz) {
  const uint32_t SignBit = static_cast<uint32_t>(sz) * 8 - 1;
  j->rldicl(TMP1, TMP1, 64 - SignBit, 63);
  j->cmpdi(PPC64Emitter::cr(1), TMP1, 0);
}

DEF_OP(VLoadVectorMasked) {
  const auto Op       = IROp->C<IR::IROp_VLoadVectorMasked>();
  const auto OpSize   = IROp->Size;
  const auto ElemSz   = IR::OpSizeToSize(IROp->ElementSize);
  const auto Dst      = GetVReg(Node);
  const auto MaskReg  = GetVReg(Op->Mask);
  const auto MemReg   = GetReg(Op->Addr);
  LOGMAN_THROW_A_FMT(OpSize == IR::OpSize::i128Bit, "VLoadVectorMasked: only 128-bit supported on PPC64LE");
  const size_t NumElements = IR::NumElements(OpSize, IROp->ElementSize);

  GPR Base = ComputeAddress(MemReg, Op->Offset, Op->OffsetType, Op->OffsetScale);
  // ComputeAddress may return TMP3 when the offset is non-trivial; preserve it.
  if (Base == TMP3) { mr(TMP4, Base); Base = TMP4; }

  // Spill mask to stack[r1-32 .. r1-16]; zero-init result slot at [r1-16 .. r1).
  addi(TMP3, r1, -32);
  li(TMP2, 0);
  stvx(MaskReg, TMP3, TMP2);
  std(r0, -16, r1);
  std(r0,  -8, r1);

  for (size_t i = 0; i < NumElements; ++i) {
    const int16_t MaskOff = static_cast<int16_t>(-32 + i * ElemSz);
    const int16_t DstOff  = static_cast<int16_t>(-16 + i * ElemSz);
    switch (ElemSz) {
    case 1: lbz(TMP1, MaskOff, r1); break;
    case 2: lhz(TMP1, MaskOff, r1); break;
    case 4: lwz(TMP1, MaskOff, r1); break;
    case 8: ld (TMP1, MaskOff, r1); break;
    default: ERROR_AND_DIE_FMT("VLoadVectorMasked: bad ElemSz {}", ElemSz);
    }
    EmitMaskBitTestSkip(this, ElemSz);
    auto Skip = PPC64Emitter::Label{};
    bc(MaskTestSkipCC, &Skip);
    // Compute element address index reg.
    GPR Idx = r0;
    if (i != 0) { LoadConstant(TMP2, static_cast<uint64_t>(i * ElemSz)); Idx = TMP2; }
    switch (ElemSz) {
    case 1: lbzx(TMP2, Base, Idx); stb(TMP2, DstOff, r1); break;
    case 2: lhzx(TMP2, Base, Idx); sth(TMP2, DstOff, r1); break;
    case 4: lwzx(TMP2, Base, Idx); stw(TMP2, DstOff, r1); break;
    case 8: ldx (TMP2, Base, Idx); std(TMP2, DstOff, r1); break;
    }
    Bind(&Skip);
  }

  addi(TMP3, r1, -16);
  li(TMP2, 0);
  lvx(Dst, TMP3, TMP2);
}

DEF_OP(VStoreVectorMasked) {
  const auto Op       = IROp->C<IR::IROp_VStoreVectorMasked>();
  const auto OpSize   = IROp->Size;
  const auto ElemSz   = IR::OpSizeToSize(IROp->ElementSize);
  const auto Data     = GetVReg(Op->Data);
  const auto MaskReg  = GetVReg(Op->Mask);
  const auto MemReg   = GetReg(Op->Addr);
  LOGMAN_THROW_A_FMT(OpSize == IR::OpSize::i128Bit, "VStoreVectorMasked: only 128-bit supported on PPC64LE");
  const size_t NumElements = IR::NumElements(OpSize, IROp->ElementSize);

  GPR Base = ComputeAddress(MemReg, Op->Offset, Op->OffsetType, Op->OffsetScale);
  if (Base == TMP3) { mr(TMP4, Base); Base = TMP4; }

  // Spill mask to [r1-32 .. r1-16] and data to [r1-16 .. r1).
  li(TMP2, 0);
  addi(TMP3, r1, -32);
  stvx(MaskReg, TMP3, TMP2);
  addi(TMP3, r1, -16);
  stvx(Data,    TMP3, TMP2);

  for (size_t i = 0; i < NumElements; ++i) {
    const int16_t MaskOff = static_cast<int16_t>(-32 + i * ElemSz);
    const int16_t DataOff = static_cast<int16_t>(-16 + i * ElemSz);
    switch (ElemSz) {
    case 1: lbz(TMP1, MaskOff, r1); break;
    case 2: lhz(TMP1, MaskOff, r1); break;
    case 4: lwz(TMP1, MaskOff, r1); break;
    case 8: ld (TMP1, MaskOff, r1); break;
    default: ERROR_AND_DIE_FMT("VStoreVectorMasked: bad ElemSz {}", ElemSz);
    }
    EmitMaskBitTestSkip(this, ElemSz);
    auto Skip = PPC64Emitter::Label{};
    bc(MaskTestSkipCC, &Skip);
    // Use a displacement form rather than an indexed store: the prior code
    // materialised the byte offset into TMP4 and used st[bhwd]x(rs, Base, TMP4),
    // but `Base` is also TMP4 whenever ComputeAddress returned via TMP3 (the
    // mr-to-TMP4 alias guard), so loading the offset into TMP4 silently clobbered
    // Base and we ended up storing to (i*ElemSz)+(i*ElemSz). With a displacement
    // store Base stays in TMP4 untouched. i*ElemSz <= 24 fits int16 easily and
    // is always 4-byte-aligned when ElemSz>=4 (required by std/stw).
    const int16_t ElemOff = static_cast<int16_t>(i * ElemSz);
    switch (ElemSz) {
    case 1: lbz(TMP2, DataOff, r1); stb(TMP2, ElemOff, Base); break;
    case 2: lhz(TMP2, DataOff, r1); sth(TMP2, ElemOff, Base); break;
    case 4: lwz(TMP2, DataOff, r1); stw(TMP2, ElemOff, Base); break;
    case 8: ld (TMP2, DataOff, r1); std(TMP2, ElemOff, Base); break;
    }
    Bind(&Skip);
  }
}

// AVX2 VSIB gather (VPGATHERD*, VGATHERDPS/PD, VGATHERQPS/PD). Per-element
// software loop using stack-roundtrip to extract vector lanes. POWER8 has no
// scalar element-extract for arbitrary-index vectors, so we spill mask, the
// index vector(s), and the incoming-merge vector to the stack, then process
// each element with regular GPR loads/stores.
//
// Stack frame (all offsets relative to r1; ELFv2 ABI guarantees 16-byte
// alignment, so all 16-byte slots below are 16-byte aligned for stvx/lvx):
//   r1-64 .. r1-48   Mask spill          (16 bytes)
//   r1-48 .. r1-32   VectorIndexLow      (16 bytes)
//   r1-32 .. r1-16   VectorIndexHigh     (16 bytes; only used if needed)
//   r1-16 .. r1       Result             (initialised from Incoming)
//
// Invariant 7 (r0=zero in load index forms): we use a real scratch GPR for
// the displacement index into the spill area, never r0.
namespace {
constexpr int16_t kMaskOff   = -64;
constexpr int16_t kIdxLoOff  = -48;
constexpr int16_t kIdxHiOff  = -32;
constexpr int16_t kResultOff = -16;
}

DEF_OP(VLoadVectorGatherMasked) {
  const auto Op       = IROp->C<IR::IROp_VLoadVectorGatherMasked>();
  const auto OpSize   = IROp->Size;
  const auto ElemSz   = IR::OpSizeToSize(IROp->ElementSize);
  const auto IdxSz    = IR::OpSizeToSize(Op->VectorIndexElementSize);
  const auto OffsetScale = Op->OffsetScale;
  const size_t DataElementOffsetStart  = Op->DataElementOffsetStart;
  const size_t IndexElementOffsetStart = Op->IndexElementOffsetStart;
  const bool   AddrSize64 = Op->AddrSize == IR::OpSize::i64Bit;

  LOGMAN_THROW_A_FMT(OpSize == IR::OpSize::i128Bit,
                     "VLoadVectorGatherMasked: PPC64LE only sees 128-bit (AVX_128 split path)");
  LOGMAN_THROW_A_FMT(IdxSz == 4 || IdxSz == 8,
                     "VLoadVectorGatherMasked: bad VectorIndexElementSize {}", IdxSz);

  const auto Dst         = GetVReg(Node);
  const auto IncomingDst = GetVReg(Op->Incoming);
  const auto MaskReg     = GetVReg(Op->Mask);
  const auto VIdxLow     = GetVReg(Op->VectorIndexLow);

  const bool HasBase = !Op->AddrBase.IsInvalid();
  const bool HasHigh = !Op->VectorIndexHigh.IsInvalid();

  // Element counts. NumDataElements is clamped both by the data-vector size
  // and by the available index lanes (IndexElementOffsetStart consumes some).
  const size_t NumAddrElements = (HasHigh ? 32u : 16u) / IdxSz;
  const size_t NumDataElements = std::min<size_t>(IR::OpSizeToSize(OpSize) / ElemSz, NumAddrElements);

  // Spill state to stack.
  LoadConstant(TMP1, static_cast<uint64_t>(static_cast<int64_t>(kMaskOff)));
  stvx(MaskReg, r1, TMP1);
  LoadConstant(TMP1, static_cast<uint64_t>(static_cast<int64_t>(kIdxLoOff)));
  stvx(VIdxLow, r1, TMP1);
  if (HasHigh) {
    const auto VIdxHigh = GetVReg(Op->VectorIndexHigh);
    LoadConstant(TMP1, static_cast<uint64_t>(static_cast<int64_t>(kIdxHiOff)));
    stvx(VIdxHigh, r1, TMP1);
  }
  LoadConstant(TMP1, static_cast<uint64_t>(static_cast<int64_t>(kResultOff)));
  stvx(IncomingDst, r1, TMP1);

  // Snapshot BaseAddr to a stable scratch (the input GPR may not be reachable
  // through r0 in addi semantics, and we may need to mask it for 32-bit guest).
  GPR Base = r0;  // sentinel "no base"
  if (HasBase) {
    Base = GetReg(Op->AddrBase);
    if (!AddrSize64) {
      // In 32-bit guest mode, or when AddrSize is i32Bit, mask to 32 bits.
      // Use TMP4 as a stable copy.
      rldicl(TMP4, Base, 0, 32);
      Base = TMP4;
    }
  }

  for (size_t i = DataElementOffsetStart, IndexElement = IndexElementOffsetStart;
       i < NumDataElements; ++i, ++IndexElement) {
    auto Skip = PPC64Emitter::Label{};

    // --- Mask test: load element i of MaskReg from spill, test sign bit. ---
    const int16_t MaskElemOff = static_cast<int16_t>(kMaskOff + i * ElemSz);
    switch (ElemSz) {
    case 1: lbz(TMP1, MaskElemOff, r1); break;
    case 2: lhz(TMP1, MaskElemOff, r1); break;
    case 4: lwz(TMP1, MaskElemOff, r1); break;
    case 8: ld (TMP1, MaskElemOff, r1); break;
    default:
      ERROR_AND_DIE_FMT("VLoadVectorGatherMasked: bad ElemSz {}", ElemSz);
    }
    EmitMaskBitTestSkip(this, ElemSz);
    bc(MaskTestSkipCC, &Skip);

    // --- Load index element (sign-extended). Honour IndexElementOffsetStart
    //     and the low/high vector split. ---
    const size_t LowLanes  = 16 / IdxSz;
    const bool   FromHigh  = (IndexElement >= LowLanes);
    const size_t LaneInBlk = FromHigh ? (IndexElement - LowLanes) : IndexElement;
    const int16_t IdxBase  = FromHigh ? kIdxHiOff : kIdxLoOff;
    const int16_t IdxOff   = static_cast<int16_t>(IdxBase + LaneInBlk * IdxSz);
    if (FromHigh) {
      LOGMAN_THROW_A_FMT(HasHigh, "Index element overflow without VectorIndexHigh");
    }
    if (IdxSz == 4) {
      lwa(TMP2, IdxOff, r1);   // sign-extend 32-bit index to 64-bit
    } else {
      ld(TMP2, IdxOff, r1);
    }

    // --- Compute address = Base + index*OffsetScale. ---
    if (OffsetScale != 1) {
      sldi(TMP2, TMP2, __builtin_ctz(OffsetScale));
    }
    GPR EA = TMP2;
    if (HasBase) {
      add(TMP3, Base, TMP2);
      EA = TMP3;
    }
    if (!AddrSize64) {
      // Mask to 32 bits per AddrSize=i32Bit.
      rldicl(TMP3, EA, 0, 32);
      EA = TMP3;
    }

    // --- Load ElemSz bytes from EA, store into result spill slot i. ---
    const int16_t DstElemOff = static_cast<int16_t>(kResultOff + i * ElemSz);
    // We need a scratch GPR for the result slot index; use TMP1.
    switch (ElemSz) {
    case 1: lbzx(TMP1, r0, EA); stb(TMP1, DstElemOff, r1); break;
    case 2: lhzx(TMP1, r0, EA); sth(TMP1, DstElemOff, r1); break;
    case 4: lwzx(TMP1, r0, EA); stw(TMP1, DstElemOff, r1); break;
    case 8: ldx (TMP1, r0, EA); std(TMP1, DstElemOff, r1); break;
    }

    Bind(&Skip);
  }

  // Materialise result vector.
  LoadConstant(TMP1, static_cast<uint64_t>(static_cast<int64_t>(kResultOff)));
  lvx(Dst, r1, TMP1);
}

DEF_OP(VLoadVectorGatherMaskedQPS) {
  // VPGATHERQPS / VPGATHERQD: 32-bit data elements gathered via 64-bit
  // address indices. Output is a single 128-bit vector; up to 4 32-bit
  // elements (2 if VectorIndexHigh is Invalid). Mask is 32-bit per element.
  const auto Op = IROp->C<IR::IROp_VLoadVectorGatherMaskedQPS>();
  const auto OffsetScale = Op->OffsetScale;
  const bool AddrSize64  = Op->AddrSize == IR::OpSize::i64Bit;

  LOGMAN_THROW_A_FMT(IROp->Size == IR::OpSize::i128Bit,
                     "VLoadVectorGatherMaskedQPS: only 128-bit dst supported");
  LOGMAN_THROW_A_FMT(IROp->ElementSize == IR::OpSize::i32Bit,
                     "VLoadVectorGatherMaskedQPS: ElementSize must be 32-bit");

  const auto Dst         = GetVReg(Node);
  const auto IncomingDst = GetVReg(Op->Incoming);
  const auto MaskReg     = GetVReg(Op->MaskReg);
  const auto VIdxLow     = GetVReg(Op->VectorIndexLow);

  const bool HasBase = !Op->AddrBase.IsInvalid();
  const bool HasHigh = !Op->VectorIndexHigh.IsInvalid();

  // Number of data elements = number of 64-bit indices available, capped at 4.
  const size_t NumDataElements = HasHigh ? 4u : 2u;
  constexpr size_t ElemSz = 4;  // 32-bit data
  constexpr size_t IdxSz  = 8;  // 64-bit index

  // Spill state.
  LoadConstant(TMP1, static_cast<uint64_t>(static_cast<int64_t>(kMaskOff)));
  stvx(MaskReg, r1, TMP1);
  LoadConstant(TMP1, static_cast<uint64_t>(static_cast<int64_t>(kIdxLoOff)));
  stvx(VIdxLow, r1, TMP1);
  if (HasHigh) {
    const auto VIdxHigh = GetVReg(Op->VectorIndexHigh);
    LoadConstant(TMP1, static_cast<uint64_t>(static_cast<int64_t>(kIdxHiOff)));
    stvx(VIdxHigh, r1, TMP1);
  }
  LoadConstant(TMP1, static_cast<uint64_t>(static_cast<int64_t>(kResultOff)));
  stvx(IncomingDst, r1, TMP1);

  GPR Base = r0;
  if (HasBase) {
    Base = GetReg(Op->AddrBase);
    if (!AddrSize64) {
      rldicl(TMP4, Base, 0, 32);
      Base = TMP4;
    }
  }

  for (size_t i = 0; i < NumDataElements; ++i) {
    auto Skip = PPC64Emitter::Label{};

    // Mask is 32-bit per element. Test bit 31.
    const int16_t MaskElemOff = static_cast<int16_t>(kMaskOff + i * ElemSz);
    lwz(TMP1, MaskElemOff, r1);
    EmitMaskBitTestSkip(this, ElemSz);
    bc(MaskTestSkipCC, &Skip);

    // 64-bit index: lanes 0,1 from IdxLow, lanes 2,3 from IdxHigh.
    const bool   FromHigh  = (i >= 2);
    const size_t LaneInBlk = FromHigh ? (i - 2) : i;
    const int16_t IdxBase  = FromHigh ? kIdxHiOff : kIdxLoOff;
    const int16_t IdxOff   = static_cast<int16_t>(IdxBase + LaneInBlk * IdxSz);
    ld(TMP2, IdxOff, r1);

    if (OffsetScale != 1) {
      sldi(TMP2, TMP2, __builtin_ctz(OffsetScale));
    }
    GPR EA = TMP2;
    if (HasBase) {
      add(TMP3, Base, TMP2);
      EA = TMP3;
    }
    if (!AddrSize64) {
      rldicl(TMP3, EA, 0, 32);
      EA = TMP3;
    }

    const int16_t DstElemOff = static_cast<int16_t>(kResultOff + i * ElemSz);
    lwzx(TMP1, r0, EA);
    stw(TMP1, DstElemOff, r1);

    Bind(&Skip);
  }

  LoadConstant(TMP1, static_cast<uint64_t>(static_cast<int64_t>(kResultOff)));
  lvx(Dst, r1, TMP1);
}
// VLoadVectorElement / VStoreVectorElement: implemented in VectorOps.cpp.

// VBroadcastFromMem: load `ElementSize` bytes from [Address] and broadcast
// across all lanes of a 128-bit destination vector. x86 `vpbroadcast{b,w,d,q}`
// with memory operand lowers here. We don't support 256-bit; the upstream
// AVX-128 lowering emits two paired 128-bit broadcasts when needed.
//
// Op_Unhandled silently no-ops in release builds when no fallback handler is
// registered, leaving the destination vreg with stale data — that was
// observed to corrupt main_arena.bins[] during glibc-static startup
// (hello_static SIGSEGV in _int_malloc / tcache_init), since glibc uses
// memory-source vpbroadcastq heavily for arena initialization. Implement.
DEF_OP_VSX(VBroadcastFromMem) {
  const auto Op = IROp->C<IR::IROp_VBroadcastFromMem>();
  const auto Dst = GetVSXReg(Node);
  GPR MemReg = GetReg(Op->Address);
  const auto ElementSize = Op->Header.ElementSize;

  // 4, 8 and 16-byte elements ONLY -- see IR.json. The A64 frontend's
  // LD1R-LD4R routes a 1 or 2-byte element through LoadMem + VDupFromGPR
  // instead (TranslateSIMDLoadStore.cpp), because a byte or halfword splat
  // exists only as vspltb/vsplth, which are VMX-form and so cannot name a
  // pinned low-bank register. Keeping them out of this op is what lets every
  // arm below be VSX-form, which is what makes the op VSXClean -- a guest
  // `ld1r` into V16-V31 then costs exactly what the same `ld1r` into V0-V15
  // costs, with no copy out of the low bank.
  //
  // The wide sizes have a real load-and-splat, so the whole operation is ONE
  // instruction and no GPR is touched at all. That is the point of routing
  // LD1R here rather than through a GPR load plus a dup: the round-trip
  // through the GPR was the cost, not the splat.
  switch (ElementSize) {
  case IR::OpSize::i32Bit:
    if (CTX->HostFeatures.SupportsISA30) {
      // Reads exactly the 4 bytes the guest asked for. Widening to lxvdsx
      // would be one instruction too, but it would fault on a 4-byte access
      // whose next 4 bytes are unmapped.
      lxvwsx(Dst, MemReg, r0);
      return;
    }
    // Pre-3.0 has no word load-and-splat. mtvsrd defines BE dword 0
    // (phys[0..7]) and leaves BE dword 1 UNDEFINED per ISA, and word index 3
    // reads phys[12..15] -- in the undefined half -- so duplicate the defined
    // doubleword into both halves first (same pattern as VShlI i64,
    // invariant 0a). xxspltw rather than vspltw: identical semantics at the
    // same index, VSX-form, so it can write the low bank.
    lwzx(TMP1, MemReg, r0);
    mtvsrd(VTMP1, TMP1);
    xxpermdi(VTMP1, VTMP1, VTMP1, 0);
    xxspltw(Dst, VTMP1, 3);
    return;
  case IR::OpSize::i64Bit:
    // lxvdsx is exactly this operation in one instruction: load a doubleword
    // and splat it into both halves. ISA 2.06, so it is the lowering on BOTH
    // levels -- on POWER8 it replaces a four-instruction GPR round-trip
    // (ld, mtvsrd, xxpermdi, vmr) that a guest `ld1r {v.2d}` used to cost.
    // Byte-identical to that sequence, checked with an asymmetric value at a
    // non-16-byte-aligned address (lxvdsx does not truncate the EA the way lvx
    // does, and does not byte-reverse). Still no vsldoi-after-mtvsrd: that
    // would read the ISA-undefined doubleword.
    lxvdsx(Dst, r(0), MemReg);
    return;
  case IR::OpSize::i128Bit:
    // 128-bit "broadcast" is just a 128-bit load.
    LoadUnalignedV128(Dst, MemReg);
    return;
  default:
    // Not Op_Unhandled: that logs through the assert family, which is compiled
    // out of a Release build, and this has to be a hard stop in every build --
    // a silently skipped broadcast leaves the destination holding whatever was
    // in the register and the guest reads it as the loaded value.
    ERROR_AND_DIE_FMT("VBroadcastFromMem: element size {} is not one of 4/8/16", static_cast<uint32_t>(ElementSize));
  }
}

DEF_OP(MemRedirect) {
  // Zero-spill in-JIT PPC64LE lowering for MemRedirect (memset / memcpy / memmove).
  //
  // Replaces the former DEF_OP(Thunk) C-call path, which spilled and refilled all
  // 32 guest VSRs (~110 cycles) on every redirected call. By staying inside the
  // JIT buffer and using only backend scratch registers (TMP1..TMP4, VTMP1_VSX,
  // VTMP2_VSX, CTR, and CR7), guest X0..X30, V0..V31, CR0, XER, and
  // r0 == 0 remain untouched in their pinned registers:
  //   - Crossing cost is 0 cycles; X0 already holds Dest (the C return value).
  //   - Mid-copy guest page faults (guard pages, GC write barriers, mtrack SMC)
  //     and async signals run with WasInJIT == true, so SpillSRA / RestoreContext
  //     preserve and resume the exact in-flight instruction at NIP.
  auto Op = IROp->C<IR::IROp_MemRedirect>();
  const GPR DestReg = GetReg(Op->Dest);
  const GPR SrcReg  = GetReg(Op->SrcOrFill);
  const GPR SizeReg = GetReg(Op->Size);
  const auto Kind   = static_cast<FEXCore::Context::MemRedirectKind>(Op->Kind);

  constexpr PPC64Emitter::Cond CR7_LT = {12, 28};
  constexpr PPC64Emitter::Cond CR7_EQ = {12, 30};
  constexpr PPC64Emitter::Cond CR7_NE = { 4, 30};

  const bool HasISA30 = CTX->HostFeatures.SupportsISA30;
  PPC64Emitter::Label Done;

  if (Kind == FEXCore::Context::MemRedirectKind::Memset) {
    PPC64Emitter::Label SmallSet, SetTail64, Set64Loop, NonZeroVec;

    mr(TMP1, DestReg);
    mr(TMP3, SizeReg);
    cmpldi(cr(7), TMP3, 0);
    bc(CR7_EQ, &Done);

    // Replicate low byte of SrcReg across all 8 bytes of TMP2 without touching CR0/XER.
    rlwinm(TMP2, SrcReg, 0, 24, 31);
    rlwimi(TMP2, TMP2, 8, 16, 23);
    rlwimi(TMP2, TMP2, 16, 0, 15);
    rldimi(TMP2, TMP2, 32, 0);

    cmpldi(cr(7), TMP3, 16);
    bc(CR7_LT, &SmallSet);

    if (HasISA30) {
      mtvsrdd(VTMP1_VSX, TMP2, TMP2);
    } else {
      mtvsrd(VTMP1_VSX, TMP2);
      xxpermdi(VTMP1_VSX, VTMP1_VSX, VTMP1_VSX, 0);
    }

    // Fast zero-fill using 128B cache-line dcbz on POWER9+ when fill == 0 and size >= 256.
    if (HasISA30 && CTX->HostFeatures.DCacheLineSize == 128) {
      cmpldi(cr(7), TMP2, 0);
      bc(CR7_NE, &NonZeroVec);
      cmpldi(cr(7), TMP3, 256);
      bc(CR7_LT, &NonZeroVec);

      // Zero the unaligned head (up to 128B) using VTMP1_VSX (full 128-bit zero;
      // VZERO_VSX.dw1 is volatile across host C calls), advance TMP1 to the next
      // 128B boundary, then clear full 128B cache lines directly in L1D.
      stxv(VTMP1_VSX, 0, TMP1);
      stxv(VTMP1_VSX, 16, TMP1);
      stxv(VTMP1_VSX, 32, TMP1);
      stxv(VTMP1_VSX, 48, TMP1);
      stxv(VTMP1_VSX, 64, TMP1);
      stxv(VTMP1_VSX, 80, TMP1);
      stxv(VTMP1_VSX, 96, TMP1);
      stxv(VTMP1_VSX, 112, TMP1);

      addi(TMP4, TMP1, 128);
      clrrdi(TMP4, TMP4, 7);
      subf(TMP1, TMP1, TMP4); // delta = aligned - orig_cur (1..128)
      subf(TMP3, TMP1, TMP3); // rem -= delta (>= 128)
      mr(TMP1, TMP4);

      srdi(TMP4, TMP3, 7);
      mtctr(TMP4);
      rldicl(TMP3, TMP3, 0, 57); // rem &= 127 (non-record: CR0 preserved)

      PPC64Emitter::Label DcbzLoop;
      Bind(&DcbzLoop);
      dcbz(r(0), TMP1);
      addi(TMP1, TMP1, 128);
      bdnz(&DcbzLoop);
      // Fall through to NonZeroVec: TMP3 is in [0..127], so 64..127 runs one
      // 64B Set64Loop pass before SetTail64 finishes the remaining 0..63 bytes.
    }

    Bind(&NonZeroVec);
    cmpldi(cr(7), TMP3, 64);
    bc(CR7_LT, &SetTail64);

    srdi(TMP4, TMP3, 6);
    mtctr(TMP4);
    rldicl(TMP3, TMP3, 0, 58); // rem &= 63

    Bind(&Set64Loop);
    if (HasISA30) {
      stxv(VTMP1_VSX, 0, TMP1);
      stxv(VTMP1_VSX, 16, TMP1);
      stxv(VTMP1_VSX, 32, TMP1);
      stxv(VTMP1_VSX, 48, TMP1);
    } else {
      stxvd2x(VTMP1_VSX, r(0), TMP1);
      li(TMP4, 16);
      stxvd2x(VTMP1_VSX, TMP1, TMP4);
      li(TMP4, 32);
      stxvd2x(VTMP1_VSX, TMP1, TMP4);
      li(TMP4, 48);
      stxvd2x(VTMP1_VSX, TMP1, TMP4);
    }
    addi(TMP1, TMP1, 64);
    bdnz(&Set64Loop);

    // 0 <= rem < 64 with original size >= 16: step 32B -> 16B -> overlapping final 16B.
    Bind(&SetTail64);
    cmpldi(cr(7), TMP3, 0);
    bc(CR7_EQ, &Done);

    PPC64Emitter::Label SetSkip32, SetSkip16;
    cmpldi(cr(7), TMP3, 32);
    bc(CR7_LT, &SetSkip32);
    if (HasISA30) {
      stxv(VTMP1_VSX, 0, TMP1);
      stxv(VTMP1_VSX, 16, TMP1);
    } else {
      stxvd2x(VTMP1_VSX, r(0), TMP1);
      li(TMP4, 16);
      stxvd2x(VTMP1_VSX, TMP1, TMP4);
    }
    addi(TMP1, TMP1, 32);
    addi(TMP3, TMP3, -32);
    Bind(&SetSkip32);

    cmpldi(cr(7), TMP3, 16);
    bc(CR7_LT, &SetSkip16);
    if (HasISA30) {
      stxv(VTMP1_VSX, 0, TMP1);
    } else {
      stxvd2x(VTMP1_VSX, r(0), TMP1);
    }
    addi(TMP1, TMP1, 16);
    addi(TMP3, TMP3, -16);
    Bind(&SetSkip16);

    cmpldi(cr(7), TMP3, 0);
    bc(CR7_EQ, &Done);
    add(TMP1, TMP1, TMP3);
    if (HasISA30) {
      stxv(VTMP1_VSX, -16, TMP1);
    } else {
      addi(TMP4, TMP1, -16);
      stxvd2x(VTMP1_VSX, r(0), TMP4);
    }
    b(&Done);

    // 1 <= rem < 16: branch-minimal overlapping power-of-two stores.
    Bind(&SmallSet);
    PPC64Emitter::Label Smalllt8, Smalllt4;
    cmpldi(cr(7), TMP3, 8);
    bc(CR7_LT, &Smalllt8);
    std(TMP2, 0, TMP1);
    add(TMP4, TMP1, TMP3);
    std(TMP2, -8, TMP4);
    b(&Done);

    Bind(&Smalllt8);
    cmpldi(cr(7), TMP3, 4);
    bc(CR7_LT, &Smalllt4);
    stw(TMP2, 0, TMP1);
    add(TMP4, TMP1, TMP3);
    stw(TMP2, -4, TMP4);
    b(&Done);

    Bind(&Smalllt4);
    stb(TMP2, 0, TMP1);
    cmpldi(cr(7), TMP3, 2);
    bc(CR7_LT, &Done);
    add(TMP4, TMP1, TMP3);
    sth(TMP2, -2, TMP4);
    Bind(&Done);
    return;
  }

  if (Kind != FEXCore::Context::MemRedirectKind::Memcpy &&
      Kind != FEXCore::Context::MemRedirectKind::Memmove) {
    ERROR_AND_DIE_FMT("MemRedirect: invalid Kind {}", static_cast<uint32_t>(Op->Kind));
  }

  PPC64Emitter::Label BackwardMove, FwdTail64, Fwd64Loop;
  mr(TMP1, DestReg);
  mr(TMP2, SrcReg);
  mr(TMP3, SizeReg);
  cmpldi(cr(7), TMP3, 0);
  bc(CR7_EQ, &Done);

  if (Kind == FEXCore::Context::MemRedirectKind::Memmove) {
    subf(TMP4, TMP2, TMP1); // TMP4 = dst - src (unsigned)
    cmpldi(cr(7), TMP4, 0);
    bc(CR7_EQ, &Done);
    cmpld(cr(7), TMP4, TMP3);
    bc(CR7_LT, &BackwardMove); // 0 < (dst - src) < len => backward copy required
  }

  // Forward copy (memcpy, and memmove when dst < src or non-overlapping).
  // Each 32B pair loads both 16B halves into VTMP1_VSX/VTMP2_VSX BEFORE storing
  // either half, making even Shift == 1 (src == dst + 1) overlap-exact.
  cmpldi(cr(7), TMP3, 64);
  bc(CR7_LT, &FwdTail64);

  srdi(TMP4, TMP3, 6);
  mtctr(TMP4);
  rldicl(TMP3, TMP3, 0, 58);

  Bind(&Fwd64Loop);
  if (HasISA30) {
    lxv(VTMP1_VSX, 0, TMP2);
    lxv(VTMP2_VSX, 16, TMP2);
    stxv(VTMP1_VSX, 0, TMP1);
    stxv(VTMP2_VSX, 16, TMP1);
    lxv(VTMP1_VSX, 32, TMP2);
    lxv(VTMP2_VSX, 48, TMP2);
    stxv(VTMP1_VSX, 32, TMP1);
    stxv(VTMP2_VSX, 48, TMP1);
  } else {
    li(TMP4, 16);
    lxvd2x(VTMP1_VSX, r(0), TMP2);
    lxvd2x(VTMP2_VSX, TMP2, TMP4);
    stxvd2x(VTMP1_VSX, r(0), TMP1);
    stxvd2x(VTMP2_VSX, TMP1, TMP4);
    li(TMP4, 32);
    lxvd2x(VTMP1_VSX, TMP2, TMP4);
    li(TMP4, 48);
    lxvd2x(VTMP2_VSX, TMP2, TMP4);
    li(TMP4, 32);
    stxvd2x(VTMP1_VSX, TMP1, TMP4);
    li(TMP4, 48);
    stxvd2x(VTMP2_VSX, TMP1, TMP4);
  }
  addi(TMP2, TMP2, 64);
  addi(TMP1, TMP1, 64);
  bdnz(&Fwd64Loop);

  Bind(&FwdTail64);
  {
    PPC64Emitter::Label Skip32, Skip16, Skip8, Skip4, Skip2;
    cmpldi(cr(7), TMP3, 32);
    bc(CR7_LT, &Skip32);
    if (HasISA30) {
      lxv(VTMP1_VSX, 0, TMP2);
      lxv(VTMP2_VSX, 16, TMP2);
      stxv(VTMP1_VSX, 0, TMP1);
      stxv(VTMP2_VSX, 16, TMP1);
    } else {
      li(TMP4, 16);
      lxvd2x(VTMP1_VSX, r(0), TMP2);
      lxvd2x(VTMP2_VSX, TMP2, TMP4);
      stxvd2x(VTMP1_VSX, r(0), TMP1);
      stxvd2x(VTMP2_VSX, TMP1, TMP4);
    }
    addi(TMP2, TMP2, 32);
    addi(TMP1, TMP1, 32);
    addi(TMP3, TMP3, -32);
    Bind(&Skip32);

    cmpldi(cr(7), TMP3, 16);
    bc(CR7_LT, &Skip16);
    if (HasISA30) {
      lxv(VTMP1_VSX, 0, TMP2);
      stxv(VTMP1_VSX, 0, TMP1);
    } else {
      lxvd2x(VTMP1_VSX, r(0), TMP2);
      stxvd2x(VTMP1_VSX, r(0), TMP1);
    }
    addi(TMP2, TMP2, 16);
    addi(TMP1, TMP1, 16);
    addi(TMP3, TMP3, -16);
    Bind(&Skip16);

    cmpldi(cr(7), TMP3, 8);
    bc(CR7_LT, &Skip8);
    ld(TMP4, 0, TMP2);
    std(TMP4, 0, TMP1);
    addi(TMP2, TMP2, 8);
    addi(TMP1, TMP1, 8);
    addi(TMP3, TMP3, -8);
    Bind(&Skip8);

    cmpldi(cr(7), TMP3, 4);
    bc(CR7_LT, &Skip4);
    lwz(TMP4, 0, TMP2);
    stw(TMP4, 0, TMP1);
    addi(TMP2, TMP2, 4);
    addi(TMP1, TMP1, 4);
    addi(TMP3, TMP3, -4);
    Bind(&Skip4);

    cmpldi(cr(7), TMP3, 2);
    bc(CR7_LT, &Skip2);
    lhz(TMP4, 0, TMP2);
    sth(TMP4, 0, TMP1);
    addi(TMP2, TMP2, 2);
    addi(TMP1, TMP1, 2);
    addi(TMP3, TMP3, -2);
    Bind(&Skip2);

    cmpldi(cr(7), TMP3, 1);
    bc(CR7_LT, &Done);
    lbz(TMP4, 0, TMP2);
    stb(TMP4, 0, TMP1);
  }

  if (Kind == FEXCore::Context::MemRedirectKind::Memmove) {
    b(&Done);

    // Backward copy for overlapping memmove with src < dst < src + len.
    Bind(&BackwardMove);
    add(TMP1, TMP1, TMP3); // dst_end
    add(TMP2, TMP2, TMP3); // src_end

    PPC64Emitter::Label BwdTail64, Bwd64Loop;
    cmpldi(cr(7), TMP3, 64);
    bc(CR7_LT, &BwdTail64);

    srdi(TMP4, TMP3, 6);
    mtctr(TMP4);
    rldicl(TMP3, TMP3, 0, 58);

    Bind(&Bwd64Loop);
    if (HasISA30) {
      lxv(VTMP1_VSX, -16, TMP2);
      lxv(VTMP2_VSX, -32, TMP2);
      stxv(VTMP1_VSX, -16, TMP1);
      stxv(VTMP2_VSX, -32, TMP1);
      lxv(VTMP1_VSX, -48, TMP2);
      lxv(VTMP2_VSX, -64, TMP2);
      stxv(VTMP1_VSX, -48, TMP1);
      stxv(VTMP2_VSX, -64, TMP1);
    } else {
      li(TMP4, -16);
      lxvd2x(VTMP1_VSX, TMP2, TMP4);
      li(TMP4, -32);
      lxvd2x(VTMP2_VSX, TMP2, TMP4);
      li(TMP4, -16);
      stxvd2x(VTMP1_VSX, TMP1, TMP4);
      li(TMP4, -32);
      stxvd2x(VTMP2_VSX, TMP1, TMP4);
      li(TMP4, -48);
      lxvd2x(VTMP1_VSX, TMP2, TMP4);
      li(TMP4, -64);
      lxvd2x(VTMP2_VSX, TMP2, TMP4);
      li(TMP4, -48);
      stxvd2x(VTMP1_VSX, TMP1, TMP4);
      li(TMP4, -64);
      stxvd2x(VTMP2_VSX, TMP1, TMP4);
    }
    addi(TMP2, TMP2, -64);
    addi(TMP1, TMP1, -64);
    bdnz(&Bwd64Loop);

    Bind(&BwdTail64);
    PPC64Emitter::Label BSkip32, BSkip16, BSkip8, BSkip4, BSkip2;
    cmpldi(cr(7), TMP3, 32);
    bc(CR7_LT, &BSkip32);
    if (HasISA30) {
      lxv(VTMP1_VSX, -16, TMP2);
      lxv(VTMP2_VSX, -32, TMP2);
      stxv(VTMP1_VSX, -16, TMP1);
      stxv(VTMP2_VSX, -32, TMP1);
    } else {
      li(TMP4, -16);
      lxvd2x(VTMP1_VSX, TMP2, TMP4);
      li(TMP4, -32);
      lxvd2x(VTMP2_VSX, TMP2, TMP4);
      li(TMP4, -16);
      stxvd2x(VTMP1_VSX, TMP1, TMP4);
      li(TMP4, -32);
      stxvd2x(VTMP2_VSX, TMP1, TMP4);
    }
    addi(TMP2, TMP2, -32);
    addi(TMP1, TMP1, -32);
    addi(TMP3, TMP3, -32);
    Bind(&BSkip32);

    cmpldi(cr(7), TMP3, 16);
    bc(CR7_LT, &BSkip16);
    if (HasISA30) {
      lxv(VTMP1_VSX, -16, TMP2);
      stxv(VTMP1_VSX, -16, TMP1);
    } else {
      li(TMP4, -16);
      lxvd2x(VTMP1_VSX, TMP2, TMP4);
      stxvd2x(VTMP1_VSX, TMP1, TMP4);
    }
    addi(TMP2, TMP2, -16);
    addi(TMP1, TMP1, -16);
    addi(TMP3, TMP3, -16);
    Bind(&BSkip16);

    cmpldi(cr(7), TMP3, 8);
    bc(CR7_LT, &BSkip8);
    ld(TMP4, -8, TMP2);
    std(TMP4, -8, TMP1);
    addi(TMP2, TMP2, -8);
    addi(TMP1, TMP1, -8);
    addi(TMP3, TMP3, -8);
    Bind(&BSkip8);

    cmpldi(cr(7), TMP3, 4);
    bc(CR7_LT, &BSkip4);
    lwz(TMP4, -4, TMP2);
    stw(TMP4, -4, TMP1);
    addi(TMP2, TMP2, -4);
    addi(TMP1, TMP1, -4);
    addi(TMP3, TMP3, -4);
    Bind(&BSkip4);

    cmpldi(cr(7), TMP3, 2);
    bc(CR7_LT, &BSkip2);
    lhz(TMP4, -2, TMP2);
    sth(TMP4, -2, TMP1);
    addi(TMP2, TMP2, -2);
    addi(TMP1, TMP1, -2);
    addi(TMP3, TMP3, -2);
    Bind(&BSkip2);

    cmpldi(cr(7), TMP3, 1);
    bc(CR7_LT, &Done);
    lbz(TMP4, -1, TMP2);
    stb(TMP4, -1, TMP1);
  }

  Bind(&Done);
}

} // namespace FEXCore::CPU
