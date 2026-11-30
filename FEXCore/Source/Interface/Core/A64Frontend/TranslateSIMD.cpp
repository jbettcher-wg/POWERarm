// SPDX-License-Identifier: MIT
//
// A64 Advanced SIMD integer translators: copies between general-purpose and
// vector registers, modified immediates, bitwise and compare operations,
// across-lane reductions, widening and narrowing, shifts by immediate, and
// the permutes.
//
// Every result is computed over the 128-bit register. A 64-bit vector
// (Q == 0) result has its upper half cleared on store (StoreVQ). Operations
// whose output lanes depend on input lanes outside the low 64 bits (the
// permutes, pairwise and across-lane operations) build 128-bit operands from
// the low halves first, because the upper half of a Q == 0 input is not part
// of the operand.
#include "Interface/Core/A64Frontend/IRBuilder.h"
#include "Interface/Core/A64Frontend/DecodeTable.h"
#include "Interface/Core/A64Frontend/Decoder.h"
#include "Interface/Core/A64Frontend/TranslateCommon.h"
#include "Interface/Context/Context.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <bit>
#include <cstring>

namespace FEXCore::A64 {
using namespace FEXCore::IR;

namespace {
  OpSize ElementSizeFor(uint32_t Size) {
    return IR::SizeToOpSize(1U << Size);
  }

  // Lowest set bit of a copy/INS imm5 selects the element size.
  // Returns -1 for imm5 & 0xF == 0 (unallocated).
  int CopyElementSize(uint32_t Imm5) {
    if ((Imm5 & 0xF) == 0) {
      return -1;
    }
    return std::countr_zero(Imm5);
  }

  // A64 AdvSIMDExpandImm, returning the 64-bit lane pattern.
  uint64_t AdvSIMDExpandImm(bool Op, uint32_t CMode, uint64_t Imm8) {
    auto Replicate32 = [](uint64_t V) {
      return (V << 32) | V;
    };
    auto Replicate16 = [](uint64_t V) {
      return V * 0x0001000100010001ULL;
    };
    switch (CMode >> 1) {
    case 0b000: return Replicate32(Imm8);
    case 0b001: return Replicate32(Imm8 << 8);
    case 0b010: return Replicate32(Imm8 << 16);
    case 0b011: return Replicate32(Imm8 << 24);
    case 0b100: return Replicate16(Imm8);
    case 0b101: return Replicate16(Imm8 << 8);
    case 0b110:
      if ((CMode & 1) == 0) {
        return Replicate32((Imm8 << 8) | 0xFF);
      }
      return Replicate32((Imm8 << 16) | 0xFFFF);
    default:
      if ((CMode & 1) == 0) {
        if (!Op) {
          return Imm8 * 0x0101010101010101ULL;
        }
        uint64_t Mask {};
        for (unsigned i = 0; i < 8; ++i) {
          if ((Imm8 >> i) & 1) {
            Mask |= 0xFFULL << (i * 8);
          }
        }
        return Mask;
      }
      // cmode 1111: FMOV. Single precision replicated, or double precision.
      {
        const uint64_t Sign = (Imm8 >> 7) & 1;
        const uint64_t B6 = (Imm8 >> 6) & 1;
        if (!Op) {
          const uint64_t Bits32 = (Sign << 31) | ((B6 ^ 1) << 30) | ((B6 ? 0x1FULL : 0) << 25) | ((Imm8 & 0x3F) << 19);
          return Replicate32(Bits32);
        }
        return (Sign << 63) | ((B6 ^ 1) << 62) | ((B6 ? 0xFFULL : 0) << 54) | ((Imm8 & 0x3F) << 48);
      }
    }
  }
} // namespace

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Builds a 128-bit value whose two halves are the low halves of Lower and
// Upper: [Upper.low64 : Lower.low64].
static IREmitter::IRPair<IROp_VInsElementWide> LowHalves(IRBuilder* B, Ref Lower, Ref Upper) {
  return B->_VInsElementWide(OpSize::i128Bit, OpSize::i64Bit, 1, 0, Lower, Upper);
}

// ---------------------------------------------------------------------------
// Copy
// ---------------------------------------------------------------------------

bool IRBuilder::DUP_gen(uint32_t Word) {
  const bool Q = Bit(Word, 30);
  const int Size = CopyElementSize(Bits(Word, 20, 16));
  if (Size < 0 || (Size == 3 && !Q)) {
    return false;
  }
  Ref Result = DupFromGPR(OpSize::i128Bit, ElementSizeFor(Size), LoadX(Bits(Word, 9, 5)));
  StoreVQ(Bits(Word, 4, 0), Q, Result);
  return true;
}

bool IRBuilder::DUP_elt_2(uint32_t Word) {
  const bool Q = Bit(Word, 30);
  const uint32_t Imm5 = Bits(Word, 20, 16);
  const int Size = CopyElementSize(Imm5);
  if (Size < 0 || (Size == 3 && !Q)) {
    return false;
  }
  const uint8_t Index = Imm5 >> (Size + 1);
  Ref Result = DupElement(OpSize::i128Bit, ElementSizeFor(Size), LoadV(Bits(Word, 9, 5)), Index);
  StoreVQ(Bits(Word, 4, 0), Q, Result);
  return true;
}

bool IRBuilder::DUP_elt_1(uint32_t Word) {
  // Scalar DUP (MOV Bd/Hd/Sd/Dd, Vn.<T>[i]): the element, zero-extended to
  // the register. The ARMv8.0 decode allocated only D; later revisions allow
  // every element size, and GCC 16 emits the S form (mov s13, v14.s[1] in
  // cc1's SLP pass) for -march=armv8-a.
  const uint32_t Imm5 = Bits(Word, 20, 16);
  const int Size = CopyElementSize(Imm5);
  if (Size < 0) {
    return false;
  }
  const uint8_t Index = Imm5 >> (Size + 1);
  Ref Result = DupElement(OpSize::i128Bit, ElementSizeFor(Size), LoadV(Bits(Word, 9, 5)), Index);
  StoreVSized(Bits(Word, 4, 0), ElementSizeFor(Size), Result);
  return true;
}

bool IRBuilder::UMOV(uint32_t Word) {
  const bool Q = Bit(Word, 30);
  const uint32_t Imm5 = Bits(Word, 20, 16);
  const int Size = CopyElementSize(Imm5);
  if (Size < 0 || (Q != (Size == 3))) {
    return false;
  }
  const uint8_t Index = Imm5 >> (Size + 1);
  Ref Value = _VExtractToGPR(OpSize::i128Bit, ElementSizeFor(Size), LoadV(Bits(Word, 9, 5)), Index);
  StoreReg(Bits(Word, 4, 0), Q, Value);
  return true;
}

bool IRBuilder::SMOV(uint32_t Word) {
  const bool Q = Bit(Word, 30);
  const uint32_t Imm5 = Bits(Word, 20, 16);
  const int Size = CopyElementSize(Imm5);
  if (Size < 0 || Size == 3 || (Size == 2 && !Q)) {
    return false;
  }
  const uint8_t Index = Imm5 >> (Size + 1);
  Ref Value = _VExtractToGPR(OpSize::i128Bit, ElementSizeFor(Size), LoadV(Bits(Word, 9, 5)), Index);
  Value = _Sbfe(OpSize::i64Bit, 8U << Size, 0, Value);
  StoreReg(Bits(Word, 4, 0), Q, Value);
  return true;
}

bool IRBuilder::INS_gen(uint32_t Word) {
  const uint32_t Imm5 = Bits(Word, 20, 16);
  const int Size = CopyElementSize(Imm5);
  if (Size < 0) {
    return false;
  }
  const uint32_t Rd = Bits(Word, 4, 0);
  const uint8_t Index = Imm5 >> (Size + 1);
  StoreV(Rd, InsGPR(OpSize::i128Bit, ElementSizeFor(Size), Index, LoadV(Rd), LoadX(Bits(Word, 9, 5))));
  return true;
}

bool IRBuilder::INS_elt(uint32_t Word) {
  const uint32_t Imm5 = Bits(Word, 20, 16);
  const int Size = CopyElementSize(Imm5);
  if (Size < 0) {
    return false;
  }
  const uint32_t Rd = Bits(Word, 4, 0);
  const uint8_t DestIndex = Imm5 >> (Size + 1);
  const uint8_t SrcIndex = Bits(Word, 14, 11) >> Size;
  StoreV(Rd, InsElement(OpSize::i128Bit, ElementSizeFor(Size), DestIndex, SrcIndex, LoadV(Rd), LoadV(Bits(Word, 9, 5))));
  return true;
}

// ---------------------------------------------------------------------------
// Modified immediate
// ---------------------------------------------------------------------------

Ref IRBuilder::VectorConstant64(uint64_t Pattern) {
  if (Pattern == 0) {
    return _VectorZero(OpSize::i128Bit);
  }
  // Repeated byte (covers ~0ULL, MOVI/MVNI .8b/.16b, and byte-symmetric patterns):
  // lowers to 1-instruction vspltisb (-16..15) or xxspltib (ISA 3.0).
  const uint64_t Byte = Pattern & 0xFFULL;
  if (Byte * 0x0101010101010101ULL == Pattern) {
    return _VectorImm(OpSize::i128Bit, OpSize::i8Bit, static_cast<uint8_t>(Byte));
  }
  // Repeated 16-bit halfword in VectorImm's zero-extended vspltish range (0..15).
  // Negative -16..-1 halfwords (e.g. 0xFFFB from MVNI .8h #4) must NOT go through
  // VectorImm, whose u8:$Immediate is defined to zero-extend (0xFB -> 0x00FB);
  // they fall through to the repeated 32-bit word path below (li + mtvsrws,
  // 2 insns and VSXClean across V0-V31).
  const uint16_t Half = static_cast<uint16_t>(Pattern & 0xFFFFULL);
  if (static_cast<uint64_t>(Half) * 0x0001000100010001ULL == Pattern) {
    if (Half <= 15u) {
      return _VectorImm(OpSize::i128Bit, OpSize::i16Bit, static_cast<uint8_t>(Half));
    }
  }
  // Repeated 32-bit word (MOVI/MVNI .2s/.4s, FMOV .2s/.4s, and wider halfwords):
  // unsigned 0..15 hits 1-instruction vspltisw via VectorImm; all other words
  // (including -16..-1) use CSE'd sign-extended 32-bit Constant + VSX-clean
  // VDupFromGPRWide(i32) (li/lis + mtvsrws = 2 insns).
  if ((Pattern >> 32) == (Pattern & 0xFFFF'FFFFULL)) {
    const uint32_t UWord = static_cast<uint32_t>(Pattern);
    if (UWord <= 15u) {
      return _VectorImm(OpSize::i128Bit, OpSize::i32Bit, static_cast<uint8_t>(UWord));
    }
    const int32_t SWord = static_cast<int32_t>(UWord);
    return DupFromGPR(OpSize::i128Bit, OpSize::i32Bit,
                      Constant(static_cast<uint64_t>(static_cast<int64_t>(SWord))));
  }
  return DupFromGPR(OpSize::i128Bit, OpSize::i64Bit, Constant(Pattern));
}

bool IRBuilder::MOVI(uint32_t Word) {
  const bool Q = Bit(Word, 30);
  const bool Op = Bit(Word, 29);
  const uint32_t CMode = Bits(Word, 15, 12);
  const uint64_t Imm8 = (Bits(Word, 18, 16) << 5) | Bits(Word, 9, 5);
  const uint32_t Rd = Bits(Word, 4, 0);

  if (CMode == 0b1111 && Op && !Q) {
    return false;
  }

  const uint64_t Imm = AdvSIMDExpandImm(Op, CMode, Imm8);
  const bool IsOrrBic = CMode < 0b1100 && (CMode & 1);
  const bool IsInverted = Op && CMode < 0b1110;

  if (!IsOrrBic) {
    StoreVQ(Rd, Q, VectorConstant64(IsInverted ? ~Imm : Imm));
    return true;
  }
  Ref Value = LoadV(Rd);
  Ref Result = IsInverted ? _VAndn(OpSize::i128Bit, OpSize::i128Bit, Value, VectorConstant64(Imm)) :
                            _VOr(OpSize::i128Bit, OpSize::i128Bit, Value, VectorConstant64(Imm));
  StoreVQ(Rd, Q, Result);
  return true;
}

bool IRBuilder::FMOV_vec_imm(uint32_t Word) {
  // FMOV_2 shares MOVI's layout with cmode 1111.
  return MOVI(Word);
}

// ---------------------------------------------------------------------------
// Three same: arithmetic, bitwise, compares
// ---------------------------------------------------------------------------

bool IRBuilder::SIMDThreeSame(uint32_t Word, ThreeSameOp Op, bool Scalar) {
  const bool Q = Scalar || Bit(Word, 30);
  const uint32_t Size = Bits(Word, 23, 22);
  const bool NoLongElements = Op == ThreeSameOp::UMax || Op == ThreeSameOp::UMin || Op == ThreeSameOp::SMax || Op == ThreeSameOp::SMin;
  if ((Scalar && Size != 3) || (!Q && Size == 3) || (NoLongElements && Size == 3)) {
    return false;
  }
  const auto ES = ElementSizeFor(Size);
  const auto RS = OpSize::i128Bit;
  const uint32_t Rd = Bits(Word, 4, 0);
  Ref A = LoadV(Bits(Word, 9, 5));
  Ref B = LoadV(Bits(Word, 20, 16));

  Ref Result {};
  switch (Op) {
  case ThreeSameOp::Add: Result = _VAdd(RS, ES, A, B); break;
  case ThreeSameOp::Sub: Result = _VSub(RS, ES, A, B); break;
  case ThreeSameOp::CmEq: Result = _VCMPEQ(RS, ES, A, B); break;
  case ThreeSameOp::CmGt: Result = _VCMPGT(RS, ES, A, B); break;
  case ThreeSameOp::CmGe: Result = _VNot(RS, ES, _VCMPGT(RS, ES, B, A)); break;
  // Unsigned compares:
  case ThreeSameOp::CmHs: Result = _VNot(RS, ES, _VCMPGTU(RS, ES, B, A)); break;
  case ThreeSameOp::CmHi: Result = _VCMPGTU(RS, ES, A, B); break;
  case ThreeSameOp::CmTst: Result = _VCMPGTUZ(RS, ES, _VAnd(RS, RS, A, B)); break;
  case ThreeSameOp::UMax: Result = _VUMax(RS, ES, A, B); break;
  case ThreeSameOp::UMin: Result = _VUMin(RS, ES, A, B); break;
  case ThreeSameOp::SMax: Result = _VSMax(RS, ES, A, B); break;
  case ThreeSameOp::SMin: Result = _VSMin(RS, ES, A, B); break;
  }
  StoreVQ(Rd, Q && !Scalar, Result);
  return true;
}

bool IRBuilder::ADD_vector(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::Add, false); }
bool IRBuilder::SUB_2(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::Sub, false); }
bool IRBuilder::CMEQ_reg_2(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::CmEq, false); }
bool IRBuilder::CMGT_reg_2(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::CmGt, false); }
bool IRBuilder::CMGE_reg_2(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::CmGe, false); }
bool IRBuilder::CMHS_2(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::CmHs, false); }
bool IRBuilder::CMHI_2(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::CmHi, false); }
bool IRBuilder::CMTST_2(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::CmTst, false); }
bool IRBuilder::UMAX(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::UMax, false); }
bool IRBuilder::UMIN(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::UMin, false); }
bool IRBuilder::SMAX(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::SMax, false); }
bool IRBuilder::SMIN(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::SMin, false); }
bool IRBuilder::ADD_1(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::Add, true); }
bool IRBuilder::SUB_1(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::Sub, true); }
bool IRBuilder::CMEQ_reg_1(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::CmEq, true); }
bool IRBuilder::CMGT_reg_1(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::CmGt, true); }
bool IRBuilder::CMGE_reg_1(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::CmGe, true); }
bool IRBuilder::CMHS_1(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::CmHs, true); }
bool IRBuilder::CMHI_1(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::CmHi, true); }
bool IRBuilder::CMTST_1(uint32_t Word) { return SIMDThreeSame(Word, ThreeSameOp::CmTst, true); }

bool IRBuilder::SIMDLogical(uint32_t Word) {
  // AND/BIC/ORR/ORN (U=0) and EOR/BSL/BIT/BIF (U=1), selected by size.
  const bool Q = Bit(Word, 30);
  const bool U = Bit(Word, 29);
  const uint32_t Size = Bits(Word, 23, 22);
  const uint32_t Rd = Bits(Word, 4, 0);
  const auto RS = OpSize::i128Bit;
  Ref A = LoadV(Bits(Word, 9, 5));
  Ref B = LoadV(Bits(Word, 20, 16));

  Ref Result {};
  if (!U) {
    switch (Size) {
    case 0: Result = _VAnd(RS, RS, A, B); break;
    case 1: Result = _VAndn(RS, RS, A, B); break;
    case 2: Result = _VOr(RS, RS, A, B); break;
    default: Result = _VOrn(RS, RS, A, B); break;
    }
  } else {
    switch (Size) {
    case 0: Result = _VXor(RS, RS, A, B); break;
    case 1: Result = _VBSL(RS, LoadV(Rd), A, B); break; // BSL: Rd selects Rn over Rm.
    case 2: Result = _VBSL(RS, B, A, LoadV(Rd)); break; // BIT: Rm selects Rn over Rd.
    default: Result = _VBSL(RS, B, LoadV(Rd), A); break; // BIF: Rm selects Rd over Rn.
    }
  }
  StoreVQ(Rd, Q, Result);
  return true;
}

// ---------------------------------------------------------------------------
// Pairwise and across lanes
// ---------------------------------------------------------------------------

bool IRBuilder::SIMDPairwise(uint32_t Word, PairwiseOp Op) {
  const bool Q = Bit(Word, 30);
  const uint32_t Size = Bits(Word, 23, 22);
  if (Size == 3 && (!Q || Op != PairwiseOp::Add)) {
    return false;
  }
  const auto ES = ElementSizeFor(Size);
  const auto RS = OpSize::i128Bit;
  const uint32_t Rn = Bits(Word, 9, 5);
  const uint32_t Rm = Bits(Word, 20, 16);
  Ref A = LoadV(Rn);

  if (Rn == Rm && Size < 3) {
    // Fast path for UMAXP/UMINP/ADDP/SMAXP/SMINP when operands are identical (NEON-LOWERINGS §3.10):
    // Shift elements right by W bits within 2W containers, combine with A, then pack via VUnZip.
    if (!Q) {
      A = LowHalves(this, A, A);
    }
    const auto WideES = ElementSizeFor(Size + 1);
    const unsigned W = IR::OpSizeAsBits(ES);
    const bool Signed = (Op == PairwiseOp::SMax || Op == PairwiseOp::SMin);
    Ref Shifted = Signed ? _VSShrI(RS, WideES, A, W) : _VUShrI(RS, WideES, A, W);
    Ref Combined {};
    switch (Op) {
    case PairwiseOp::Add:  Combined = _VAdd(RS, ES, A, Shifted); break;
    case PairwiseOp::UMax: Combined = _VUMax(RS, ES, A, Shifted); break;
    case PairwiseOp::UMin: Combined = _VUMin(RS, ES, A, Shifted); break;
    case PairwiseOp::SMax: Combined = _VSMax(RS, ES, A, Shifted); break;
    case PairwiseOp::SMin: Combined = _VSMin(RS, ES, A, Shifted); break;
    }
    Ref Result = _VUnZip(RS, ES, Combined, Combined);
    StoreVQ(Bits(Word, 4, 0), Q, Result);
    return true;
  }

  Ref B = LoadV(Rm);
  // Pairs are (element 2k, element 2k+1) of the concatenation B:A; for a
  // 64-bit vector that concatenation is B.low64:A.low64.
  if (!Q) {
    A = LowHalves(this, A, B);
    B = A;
  }
  Ref Even = _VUnZip(RS, ES, A, B);
  Ref Odd = _VUnZip2(RS, ES, A, B);
  Ref Result {};
  switch (Op) {
  case PairwiseOp::Add: Result = _VAdd(RS, ES, Even, Odd); break;
  case PairwiseOp::UMax: Result = _VUMax(RS, ES, Even, Odd); break;
  case PairwiseOp::UMin: Result = _VUMin(RS, ES, Even, Odd); break;
  case PairwiseOp::SMax: Result = _VSMax(RS, ES, Even, Odd); break;
  case PairwiseOp::SMin: Result = _VSMin(RS, ES, Even, Odd); break;
  }
  StoreVQ(Bits(Word, 4, 0), Q, Result);
  return true;
}

bool IRBuilder::ADDP_vec(uint32_t Word) { return SIMDPairwise(Word, PairwiseOp::Add); }
bool IRBuilder::UMAXP(uint32_t Word) { return SIMDPairwise(Word, PairwiseOp::UMax); }
bool IRBuilder::UMINP(uint32_t Word) { return SIMDPairwise(Word, PairwiseOp::UMin); }
bool IRBuilder::SMAXP(uint32_t Word) { return SIMDPairwise(Word, PairwiseOp::SMax); }
bool IRBuilder::SMINP(uint32_t Word) { return SIMDPairwise(Word, PairwiseOp::SMin); }

bool IRBuilder::ADDV(uint32_t Word) {
  const bool Q = Bit(Word, 30);
  const uint32_t Size = Bits(Word, 23, 22);
  if (Size == 3 || (Size == 2 && !Q)) {
    return false;
  }
  const auto ES = ElementSizeFor(Size);
  const auto RS = OpSize::i128Bit;
  Ref V = LoadV(Bits(Word, 9, 5));
  if (!Q) {
    V = _VMov(OpSize::i64Bit, V);
  }
  Ref Result {};
  // The 32-bit VAddV lowering used to saturate (vsumsws), so this went
  // through an open-coded rotate-add; the backend now folds modularly.
  Result = _VAddV(RS, ES, V);
  StoreVSized(Bits(Word, 4, 0), ES, Result);
  return true;
}

bool IRBuilder::UMAXV(uint32_t Word) { return SIMDAcrossLanesMinMax(Word, true); }
bool IRBuilder::UMINV(uint32_t Word) { return SIMDAcrossLanesMinMax(Word, false); }

bool IRBuilder::SIMDAcrossLanesMinMax(uint32_t Word, bool IsMax) {
  const bool Q = Bit(Word, 30);
  const uint32_t Size = Bits(Word, 23, 22);
  if (Size == 3 || (Size == 2 && !Q)) {
    return false;
  }
  const auto ES = ElementSizeFor(Size);
  Ref V = LoadV(Bits(Word, 9, 5));
  if (!Q) {
    // Both halves hold the low half, which leaves the result unchanged.
    V = LowHalves(this, V, V);
  }
  Ref Result = IsMax ? _VUMaxV(OpSize::i128Bit, ES, V).Node : _VUMinV(OpSize::i128Bit, ES, V).Node;
  StoreVSized(Bits(Word, 4, 0), ES, Result);
  return true;
}

// ---------------------------------------------------------------------------
// Two-register misc
// ---------------------------------------------------------------------------

bool IRBuilder::SIMDCompareZero(uint32_t Word, CompareZeroOp Op, bool Scalar) {
  const bool Q = Scalar || Bit(Word, 30);
  const uint32_t Size = Bits(Word, 23, 22);
  if ((Scalar && Size != 3) || (!Q && Size == 3)) {
    return false;
  }
  const auto ES = ElementSizeFor(Size);
  const auto RS = OpSize::i128Bit;
  Ref V = LoadV(Bits(Word, 9, 5));
  Ref Result {};
  switch (Op) {
  case CompareZeroOp::Eq: Result = _VCMPEQZ(RS, ES, V); break;
  case CompareZeroOp::Gt: Result = _VCMPGTZ(RS, ES, V); break;
  case CompareZeroOp::Lt: Result = _VCMPLTZ(RS, ES, V); break;
  case CompareZeroOp::Ge: Result = _VNot(RS, ES, _VCMPLTZ(RS, ES, V)); break;
  case CompareZeroOp::Le: Result = _VNot(RS, ES, _VCMPGTZ(RS, ES, V)); break;
  }
  StoreVQ(Bits(Word, 4, 0), Q && !Scalar, Result);
  return true;
}

bool IRBuilder::CMEQ_zero_2(uint32_t Word) { return SIMDCompareZero(Word, CompareZeroOp::Eq, false); }
bool IRBuilder::CMGT_zero_2(uint32_t Word) { return SIMDCompareZero(Word, CompareZeroOp::Gt, false); }
bool IRBuilder::CMGE_zero_2(uint32_t Word) { return SIMDCompareZero(Word, CompareZeroOp::Ge, false); }
bool IRBuilder::CMLE_2(uint32_t Word) { return SIMDCompareZero(Word, CompareZeroOp::Le, false); }
bool IRBuilder::CMLT_2(uint32_t Word) { return SIMDCompareZero(Word, CompareZeroOp::Lt, false); }
bool IRBuilder::CMEQ_zero_1(uint32_t Word) { return SIMDCompareZero(Word, CompareZeroOp::Eq, true); }
bool IRBuilder::CMGT_zero_1(uint32_t Word) { return SIMDCompareZero(Word, CompareZeroOp::Gt, true); }
bool IRBuilder::CMGE_zero_1(uint32_t Word) { return SIMDCompareZero(Word, CompareZeroOp::Ge, true); }
bool IRBuilder::CMLE_1(uint32_t Word) { return SIMDCompareZero(Word, CompareZeroOp::Le, true); }
bool IRBuilder::CMLT_1(uint32_t Word) { return SIMDCompareZero(Word, CompareZeroOp::Lt, true); }

bool IRBuilder::CNT(uint32_t Word) {
  if (Bits(Word, 23, 22) != 0) {
    return false;
  }
  StoreVQ(Bits(Word, 4, 0), Bit(Word, 30), _VPopcount(OpSize::i128Bit, OpSize::i8Bit, LoadV(Bits(Word, 9, 5))));
  return true;
}

// RBIT (vector): reverses the bits of every byte. Three swaps on byte lanes:
// adjacent bits, then bit pairs, then nibbles.
bool IRBuilder::RBIT_asimd(uint32_t Word) {
  const auto RS = OpSize::i128Bit;
  const auto ES = OpSize::i8Bit;
  auto Swap = [&](Ref X, uint8_t Shift, uint8_t Mask) -> Ref {
    Ref M = _VectorImm(RS, ES, Mask);
    return _VOr(RS, RS, _VAnd(RS, RS, _VUShrI(RS, ES, X, Shift), M), _VShlI(RS, ES, _VAnd(RS, RS, X, M), Shift));
  };
  Ref V = Swap(LoadV(Bits(Word, 9, 5)), 1, 0x55);
  V = Swap(V, 2, 0x33);
  V = _VOr(RS, RS, _VUShrI(RS, ES, V, 4), _VShlI(RS, ES, V, 4));
  StoreVQ(Bits(Word, 4, 0), Bit(Word, 30), V);
  return true;
}

bool IRBuilder::NOT(uint32_t Word) {
  StoreVQ(Bits(Word, 4, 0), Bit(Word, 30), _VNot(OpSize::i128Bit, OpSize::i8Bit, LoadV(Bits(Word, 9, 5))));
  return true;
}

bool IRBuilder::NEG_2(uint32_t Word) {
  const bool Q = Bit(Word, 30);
  const uint32_t Size = Bits(Word, 23, 22);
  if (!Q && Size == 3) {
    return false;
  }
  StoreVQ(Bits(Word, 4, 0), Q, _VNeg(OpSize::i128Bit, ElementSizeFor(Size), LoadV(Bits(Word, 9, 5))));
  return true;
}

bool IRBuilder::ABS_2(uint32_t Word) {
  const bool Q = Bit(Word, 30);
  const uint32_t Size = Bits(Word, 23, 22);
  if (!Q && Size == 3) {
    return false;
  }
  StoreVQ(Bits(Word, 4, 0), Q, _VAbs(OpSize::i128Bit, ElementSizeFor(Size), LoadV(Bits(Word, 9, 5))));
  return true;
}

bool IRBuilder::REV64_asimd(uint32_t Word) {
  const uint32_t Size = Bits(Word, 23, 22);
  if (Size == 3) {
    return false;
  }
  StoreVQ(Bits(Word, 4, 0), Bit(Word, 30), _VRev64(OpSize::i128Bit, ElementSizeFor(Size), LoadV(Bits(Word, 9, 5))));
  return true;
}

bool IRBuilder::REV32_asimd(uint32_t Word) {
  const uint32_t Size = Bits(Word, 23, 22);
  if (Size > 1) {
    return false;
  }
  StoreVQ(Bits(Word, 4, 0), Bit(Word, 30), _VRev32(OpSize::i128Bit, ElementSizeFor(Size), LoadV(Bits(Word, 9, 5))));
  return true;
}

// ---------------------------------------------------------------------------
// Widening and narrowing
// ---------------------------------------------------------------------------

// Rd = narrow(Wide) into the low half (Q == 0), or into the upper half with
// the low half of Rd kept (the "2" forms, Q == 1).
void IRBuilder::StoreNarrow(uint32_t Rd, bool Upper, Ref Narrow) {
  if (!Upper) {
    StoreVSized(Rd, OpSize::i64Bit, Narrow);
    return;
  }
  StoreV(Rd, InsElement(OpSize::i128Bit, OpSize::i64Bit, 1, 0, LoadV(Rd), Narrow));
}

bool IRBuilder::XTN(uint32_t Word) {
  const uint32_t Size = Bits(Word, 23, 22);
  if (Size == 3) {
    return false;
  }
  Ref Narrow = _VUShrNI(OpSize::i128Bit, ElementSizeFor(Size + 1), LoadV(Bits(Word, 9, 5)), 0);
  StoreNarrow(Bits(Word, 4, 0), Bit(Word, 30), Narrow);
  return true;
}

bool IRBuilder::SIMDThreeDifferent(uint32_t Word, ThreeDifferentOp Op) {
  const bool Q = Bit(Word, 30);
  const uint32_t Size = Bits(Word, 23, 22);
  if (Size == 3) {
    return false;
  }
  const auto ES = ElementSizeFor(Size);
  const auto WideES = ElementSizeFor(Size + 1);
  const auto RS = OpSize::i128Bit;
  const uint32_t Rd = Bits(Word, 4, 0);
  Ref A = LoadV(Bits(Word, 9, 5));
  Ref B = LoadV(Bits(Word, 20, 16));

  auto SExt = [&](Ref V) -> Ref {
    return Q ? _VSXTL2(RS, ES, V).Node : _VSXTL(RS, ES, V).Node;
  };
  auto ZExt = [&](Ref V) -> Ref {
    return Q ? _VUXTL2(RS, ES, V).Node : _VUXTL(RS, ES, V).Node;
  };

  switch (Op) {
  case ThreeDifferentOp::SAddL: StoreV(Rd, _VAdd(RS, WideES, SExt(A), SExt(B))); break;
  case ThreeDifferentOp::UAddL: StoreV(Rd, _VAdd(RS, WideES, ZExt(A), ZExt(B))); break;
  case ThreeDifferentOp::SSubL: StoreV(Rd, _VSub(RS, WideES, SExt(A), SExt(B))); break;
  case ThreeDifferentOp::USubL: StoreV(Rd, _VSub(RS, WideES, ZExt(A), ZExt(B))); break;
  case ThreeDifferentOp::SAddW: StoreV(Rd, _VAdd(RS, WideES, A, SExt(B))); break;
  case ThreeDifferentOp::UAddW: StoreV(Rd, _VAdd(RS, WideES, A, ZExt(B))); break;
  case ThreeDifferentOp::SSubW: StoreV(Rd, _VSub(RS, WideES, A, SExt(B))); break;
  case ThreeDifferentOp::USubW: StoreV(Rd, _VSub(RS, WideES, A, ZExt(B))); break;
  case ThreeDifferentOp::UMull:
  case ThreeDifferentOp::SMull:
  case ThreeDifferentOp::UMlal:
  case ThreeDifferentOp::SMlal:
  case ThreeDifferentOp::UMlsl:
  case ThreeDifferentOp::SMlsl: {
    const bool Signed = Op == ThreeDifferentOp::SMull || Op == ThreeDifferentOp::SMlal || Op == ThreeDifferentOp::SMlsl;
    Ref Product {};
    if (Size == 0) {
      // No 8x8 widening multiply op: widen both, then the modular 16-bit multiply.
      Product = _VMul(RS, WideES, Signed ? SExt(A) : ZExt(A), Signed ? SExt(B) : ZExt(B));
    } else if (Signed) {
      Product = Q ? _VSMull2(RS, ES, A, B).Node : _VSMull(RS, ES, A, B).Node;
    } else {
      Product = Q ? _VUMull2(RS, ES, A, B).Node : _VUMull(RS, ES, A, B).Node;
    }
    if (Op == ThreeDifferentOp::UMull || Op == ThreeDifferentOp::SMull) {
      StoreV(Rd, Product);
    } else if (Op == ThreeDifferentOp::UMlal || Op == ThreeDifferentOp::SMlal) {
      StoreV(Rd, _VAdd(RS, WideES, LoadV(Rd), Product));
    } else {
      StoreV(Rd, _VSub(RS, WideES, LoadV(Rd), Product));
    }
    break;
  }
  case ThreeDifferentOp::AddHN:
    StoreNarrow(Rd, Q, _VUShrNI(RS, WideES, _VAdd(RS, WideES, A, B), 8U << Size));
    break;
  case ThreeDifferentOp::SubHN:
    StoreNarrow(Rd, Q, _VUShrNI(RS, WideES, _VSub(RS, WideES, A, B), 8U << Size));
    break;
  }
  return true;
}

bool IRBuilder::SADDL(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::SAddL); }
bool IRBuilder::UADDL(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::UAddL); }
bool IRBuilder::SSUBL(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::SSubL); }
bool IRBuilder::USUBL(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::USubL); }
bool IRBuilder::SADDW(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::SAddW); }
bool IRBuilder::UADDW(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::UAddW); }
bool IRBuilder::ADDHN(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::AddHN); }
bool IRBuilder::SUBHN(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::SubHN); }
bool IRBuilder::SSUBW(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::SSubW); }
bool IRBuilder::USUBW(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::USubW); }
bool IRBuilder::UMULL_vec(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::UMull); }
bool IRBuilder::SMULL_vec(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::SMull); }
bool IRBuilder::UMLAL_vec(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::UMlal); }
bool IRBuilder::SMLAL_vec(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::SMlal); }
bool IRBuilder::UMLSL_vec(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::UMlsl); }
bool IRBuilder::SMLSL_vec(uint32_t Word) { return SIMDThreeDifferent(Word, ThreeDifferentOp::SMlsl); }

// ---------------------------------------------------------------------------
// Shift by immediate
// ---------------------------------------------------------------------------

bool IRBuilder::SIMDShiftImm(uint32_t Word, ShiftImmOp Op, bool Scalar) {
  const bool Q = Scalar || Bit(Word, 30);
  const uint32_t Immh = Bits(Word, 22, 19);
  const uint32_t ImmhImmb = Bits(Word, 22, 16);
  const uint32_t Rd = Bits(Word, 4, 0);
  if (Immh == 0) {
    return false;
  }
  const uint32_t SizeLog2 = 31 - std::countl_zero(Immh);
  const uint32_t ElementBits = 8U << SizeLog2;
  const auto RS = OpSize::i128Bit;
  Ref V = LoadV(Bits(Word, 9, 5));

  switch (Op) {
  case ShiftImmOp::SShr:
  case ShiftImmOp::UShr:
  case ShiftImmOp::Shl: {
    if ((Scalar && SizeLog2 != 3) || (!Q && SizeLog2 == 3)) {
      return false;
    }
    const auto ES = ElementSizeFor(SizeLog2);
    Ref Result {};
    if (Op == ShiftImmOp::Shl) {
      Result = _VShlI(RS, ES, V, ImmhImmb - ElementBits);
    } else {
      const uint32_t Shift = 2 * ElementBits - ImmhImmb;
      Result = Op == ShiftImmOp::SShr ? _VSShrI(RS, ES, V, Shift).Node : _VUShrI(RS, ES, V, Shift).Node;
    }
    StoreVQ(Rd, Q && !Scalar, Result);
    return true;
  }
  case ShiftImmOp::Shrn: {
    // Element size here is the narrow size; the source is twice as wide.
    if (SizeLog2 == 3) {
      return false;
    }
    const uint32_t Shift = 2 * ElementBits - ImmhImmb;
    StoreNarrow(Rd, Q, _VUShrNI(RS, ElementSizeFor(SizeLog2 + 1), V, Shift));
    return true;
  }
  case ShiftImmOp::SShll:
  case ShiftImmOp::UShll: {
    if (SizeLog2 == 3) {
      return false;
    }
    const auto ES = ElementSizeFor(SizeLog2);
    const uint32_t Shift = ImmhImmb - ElementBits;
    Ref Wide {};
    if (Op == ShiftImmOp::SShll) {
      Wide = Q ? _VSXTL2(RS, ES, V).Node : _VSXTL(RS, ES, V).Node;
    } else {
      Wide = Q ? _VUXTL2(RS, ES, V).Node : _VUXTL(RS, ES, V).Node;
    }
    if (Shift) {
      Wide = _VShlI(RS, ElementSizeFor(SizeLog2 + 1), Wide, Shift);
    }
    StoreV(Rd, Wide);
    return true;
  }
  }
  return false;
}

bool IRBuilder::SSHR_2(uint32_t Word) { return SIMDShiftImm(Word, ShiftImmOp::SShr, false); }
bool IRBuilder::USHR_2(uint32_t Word) { return SIMDShiftImm(Word, ShiftImmOp::UShr, false); }
bool IRBuilder::SHL_2(uint32_t Word) { return SIMDShiftImm(Word, ShiftImmOp::Shl, false); }
bool IRBuilder::SSHR_1(uint32_t Word) { return SIMDShiftImm(Word, ShiftImmOp::SShr, true); }
bool IRBuilder::USHR_1(uint32_t Word) { return SIMDShiftImm(Word, ShiftImmOp::UShr, true); }
bool IRBuilder::SHL_1(uint32_t Word) { return SIMDShiftImm(Word, ShiftImmOp::Shl, true); }
bool IRBuilder::SHRN(uint32_t Word) { return SIMDShiftImm(Word, ShiftImmOp::Shrn, false); }
bool IRBuilder::SSHLL(uint32_t Word) { return SIMDShiftImm(Word, ShiftImmOp::SShll, false); }
bool IRBuilder::USHLL(uint32_t Word) { return SIMDShiftImm(Word, ShiftImmOp::UShll, false); }

// ---------------------------------------------------------------------------
// Extract and permute
// ---------------------------------------------------------------------------

bool IRBuilder::EXT(uint32_t Word) {
  const bool Q = Bit(Word, 30);
  const uint32_t Index = Bits(Word, 14, 11);
  if (!Q && Index > 7) {
    return false;
  }
  Ref Lo = LoadV(Bits(Word, 9, 5));
  Ref Hi = LoadV(Bits(Word, 20, 16));
  // VExtr's VectorUpper supplies the low result bytes: result = (Hi:Lo) >> 8*Index.
  Ref Result = Extr(Q ? OpSize::i128Bit : OpSize::i64Bit, OpSize::i8Bit, Hi, Lo, Index);
  StoreVQ(Bits(Word, 4, 0), Q, Result);
  return true;
}

bool IRBuilder::SIMDPermute(uint32_t Word, PermuteOp Op) {
  const bool Q = Bit(Word, 30);
  const uint32_t Size = Bits(Word, 23, 22);
  if (!Q && Size == 3) {
    return false;
  }
  const auto ES = ElementSizeFor(Size);
  const auto RS = OpSize::i128Bit;
  Ref A = LoadV(Bits(Word, 9, 5));
  Ref B = LoadV(Bits(Word, 20, 16));

  if (Q) {
    Ref Result {};
    switch (Op) {
    case PermuteOp::Uzp1: Result = _VUnZip(RS, ES, A, B); break;
    case PermuteOp::Uzp2: Result = _VUnZip2(RS, ES, A, B); break;
    case PermuteOp::Zip1: Result = Zip(RS, ES, A, B); break;
    case PermuteOp::Zip2: Result = Zip2(RS, ES, A, B); break;
    case PermuteOp::Trn1: Result = _VTrn(RS, ES, A, B); break;
    case PermuteOp::Trn2: Result = _VTrn2(RS, ES, A, B); break;
    }
    StoreV(Bits(Word, 4, 0), Result);
    return true;
  }

  // 64-bit vectors. Unzips work on C = B.low64:A.low64 as one 128-bit
  // operand, whose even/odd elements in order are exactly the result. Zips
  // and transpositions of the low halves are the 128-bit forms applied to
  // X = A.low64:A.low64 and Y = B.low64:B.low64, whose results carry the
  // first 64 result bits in the low half and the next 64 in the upper half.
  Ref Result {};
  switch (Op) {
  case PermuteOp::Uzp1:
  case PermuteOp::Uzp2: {
    Ref C = LowHalves(this, A, B);
    Result = Op == PermuteOp::Uzp1 ? _VUnZip(RS, ES, C, C).Node : _VUnZip2(RS, ES, C, C);
    break;
  }
  case PermuteOp::Zip1:
  case PermuteOp::Zip2: {
    Ref X = LowHalves(this, A, A);
    Ref Y = LowHalves(this, B, B);
    Result = Zip2(RS, ES, X, Y);
    if (Op == PermuteOp::Zip2) {
      Result = DupElement(RS, OpSize::i64Bit, Result, 1);
    }
    break;
  }
  case PermuteOp::Trn1:
  case PermuteOp::Trn2: {
    Result = Op == PermuteOp::Trn1 ? _VTrn(RS, ES, A, B).Node : _VTrn2(RS, ES, A, B).Node;
    break;
  }
  }
  StoreVSized(Bits(Word, 4, 0), OpSize::i64Bit, Result);
  return true;
}

bool IRBuilder::UZP1(uint32_t Word) { return SIMDPermute(Word, PermuteOp::Uzp1); }
bool IRBuilder::UZP2(uint32_t Word) { return SIMDPermute(Word, PermuteOp::Uzp2); }
bool IRBuilder::ZIP1(uint32_t Word) { return SIMDPermute(Word, PermuteOp::Zip1); }
bool IRBuilder::ZIP2(uint32_t Word) { return SIMDPermute(Word, PermuteOp::Zip2); }
bool IRBuilder::TRN1(uint32_t Word) { return SIMDPermute(Word, PermuteOp::Trn1); }
bool IRBuilder::TRN2(uint32_t Word) { return SIMDPermute(Word, PermuteOp::Trn2); }

// ---------------------------------------------------------------------------
// Shifts by register, shift-and-insert, shift-and-accumulate
// ---------------------------------------------------------------------------

bool IRBuilder::SIMDShiftRegister(uint32_t Word, bool Signed, bool Scalar) {
  // SSHL/USHL: the count is the signed low byte of each lane of Rm; a
  // non-negative count shifts left (0 when >= W), a negative one shifts right
  // by its magnitude (0 when >= W unsigned, sign fill signed).
  const bool Q = Scalar || Bit(Word, 30);
  const uint32_t Size = Bits(Word, 23, 22);
  if ((Scalar && Size != 3) || (!Q && Size == 3)) {
    return false;
  }
  const auto ES = ElementSizeFor(Size);
  const auto RS = OpSize::i128Bit;
  const uint8_t Extend = (8U << Size) - 8;
  Ref V = LoadV(Bits(Word, 9, 5));
  Ref Count = LoadV(Bits(Word, 20, 16));
  if (Extend) {
    Count = _VSShrI(RS, ES, _VShlI(RS, ES, Count, Extend), Extend);
  }
  Ref Left = _VUShl(RS, ES, V, Count, true);
  Ref Negated = _VNeg(RS, ES, Count);
  Ref Result {};
  if (Signed) {
    Result = _VBSL(RS, _VCMPLTZ(RS, ES, Count), _VSShr(RS, ES, V, Negated, true), Left);
  } else {
    Result = _VOr(RS, RS, Left, _VUShr(RS, ES, V, Negated, true));
  }
  StoreVQ(Bits(Word, 4, 0), Q && !Scalar, Result);
  return true;
}

bool IRBuilder::USHL_2(uint32_t Word) { return SIMDShiftRegister(Word, false, false); }
bool IRBuilder::SSHL_2(uint32_t Word) { return SIMDShiftRegister(Word, true, false); }
bool IRBuilder::USHL_1(uint32_t Word) { return SIMDShiftRegister(Word, false, true); }
bool IRBuilder::SSHL_1(uint32_t Word) { return SIMDShiftRegister(Word, true, true); }

bool IRBuilder::SIMDShiftInsertAccumulate(uint32_t Word, ShiftInsertOp Op, bool Scalar) {
  const bool Q = Bit(Word, 30);
  const uint32_t Immh = Bits(Word, 22, 19);
  const uint32_t ImmhImmb = Bits(Word, 22, 16);
  if (Immh == 0) {
    return false;
  }
  const uint32_t SizeLog2 = 31 - std::countl_zero(Immh);
  // The scalar forms exist only for D (immh 1xxx).
  if ((!Q && SizeLog2 == 3) || (Scalar && SizeLog2 != 3)) {
    return false;
  }
  const uint32_t ElementBits = 8U << SizeLog2;
  const auto ES = ElementSizeFor(SizeLog2);
  const auto RS = OpSize::i128Bit;
  const uint32_t Rd = Bits(Word, 4, 0);
  Ref V = LoadV(Bits(Word, 9, 5));
  Ref D = LoadV(Rd);
  Ref Ones = VectorConstant64(~0ULL);
  const uint32_t RightShift = 2 * ElementBits - ImmhImmb; // 1..W
  const uint32_t LeftShift = ImmhImmb - ElementBits;       // 0..W-1

  Ref Result {};
  switch (Op) {
  case ShiftInsertOp::Sri:
    // Keep Rd's top RightShift bits, take the rest from Rn >> RightShift.
    // VUShrI gives 0 for a shift of W, which keeps all of Rd.
    Result = _VOr(RS, RS, _VAndn(RS, RS, D, _VUShrI(RS, ES, Ones, RightShift)), _VUShrI(RS, ES, V, RightShift));
    break;
  case ShiftInsertOp::Sli:
    Result = _VOr(RS, RS, _VAndn(RS, RS, D, _VShlI(RS, ES, Ones, LeftShift)), _VShlI(RS, ES, V, LeftShift));
    break;
  case ShiftInsertOp::Usra: Result = _VAdd(RS, ES, D, _VUShrI(RS, ES, V, RightShift)); break;
  case ShiftInsertOp::Ssra: Result = _VAdd(RS, ES, D, _VSShrI(RS, ES, V, RightShift)); break;
  }
  StoreVQ(Rd, Q && !Scalar, Result);
  return true;
}

bool IRBuilder::SRI_2(uint32_t Word) { return SIMDShiftInsertAccumulate(Word, ShiftInsertOp::Sri, false); }
bool IRBuilder::SRI_1(uint32_t Word) { return SIMDShiftInsertAccumulate(Word, ShiftInsertOp::Sri, true); }
bool IRBuilder::SLI_2(uint32_t Word) { return SIMDShiftInsertAccumulate(Word, ShiftInsertOp::Sli, false); }
bool IRBuilder::SLI_1(uint32_t Word) { return SIMDShiftInsertAccumulate(Word, ShiftInsertOp::Sli, true); }
bool IRBuilder::USRA_2(uint32_t Word) { return SIMDShiftInsertAccumulate(Word, ShiftInsertOp::Usra, false); }
bool IRBuilder::USRA_1(uint32_t Word) { return SIMDShiftInsertAccumulate(Word, ShiftInsertOp::Usra, true); }
bool IRBuilder::SSRA_2(uint32_t Word) { return SIMDShiftInsertAccumulate(Word, ShiftInsertOp::Ssra, false); }
bool IRBuilder::SSRA_1(uint32_t Word) { return SIMDShiftInsertAccumulate(Word, ShiftInsertOp::Ssra, true); }

// ---------------------------------------------------------------------------
// Pairwise long adds, multiplies, misc
// ---------------------------------------------------------------------------

bool IRBuilder::SIMDAddLongPairwise(uint32_t Word, bool Signed, bool Accumulate) {
  const bool Q = Bit(Word, 30);
  const uint32_t Size = Bits(Word, 23, 22);
  if (Size == 3) {
    return false;
  }
  const auto ES = ElementSizeFor(Size);
  const auto WideES = ElementSizeFor(Size + 1);
  const auto RS = OpSize::i128Bit;
  const uint32_t Rd = Bits(Word, 4, 0);
  Ref V = LoadV(Bits(Word, 9, 5));
  // Even and odd lanes of the whole register in the low half; a 64-bit vector
  // only reads the first half of each.
  Ref Even = _VUnZip(RS, ES, V, V);
  Ref Odd = _VUnZip2(RS, ES, V, V);
  Ref Sum = Signed ? _VAdd(RS, WideES, _VSXTL(RS, ES, Even), _VSXTL(RS, ES, Odd)).Node :
                     _VAdd(RS, WideES, _VUXTL(RS, ES, Even), _VUXTL(RS, ES, Odd)).Node;
  if (Accumulate) {
    Sum = _VAdd(RS, WideES, LoadV(Rd), Sum);
  }
  StoreVQ(Rd, Q, Sum);
  return true;
}

bool IRBuilder::UADDLP(uint32_t Word) { return SIMDAddLongPairwise(Word, false, false); }
bool IRBuilder::SADDLP(uint32_t Word) { return SIMDAddLongPairwise(Word, true, false); }
bool IRBuilder::UADALP(uint32_t Word) { return SIMDAddLongPairwise(Word, false, true); }
bool IRBuilder::SADALP(uint32_t Word) { return SIMDAddLongPairwise(Word, true, true); }

bool IRBuilder::SIMDMultiply(uint32_t Word, int Accumulate) {
  // MUL (Accumulate 0), MLA (+1), MLS (-1).
  const bool Q = Bit(Word, 30);
  const uint32_t Size = Bits(Word, 23, 22);
  if (Size == 3) {
    return false;
  }
  const auto ES = ElementSizeFor(Size);
  const auto RS = OpSize::i128Bit;
  const uint32_t Rd = Bits(Word, 4, 0);
  Ref Product = _VMul(RS, ES, LoadV(Bits(Word, 9, 5)), LoadV(Bits(Word, 20, 16)));
  if (Accumulate > 0) {
    Product = _VAdd(RS, ES, LoadV(Rd), Product);
  } else if (Accumulate < 0) {
    Product = _VSub(RS, ES, LoadV(Rd), Product);
  }
  StoreVQ(Rd, Q, Product);
  return true;
}

bool IRBuilder::PMUL(uint32_t Word) {
  // Polynomial multiply of bytes: the low byte of each carry-less 8x8
  // product. VPMullB gives the whole 16-bit products of one half.
  if (Bits(Word, 23, 22) != 0) {
    return false;
  }
  const bool Q = Bit(Word, 30);
  const auto RS = OpSize::i128Bit;
  Ref A = LoadV(Bits(Word, 9, 5));
  Ref B = LoadV(Bits(Word, 20, 16));
  Ref Low = _VPMullB(RS, A, B, false);
  Ref High = Q ? _VPMullB(RS, A, B, true).Node : Low;
  StoreVQ(Bits(Word, 4, 0), Q, _VUnZip(RS, OpSize::i8Bit, Low, High));
  return true;
}

bool IRBuilder::MUL_vec(uint32_t Word) { return SIMDMultiply(Word, 0); }
bool IRBuilder::MLA_vec(uint32_t Word) { return SIMDMultiply(Word, 1); }
bool IRBuilder::MLS_vec(uint32_t Word) { return SIMDMultiply(Word, -1); }

bool IRBuilder::MUL_elt(uint32_t Word) {
  // MUL by element: Rm lane `index` multiplies every lane of Rn.
  const bool Q = Bit(Word, 30);
  const uint32_t Size = Bits(Word, 23, 22);
  const uint32_t H = Bit(Word, 11), L = Bit(Word, 21), M = Bit(Word, 20);
  uint32_t Index {}, Rm {};
  if (Size == 1) {
    Index = (H << 2) | (L << 1) | M;
    Rm = Bits(Word, 19, 16);
  } else if (Size == 2) {
    Index = (H << 1) | L;
    Rm = (M << 4) | Bits(Word, 19, 16);
  } else {
    return false;
  }
  const auto ES = ElementSizeFor(Size);
  const auto RS = OpSize::i128Bit;
  Ref Element = DupElement(RS, ES, LoadV(Rm), Index);
  StoreVQ(Bits(Word, 4, 0), Q, _VMul(RS, ES, LoadV(Bits(Word, 9, 5)), Element));
  return true;
}

bool IRBuilder::REV16_asimd(uint32_t Word) {
  if (Bits(Word, 23, 22) != 0) {
    return false;
  }
  StoreVQ(Bits(Word, 4, 0), Bit(Word, 30), _VRev16(OpSize::i128Bit, LoadV(Bits(Word, 9, 5))));
  return true;
}

bool IRBuilder::NEG_1(uint32_t Word) {
  if (Bits(Word, 23, 22) != 3) {
    return false;
  }
  StoreVSized(Bits(Word, 4, 0), OpSize::i64Bit, _VNeg(OpSize::i128Bit, OpSize::i64Bit, LoadV(Bits(Word, 9, 5))));
  return true;
}

bool IRBuilder::ABS_1(uint32_t Word) {
  if (Bits(Word, 23, 22) != 3) {
    return false;
  }
  StoreVSized(Bits(Word, 4, 0), OpSize::i64Bit, _VAbs(OpSize::i128Bit, OpSize::i64Bit, LoadV(Bits(Word, 9, 5))));
  return true;
}

bool IRBuilder::ADDP_pair(uint32_t Word) {
  // ADDP Dd, Vn.2D: the sum of both lanes.
  if (Bits(Word, 23, 22) != 3) {
    return false;
  }
  StoreVSized(Bits(Word, 4, 0), OpSize::i64Bit, _VAddV(OpSize::i128Bit, OpSize::i64Bit, LoadV(Bits(Word, 9, 5))));
  return true;
}

// ---------------------------------------------------------------------------
// Table lookup
// ---------------------------------------------------------------------------

bool IRBuilder::TableLookup(uint32_t Word, bool IsTBX) {
  // TBL/TBX with 1-4 tables Vn..Vn+len. Indices 0..16n-1 select table bytes;
  // TBL gives zero for larger indices, TBX keeps Rd's byte. VTBL1/VTBL2 give
  // zero for indices past their 16/32 bytes.
  const bool Q = Bit(Word, 30);
  const uint32_t Rm = Bits(Word, 20, 16);
  const uint32_t Tables = Bits(Word, 14, 13) + 1;
  const uint32_t Rn = Bits(Word, 9, 5);
  const uint32_t Rd = Bits(Word, 4, 0);
  const auto RS = OpSize::i128Bit;

  Ref Indices = LoadV(Rm);
  std::array<Ref, 4> Table {};
  for (uint32_t i = 0; i < Tables; ++i) {
    Table[i] = LoadV((Rn + i) % 32);
  }

  if (IsTBX && Tables == 1) {
    StoreVQ(Rd, Q, _VTBX1(RS, LoadV(Rd), Table[0], Indices));
    return true;
  }

  Ref Result {};
  switch (Tables) {
  case 1: Result = _VTBL1(RS, Table[0], Indices); break;
  case 2: Result = _VTBL2(RS, Table[0], Table[1], Indices); break;
  default: {
    // Indices 32..63 index the second pair after subtracting 32; smaller
    // indices wrap to 224..255 and select nothing there.
    Ref High = _VSub(RS, OpSize::i8Bit, Indices, VectorConstant64(0x2020202020202020ULL));
    Ref Upper = Tables == 3 ? _VTBL1(RS, Table[2], High).Node : _VTBL2(RS, Table[2], Table[3], High).Node;
    Result = _VOr(RS, RS, _VTBL2(RS, Table[0], Table[1], Indices), Upper);
    break;
  }
  }

  if (IsTBX) {
    // In range: min(index, 16n - 1) == index.
    const uint64_t Last = (16ULL * Tables - 1) * 0x0101010101010101ULL;
    Ref InRange = _VCMPEQ(RS, OpSize::i8Bit, _VUMin(RS, OpSize::i8Bit, Indices, VectorConstant64(Last)), Indices);
    Result = _VBSL(RS, InRange, Result, LoadV(Rd));
  }
  StoreVQ(Rd, Q, Result);
  return true;
}

bool IRBuilder::TBL(uint32_t Word) {
  return TableLookup(Word, false);
}
bool IRBuilder::TBX(uint32_t Word) {
  return TableLookup(Word, true);
}

size_t IRBuilder::TryFuseVectorScan(const Decoder::DecodedBlocks& Block, size_t Index) {
  static const bool Disabled = (getenv("POWERARM_VCMPFUSION") && strcmp(getenv("POWERARM_VCMPFUSION"), "0") == 0) ||
                               (getenv("FEX_VCMPFUSION") && strcmp(getenv("FEX_VCMPFUSION"), "0") == 0) ||
                               getenv("POWERARM_NO_VCMP_FUSION") != nullptr ||
                               getenv("FEX_NO_VCMP_FUSION") != nullptr;
  if (Disabled || !CTX->HostFeatures.SupportsVCmpFlagBranch) {
    return 0;
  }

  // Idiom is 4 instructions ending at the end of the block (CBZ/CBNZ must terminate the block)
  if (Index + 4 != Block.NumInstructions) {
    return 0;
  }

  const auto& Inst0 = Block.DecodedInstructions[Index];
  const auto& Inst1 = Block.DecodedInstructions[Index + 1];
  const auto& Inst2 = Block.DecodedInstructions[Index + 2];
  const auto& Inst3 = Block.DecodedInstructions[Index + 3];

  if (!Inst0.Matcher || !Inst1.Matcher || !Inst2.Matcher || !Inst3.Matcher) {
    return 0;
  }

  // Instruction 0: CMEQ (register or zero), 128-bit vector form (Q=1)
  const bool IsCMEQReg = (strcmp(Inst0.Matcher->Name, "CMEQ_reg_2") == 0);
  const bool IsCMEQZero = (strcmp(Inst0.Matcher->Name, "CMEQ_zero_2") == 0);
  if (!IsCMEQReg && !IsCMEQZero) {
    return 0;
  }

  const bool Q0 = Bit(Inst0.Word, 30);
  if (!Q0) {
    return 0;
  }
  const uint32_t Size0 = Bits(Inst0.Word, 23, 22);
  if (Size0 > 3) {
    return 0;
  }
  const uint32_t Vd0 = Bits(Inst0.Word, 4, 0);
  const uint32_t Vn0 = Bits(Inst0.Word, 9, 5);
  const uint32_t Vm0 = IsCMEQReg ? Bits(Inst0.Word, 20, 16) : 0;

  // Instruction 1: UMAXP or ADDP (vector), Q=1, matching element size, operands are identical and equal to Vd0
  const bool IsUMAXP = (strcmp(Inst1.Matcher->Name, "UMAXP") == 0);
  const bool IsADDP = (strcmp(Inst1.Matcher->Name, "ADDP_vec") == 0);
  if (!IsUMAXP && !IsADDP) {
    return 0;
  }

  const bool Q1 = Bit(Inst1.Word, 30);
  if (!Q1) {
    return 0;
  }
  const uint32_t Size1 = Bits(Inst1.Word, 23, 22);
  if (Size1 != Size0) {
    return 0;
  }
  // UMAXP has no .2D form -- SIMDPairwise refuses Size == 3 for everything
  // but ADDP, because the encoding is unallocated. Fusing it would turn an
  // undefined instruction into a taken branch, so this shape is refused and
  // keeps the old lowering, which raises what it should.
  if (IsUMAXP && Size0 == 3) {
    return 0;
  }
  const uint32_t Vn1 = Bits(Inst1.Word, 9, 5);
  const uint32_t Rm1 = Bits(Inst1.Word, 20, 16);
  if (Vn1 != Rm1 || Vn1 != Vd0) {
    return 0;
  }
  const uint32_t Vd1 = Bits(Inst1.Word, 4, 0);

  // Instruction 2: FMOV general, Sf=1 (64-bit GPR), Type=01 (64-bit vector lane), ToFP=0, Rn == Vd1
  if (strcmp(Inst2.Matcher->Name, "FMOV_float_gen") != 0) {
    return 0;
  }
  const bool Sf2 = Bit(Inst2.Word, 31);
  const uint32_t Type2 = Bits(Inst2.Word, 23, 22);
  const bool RMode2 = Bit(Inst2.Word, 19);
  const bool ToFP2 = Bit(Inst2.Word, 16);
  const uint32_t Rn2 = Bits(Inst2.Word, 9, 5);
  const uint32_t Rd2 = Bits(Inst2.Word, 4, 0);
  if (!Sf2 || Type2 != 0b01 || RMode2 || ToFP2 || Rn2 != Vd1 || Rd2 >= 31) {
    return 0;
  }

  // Instruction 3: CBZ or CBNZ, Sf=1 (64-bit), Rt == Rd2
  const bool IsCBZ = (strcmp(Inst3.Matcher->Name, "CBZ") == 0);
  const bool IsCBNZ = (strcmp(Inst3.Matcher->Name, "CBNZ") == 0);
  if (!IsCBZ && !IsCBNZ) {
    return 0;
  }
  const bool Sf3 = Bit(Inst3.Word, 31);
  const uint32_t Rt3 = Bits(Inst3.Word, 4, 0);
  if (!Sf3 || Rt3 != Rd2) {
    return 0;
  }

  const uint64_t TargetPC = Inst3.PC + SignExtend(Bits(Inst3.Word, 23, 5), 19) * 4;
  const uint64_t NextPC = Inst3.PC + INSTRUCTION_SIZE;
  if (TargetPC == NextPC || TargetPC == Inst3.PC) {
    return 0;
  }

  // Match: at least one lane matched
  // NoMatch: no lane matched
  // In CBNZ: taken is Match (TargetPC), fallthrough is NoMatch (NextPC)
  // In CBZ:  taken is NoMatch (TargetPC), fallthrough is Match (NextPC)
  const uint64_t MatchTarget = IsCBNZ ? TargetPC : NextPC;
  const uint64_t NoMatchTarget = IsCBNZ ? NextPC : TargetPC;
  const auto ES = ElementSizeFor(Size0);

  // 1. Emit RIP-table markers for the fused instructions (Inst0 was already emitted by Core.cpp)
  _GuestOpcode(Inst1.PC - Entry);
  _GuestOpcode(Inst2.PC - Entry);
  _GuestOpcode(Inst3.PC - Entry);

  // 2. Pre-load operands for CondJump
  Ref V1 = LoadV(Vn0);
  Ref V2 = IsCMEQZero ? VectorConstant64(0) : LoadV(Vm0);

  // 3. Emit CondJump at end of OriginalBlock BEFORE switching blocks,
  // so the instruction cursor is at the end of the block rather than reset to the start.
  CondClass Cond = IsCBNZ ? CondClass::NEQ : CondClass::EQ;
  auto Jump = _CondJump(V1, V2, InvalidNode, InvalidNode, Cond, OpSize::iInvalid, false, ES);

  // 4. Create MatchBlock out-of-line at end of compile unit to keep the loop straight-line
  auto MatchBlock = CreateNewCodeBlockAtEnd();

  // 5. Populate MatchBlock (recomputes CMEQ + reduction + FMOV, then exits to MatchTarget)
  SetCurrentCodeBlock(MatchBlock);
  CurrentPC = Inst0.PC;
  TranslateInstruction(Inst0);
  CurrentPC = Inst1.PC;
  TranslateInstruction(Inst1);
  CurrentPC = Inst2.PC;
  TranslateInstruction(Inst2);
  CurrentPC = Inst3.PC;
  ExitToPC(MatchTarget);

  // 6. NoMatch edge (the hot loop path / fallthrough).
  //
  // The branch direction forces all three of the idiom's destinations here:
  // no lane compared equal, so the CMEQ mask is all-zero in EVERY lane, the
  // pairwise reduction of an all-zero mask by itself is all-zero whichever of
  // UMAXP and ADDP did it, and the FMOV copies a zero doubleword out of it.
  // Knowing those values is not writing them. Vd0, Vd1 and Rd2 are real guest
  // registers: a guest that reads the mask, the reduction or the GPR after the
  // branch, or a signal delivered on this edge, sees whatever they held before
  // the idiom ran unless this block writes them (HANDOVER.md's rule that guest
  // state is exact at every instruction boundary where a fault can be taken
  // and resumed). It was latent only because glibc's strlen and memchr
  // overwrite the mask on the next iteration.
  //
  // So this edge gets a block of its own and may NOT reuse an existing
  // JumpTargets entry the way it used to: the back edge of a scan loop targets
  // the top of the loop, which is already a block of this compile unit, and
  // jumping straight there left all three stale on exactly the path the fusion
  // exists for.
  //
  // Constants rather than a re-translation of the three instructions, which is
  // what keeps the design intent of 11c5be45c -- this edge stays on the vector
  // unit with no reduction and no vector-to-GPR crossing: two copies of the
  // pinned zero vector and an `li`. Written in the guest's own order, because
  // the mask and the reduction may be the same register and then the later
  // write is the one that survives.
  Ref NoMatchBlock = CreateNewCodeBlockAtEnd();
  SetCurrentCodeBlock(NoMatchBlock);
  Ref Zero = VectorConstant64(0);
  StoreVQ(Vd0, Q0, Zero);
  StoreVQ(Vd1, Q1, Zero);
  StoreReg(Rd2, Sf2, Constant(0));
  CurrentPC = Inst3.PC;
  ExitToPC(NoMatchTarget);

  // 7. Wire targets on CondJump
  SetTrueJumpTarget(Jump, IsCBNZ ? MatchBlock : NoMatchBlock);
  SetFalseJumpTarget(Jump, IsCBNZ ? NoMatchBlock : MatchBlock);

  BlockSetPC = true;
  return 4;
}

// ---------------------------------------------------------------------------
// "Any lane matched": the compare's record form and CR6
// ---------------------------------------------------------------------------
//
// The compiler idiom for "does any lane of this compare match" is
//
//     cm<cc> v1.16b, v0.16b, v2.16b    ; or against #0
//     umaxv  b1, v1.16b                ; uminv for "do ALL lanes match",
//                                      ; addv for "any" by the lane sum
//     fmov   w0, s1
//     cbnz   w0, L                      ; or cbz
//
// and it is the exit test of every SIMD scan that is not the glibc strlen
// family TryFuseVectorScan above already fuses: memchr, pixel scans, JSON and
// string scanners, array searches. The reduction and the FMOV exist only to
// get a scalar answer out of a NEON compare, which sets no flags. Every VMX
// compare's record form sets CR6 from the whole result, so on this host the
// answer is the compare plus the guest's own branch -- see
// docs/powerarm/research/power-isa/POWER-STRENGTHS.md 2.1 and
// DEF_OP(VLaneTestCR).
//
// The hazard is that v1 and w0 are REAL GUEST REGISTERS, not just branch
// inputs: a lane mask is a value the guest may read after the branch. This
// fusion never guesses at their liveness. Each of the two edges writes all
// three destinations (the mask, the reduction, the GPR) exactly:
//
//   * On one edge their values are forced by the branch direction itself. "No
//     lane matched" means the mask is all zeros, so the reduction and the GPR
//     are zero -- the max of no ones is zero, and so is their sum; "every
//     lane matched" means the mask is all ones, so the reduction is a lane of
//     ones and the GPR is that, zero-extended. Lane masks are
//     all-ones-or-all-zeros per lane, which is what makes the all-lanes case
//     knowable too. That edge writes constants.
//   * On the other edge nothing is known about the mask -- "not every lane
//     matched" says nothing about which ones did, and "some lane matched"
//     says nothing about how many -- so the three instructions are
//     re-translated out of line and the edge pays the old sequence.
//
// The three reductions, over lanes that are each 0 or all-ones:
//
//   * UMAXV: the unsigned max is all-ones iff ANY lane matched. "any".
//   * UMINV: the unsigned min is all-ones iff EVERY lane matched. "all".
//   * ADDV: the lane sum, which is zero iff NO lane matched. "any". This is
//     the form the browser is actually built out of -- 2,427 sites in
//     Chrome's own text against 113 umaxv and 31 uminv.
//
// The ADDV argument in full, because it is the one that is not obvious. A
// compare's lane is exactly 0 or 2^esize - 1, and the architecture takes
// ADDV's sum modulo the element width (ARM ARM: `bits(esize) sum`; ADDV()
// above stores the result at ES, so everything above the element is cleared).
// With k of the lanes matching,
//
//     k * (2^esize - 1)  ==  -k   (mod 2^esize)
//
// so the sum is zero iff k == 0 (mod 2^esize). k is bounded by the lane
// count, so "sum is zero" is "no lane matched" exactly when the lane count is
// strictly below 2^esize. Every arrangement ADDV allocates clears that by a
// wide margin -- 16B is 16 lanes against a modulus of 256, and 8B, 4H, 8H and
// 4S only improve the ratio -- but the matcher CHECKS it rather than assuming
// it, so a shape whose lanes could sum back onto zero is refused instead of
// branching the wrong way.
//
// ADDV therefore carries "any" and never "all": the sum pins the mask down
// only when it is zero, so an ADDV idiom's forced edge is always the no-match
// one, where all three destinations are zero.
//
// What is refused, and why:
//
//   * Anything between the four instructions, and anything after the branch
//     in the same block: recognition is strictly the last four of a decoded
//     block. POWERARM_MAXINST=1 therefore switches the fusion off entirely
//     rather than letting one straddle a unit boundary.
//   * The `shrn`-based narrowing forms, and UADDLV/SADDLV. The widening
//     pair is sound on the same modular argument -- a widened sum of 16 lanes
//     cannot reach 2^16 at all -- but it writes an element TWICE the
//     compare's, so neither the forced edge's reduction write nor the FMOV's
//     width reasoning is this shape's bookkeeping. Refused as out of scope,
//     not as unsafe, and refused by exact matcher name rather than by the
//     element-size check, which compares the SOURCE size field and would let
//     them through.
//   * SMAXV/SMINV, which are sound over a lane mask with the roles swapped --
//     the signed max of 0 and -1 is 0, so SMAXV is the "all" predicate and
//     SMINV the "any" one. No site count has been measured for them, so they
//     stay unfused rather than being added on the strength of the shape
//     alone.
//   * A `cmp #0; b.ne` consumer in place of CBZ/CBNZ: that one also writes
//     NZCV, which would have to be rematerialised as well.
//   * Element size .2D and the 2S arrangement, because none of the three
//     reductions has such a form -- all three refuse Size == 3 and Size == 2
//     with Q == 0 as unallocated -- and a reduction whose element size
//     differs from the compare's.
//   * CMTST, and every floating-point compare: a different lowering and, for
//     the FP forms, NaN rules that are not the integer compare's.
//   * FMOV to XZR (Rd == 31), and a branch whose target is its own next
//     instruction.
// ---------------------------------------------------------------------------

namespace {
struct LaneTestShape {
  const char* Name;
  IR::CondClass Cond; // the lane predicate, first operand against second
  bool ZeroOperand;   // one operand is the zero vector, not a register
  bool ZeroFirst;     // ... and it is the FIRST one
};

// The five predicates DEF_OP(VLaneTestCR) can reach, and the ten A64 forms
// that map onto them. CMLT/CMLE are CMGT/CMGE with the zero first, which is
// why the mapping is a table and not a chain of ifs: the operand order is
// part of the predicate here, and getting it backwards is a wrong branch on
// one form and nothing else.
constexpr LaneTestShape LaneTestShapes[] = {
  {"CMEQ_reg_2", IR::CondClass::EQ, false, false},
  {"CMHI_2", IR::CondClass::UGT, false, false},
  {"CMHS_2", IR::CondClass::UGE, false, false},
  {"CMGT_reg_2", IR::CondClass::SGT, false, false},
  {"CMGE_reg_2", IR::CondClass::SGE, false, false},
  {"CMEQ_zero_2", IR::CondClass::EQ, true, false},
  {"CMGT_zero_2", IR::CondClass::SGT, true, false},
  {"CMGE_zero_2", IR::CondClass::SGE, true, false},
  {"CMLT_2", IR::CondClass::SGT, true, true},
  {"CMLE_2", IR::CondClass::SGE, true, true},
};
} // namespace

size_t IRBuilder::TryFuseVectorLaneTest(const Decoder::DecodedBlocks& Block, size_t Index) {
  if (!CTX->HostFeatures.SupportsVCmpFlagBranch || CTX->Config.DisableLaneTestFusion) {
    return 0;
  }

  // Strictly the last four instructions of the block: CBZ/CBNZ ends a block,
  // so a fifth instruction after them would mean they are not the branch.
  if (Index + 4 != Block.NumInstructions) {
    return 0;
  }

  const auto& Inst0 = Block.DecodedInstructions[Index];
  const auto& Inst1 = Block.DecodedInstructions[Index + 1];
  const auto& Inst2 = Block.DecodedInstructions[Index + 2];
  const auto& Inst3 = Block.DecodedInstructions[Index + 3];
  if (!Inst0.Matcher || !Inst1.Matcher || !Inst2.Matcher || !Inst3.Matcher) {
    return 0;
  }

  // Instruction 0: a vector integer compare, register or against zero.
  const LaneTestShape* Shape = nullptr;
  for (const auto& Candidate : LaneTestShapes) {
    if (strcmp(Inst0.Matcher->Name, Candidate.Name) == 0) {
      Shape = &Candidate;
      break;
    }
  }
  if (!Shape) {
    return 0;
  }

  const bool Q = Bit(Inst0.Word, 30);
  const uint32_t Size = Bits(Inst0.Word, 23, 22);
  // UMAXV, UMINV and ADDV all have no .2D and no 2S form -- ADDV() and
  // SIMDAcrossLanesMinMax() above refuse Size == 3 and Size == 2 with Q == 0
  // as unallocated -- so the fusion has no such form either. Accepting one
  // would turn an undefined instruction into a taken branch.
  if (Size > 2 || (Size == 2 && !Q)) {
    return 0;
  }
  const uint32_t Vd0 = Bits(Inst0.Word, 4, 0);
  const uint32_t Vn0 = Bits(Inst0.Word, 9, 5);
  const uint32_t Vm0 = Shape->ZeroOperand ? 0 : Bits(Inst0.Word, 20, 16);

  // Instruction 1: the horizontal reduction of that mask. UMAXV asks "any
  // lane", UMINV "every lane", ADDV "any lane" by the lane sum; same
  // arrangement as the compare, and its source must be the mask. Exact names
  // only -- UADDLV and SADDLV reduce the same mask to the same answer but
  // into an element twice as wide, and the element-size check below compares
  // the SOURCE size field, which is equal for them, so the name is the only
  // thing refusing them.
  const bool IsUMAXV = strcmp(Inst1.Matcher->Name, "UMAXV") == 0;
  const bool IsUMINV = strcmp(Inst1.Matcher->Name, "UMINV") == 0;
  const bool IsADDV = strcmp(Inst1.Matcher->Name, "ADDV") == 0;
  if (!IsUMAXV && !IsUMINV && !IsADDV) {
    return 0;
  }
  if (Bit(Inst1.Word, 30) != Q || Bits(Inst1.Word, 23, 22) != Size || Bits(Inst1.Word, 9, 5) != Vd0) {
    return 0;
  }
  const uint32_t Vd1 = Bits(Inst1.Word, 4, 0);

  // ADDV's precondition, checked rather than assumed. The sum of k matching
  // lanes is -k modulo the element width, so it can only land back on zero
  // with k >= 1 if the lane count reaches the modulus. It never does for an
  // arrangement that gets this far -- at most 16 lanes against a modulus of
  // at least 256 -- and an element of 32 bits or more cannot be reached by
  // the 16 lanes a 128-bit vector holds at all, which is why that case needs
  // no shift. A shape that ever did reach it would branch the wrong way on a
  // mask whose lanes summed to zero, so it is refused here.
  if (IsADDV) {
    const uint32_t LaneCount = (Q ? 16u : 8u) >> Size;
    const uint32_t ElemBits = 8u << Size;
    const bool SumCanWrapToZero = ElemBits < 32 && LaneCount >= (1u << ElemBits);
    if (SumCanWrapToZero) {
      return 0;
    }
  }

  // Instruction 2: FMOV out of the reduction's register. Both widths are
  // sound here: the reduction writes one element and zeroes everything above
  // it, so the 32-bit (w, s) and the 64-bit (x, d) read see the same value.
  if (strcmp(Inst2.Matcher->Name, "FMOV_float_gen") != 0) {
    return 0;
  }
  const bool Sf2 = Bit(Inst2.Word, 31);
  const uint32_t Type2 = Bits(Inst2.Word, 23, 22);
  const bool RMode2 = Bit(Inst2.Word, 19);
  const bool ToFP2 = Bit(Inst2.Word, 16);
  const uint32_t Rn2 = Bits(Inst2.Word, 9, 5);
  const uint32_t Rd2 = Bits(Inst2.Word, 4, 0);
  if (RMode2 || ToFP2 || !((!Sf2 && Type2 == 0b00) || (Sf2 && Type2 == 0b01))) {
    return 0;
  }
  if (Rn2 != Vd1 || Rd2 >= 31) {
    return 0;
  }

  // Instruction 3: CBZ/CBNZ on that GPR, either width, for the same reason.
  const bool IsCBZ = strcmp(Inst3.Matcher->Name, "CBZ") == 0;
  const bool IsCBNZ = strcmp(Inst3.Matcher->Name, "CBNZ") == 0;
  if ((!IsCBZ && !IsCBNZ) || Bits(Inst3.Word, 4, 0) != Rd2) {
    return 0;
  }

  const uint64_t TargetPC = Inst3.PC + SignExtend(Bits(Inst3.Word, 23, 5), 19) * 4;
  const uint64_t NextPC = Inst3.PC + INSTRUCTION_SIZE;
  if (TargetPC == NextPC || TargetPC == Inst3.PC) {
    return 0;
  }

  const auto ES = ElementSizeFor(Size);
  // Only UMINV carries "all". ADDV's sum pins the mask down only when it is
  // zero, so its predicate is "any", like UMAXV's.
  const bool AllLanes = IsUMINV;

  // RIP-table markers for the three instructions Core.cpp did not emit one
  // for (Inst0's is already there).
  _GuestOpcode(Inst1.PC - Entry);
  _GuestOpcode(Inst2.PC - Entry);
  _GuestOpcode(Inst3.PC - Entry);

  Ref VN = LoadV(Vn0);
  Ref VM = Shape->ZeroOperand ? VectorConstant64(0) : LoadV(Vm0);
  if (!Q) {
    // The host compare reads all 16 bytes and CR6 reduces all of them, but a
    // Q == 0 operand is only its low half. Duplicating that half upwards
    // makes every upper lane repeat a lower one, which leaves both "any" and
    // "all" exactly the 64-bit answer.
    VN = LowHalves(this, VN, VN);
    if (!Shape->ZeroOperand) {
      VM = LowHalves(this, VM, VM);
    }
  }
  Ref V1 = Shape->ZeroFirst ? VM : VN;
  Ref V2 = Shape->ZeroFirst ? VN : VM;

  // The predicate bit and the branch that reads it, adjacent and in this
  // order -- DEF_OP(CondJump)'s FromChainCR arm asserts the adjacency. Emit
  // them before switching blocks, so the cursor is at the end of this block
  // rather than reset to the start of another.
  _VLaneTestCR(ES, V1, V2, Shape->Cond, AllLanes);
  auto Jump = _CondJump(InvalidNode, InvalidNode, InvalidNode, InvalidNode, CondClass::NEQ, OpSize::iInvalid, false,
                        OpSize::iInvalid, false, true);

  // One block per edge. Neither may reuse an existing JumpTargets entry: both
  // have to write the idiom's three destinations before they leave.
  auto MakeEdge = [&](bool PredTrue) -> Ref {
    auto BlockNode = CreateNewCodeBlockAtEnd();
    SetCurrentCodeBlock(BlockNode);
    const uint64_t Target = (PredTrue == IsCBNZ) ? TargetPC : NextPC;
    if (PredTrue == AllLanes) {
      // This is the edge whose register state the branch direction forces.
      // UMAXV and ADDV took it when no lane matched, so the mask is zero in
      // every lane and so is the reduction -- the unsigned max of no ones is
      // zero, and so is their sum. UMINV took it when every lane matched, so
      // the mask is all ones and the reduction is a lane of ones. Written in
      // the guest's own order, because the three destinations may alias and
      // the guest's own later write is the one that has to survive.
      const uint64_t Lanes = AllLanes ? ~0ull : 0ull;
      const uint32_t Bytes = 1u << Size;
      StoreVQ(Vd0, Q, VectorConstant64(Lanes));
      StoreVSized(Vd1, ES, VectorConstant64(Lanes));
      StoreReg(Rd2, Sf2, Constant(AllLanes ? ((1ull << (8 * Bytes)) - 1) : 0));
      CurrentPC = Inst3.PC;
      ExitToPC(Target);
    } else {
      // Nothing is known about the mask on this edge, so the idiom is
      // re-translated. It writes no flags and cannot fault, so running it
      // after the branch instead of before is unobservable.
      CurrentPC = Inst0.PC;
      TranslateInstruction(Inst0);
      CurrentPC = Inst1.PC;
      TranslateInstruction(Inst1);
      CurrentPC = Inst2.PC;
      TranslateInstruction(Inst2);
      CurrentPC = Inst3.PC;
      ExitToPC(Target);
    }
    return BlockNode;
  };

  // The guest's fallthrough edge first, so the emitted blocks keep the
  // guest's own straight-line order.
  Ref Fallthrough = MakeEdge(!IsCBNZ);
  Ref Taken = MakeEdge(IsCBNZ);

  SetTrueJumpTarget(Jump, IsCBNZ ? Taken : Fallthrough);
  SetFalseJumpTarget(Jump, IsCBNZ ? Fallthrough : Taken);

  BlockSetPC = true;
  return 4;
}

// ---------------------------------------------------------------------------
// Scalar popcount idiom (`fmov ; cnt ; addv/uaddlv ; fmov/umov/smov`)
// ---------------------------------------------------------------------------
//
// ARMv8.0-8.7 (including Cortex-A76) has no scalar GPR popcount instruction,
// so GCC, Clang and rustc compile __builtin_popcount / __builtin_popcountll to:
//
//     fmov   sT, wN      (or fmov dT, xN)
//     cnt    vT.8b, vT.8b
//     addv   bT, vT.8b   (or uaddlv / saddlv hT, vT.8b)
//     fmov   wD, sT      (or fmov xD, dT / umov / smov lane 0)
//
// Unfused, this crosses GPR -> VSX -> VMX (vpopcntb + 8-instruction horizontal
// sum) -> GPR (~15-18 host instructions, and even more when GCC picks v31).
//
// Because the popcount of a 32-bit or 64-bit integer is in [0, 64], BOTH `addv`
// (byte 0 = pop, bytes 1..15 = 0) and `uaddlv`/`saddlv` (halfword 0 = pop,
// bytes 2..15 = 0, with pop <= 64 so byte 1 == 0) leave the EXACT same 128-bit
// register image `[pop, 0, ..., 0]` in vT -- identical to `_VCastFromGPR(i128,
// i64, Pop)` (`mtvsrdd vT, r0, Pop` on ISA 3.0). Requiring CNT and the
// reduction to overwrite the same vT leaves no other intermediate register, so
// both vT and Rd are architecturally exact after the fused 2-instruction pair.
size_t IRBuilder::TryFuseScalarPopcount(const Decoder::DecodedBlocks& Block, size_t Index) {
  static const bool Disabled = getenv("POWERARM_NOPOPCNTFUSION") != nullptr;
  if (Disabled || Index + 4 > Block.NumInstructions) {
    return 0;
  }

  const auto& Inst0 = Block.DecodedInstructions[Index];
  const auto& Inst1 = Block.DecodedInstructions[Index + 1];
  const auto& Inst2 = Block.DecodedInstructions[Index + 2];
  const auto& Inst3 = Block.DecodedInstructions[Index + 3];
  if (!Inst0.Matcher || !Inst1.Matcher || !Inst2.Matcher || !Inst3.Matcher) {
    return 0;
  }

  // Instruction 0: FMOV sT, wN (Sf=0, Type=00) or FMOV dT, xN (Sf=1, Type=01), ToFP=1, RMode1=0.
  if (strcmp(Inst0.Matcher->Name, "FMOV_float_gen") != 0) {
    return 0;
  }
  const bool Sf0 = Bit(Inst0.Word, 31);
  const uint32_t Type0 = Bits(Inst0.Word, 23, 22);
  const bool RMode0 = Bit(Inst0.Word, 19);
  const bool ToFP0 = Bit(Inst0.Word, 16);
  if (RMode0 || !ToFP0 || !((!Sf0 && Type0 == 0b00) || (Sf0 && Type0 == 0b01))) {
    return 0;
  }
  const uint32_t Rn0 = Bits(Inst0.Word, 9, 5);
  const uint32_t Vd = Bits(Inst0.Word, 4, 0);

  // Instruction 1: CNT vT.8b/.16b, vT.8b/.16b (Size == 0, Vn == Vd, Vd_out == Vd).
  // Both Q=0 (.8b) and Q=1 (.16b) produce the same value because Inst0 zeroed
  // the upper 64 bits of vT.
  if (strcmp(Inst1.Matcher->Name, "CNT") != 0 || Bits(Inst1.Word, 23, 22) != 0) {
    return 0;
  }
  if (Bits(Inst1.Word, 9, 5) != Vd || Bits(Inst1.Word, 4, 0) != Vd) {
    return 0;
  }

  // Instruction 2: ADDV bT, vT.8b/.16b or UADDLV/SADDLV hT, vT.8b/.16b (Size == 0, in-place on Vd).
  const bool IsADDV = strcmp(Inst2.Matcher->Name, "ADDV") == 0;
  const bool IsUADDLV = strcmp(Inst2.Matcher->Name, "UADDLV") == 0;
  const bool IsSADDLV = strcmp(Inst2.Matcher->Name, "SADDLV") == 0;
  if ((!IsADDV && !IsUADDLV && !IsSADDLV) || Bits(Inst2.Word, 23, 22) != 0) {
    return 0;
  }
  if (Bits(Inst2.Word, 9, 5) != Vd || Bits(Inst2.Word, 4, 0) != Vd) {
    return 0;
  }

  // Instruction 3: extract lane 0 of Vd into GPR Rd3 via FMOV, UMOV or SMOV.
  bool Sf3 = false;
  uint32_t Rd3 = 0;
  if (strcmp(Inst3.Matcher->Name, "FMOV_float_gen") == 0) {
    Sf3 = Bit(Inst3.Word, 31);
    const uint32_t Type3 = Bits(Inst3.Word, 23, 22);
    const bool RMode3 = Bit(Inst3.Word, 19);
    const bool ToFP3 = Bit(Inst3.Word, 16);
    if (RMode3 || ToFP3 || !((!Sf3 && Type3 == 0b00) || (Sf3 && Type3 == 0b01))) {
      return 0;
    }
    if (Bits(Inst3.Word, 9, 5) != Vd) {
      return 0;
    }
    Rd3 = Bits(Inst3.Word, 4, 0);
  } else if (strcmp(Inst3.Matcher->Name, "UMOV") == 0) {
    const bool Q3 = Bit(Inst3.Word, 30);
    const uint32_t Imm5 = Bits(Inst3.Word, 20, 16);
    const int Size3 = CopyElementSize(Imm5);
    if (Size3 < 0 || (Q3 != (Size3 == 3)) || (Imm5 >> (Size3 + 1)) != 0 || Bits(Inst3.Word, 9, 5) != Vd) {
      return 0;
    }
    Sf3 = Q3;
    Rd3 = Bits(Inst3.Word, 4, 0);
  } else if (strcmp(Inst3.Matcher->Name, "SMOV") == 0) {
    const bool Q3 = Bit(Inst3.Word, 30);
    const uint32_t Imm5 = Bits(Inst3.Word, 20, 16);
    const int Size3 = CopyElementSize(Imm5);
    if (Size3 < 0 || Size3 == 3 || (Size3 == 2 && !Q3) || (Imm5 >> (Size3 + 1)) != 0 || Bits(Inst3.Word, 9, 5) != Vd) {
      return 0;
    }
    Sf3 = Q3;
    Rd3 = Bits(Inst3.Word, 4, 0);
  } else {
    return 0;
  }

  _GuestOpcode(Inst1.PC - Entry);
  _GuestOpcode(Inst2.PC - Entry);
  _GuestOpcode(Inst3.PC - Entry);

  CurrentPC = Inst0.PC;
  Ref Src = LoadX(Rn0);
  Ref Pop = _Popcount(Sf0 ? OpSize::i64Bit : OpSize::i32Bit, Src);
  CurrentPC = Inst2.PC;
  StoreV(Vd, _VCastFromGPR(OpSize::i128Bit, OpSize::i64Bit, Pop));
  CurrentPC = Inst3.PC;
  StoreReg(Rd3, Sf3, Pop);
  return 4;
}

} // namespace FEXCore::A64
