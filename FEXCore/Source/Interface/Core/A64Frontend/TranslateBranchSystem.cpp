// SPDX-License-Identifier: MIT
//
// A64 branches, exception generation and the EL0-visible system instructions.
#include "Interface/Core/A64Frontend/IRBuilder.h"
#include "Interface/Core/A64Frontend/SystemRegisters.h"
#include "Interface/Core/A64Frontend/TranslateCommon.h"
#include "Interface/Context/Context.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Core/Thunks.h>

#include <cstring>

namespace FEXCore::A64 {
using namespace FEXCore::IR;

// ---------------------------------------------------------------------------
// Branches
// ---------------------------------------------------------------------------

bool IRBuilder::B_uncond(uint32_t Word) {
  ExitToPC(CurrentPC + SignExtend(Bits(Word, 25, 0), 26) * 4);
  return true;
}

bool IRBuilder::BL(uint32_t Word) {
  const uint64_t Target = CurrentPC + SignExtend(Bits(Word, 25, 0), 26) * 4;
  StoreX(30, PCValue(CurrentPC + INSTRUCTION_SIZE));
  if (JumpTargets.contains(Target)) {
    // A call to this unit's own entry stays an in-unit jump.
    ExitToPC(Target);
  } else {
    ExitCall(_InlineEntrypointOffset(OpSize::i64Bit, Target - Entry),
             _InlineEntrypointOffset(OpSize::i64Bit, CurrentPC + INSTRUCTION_SIZE - Entry));
    BlockSetPC = true;
  }
  return true;
}

bool IRBuilder::B_cond(uint32_t Word) {
  const uint64_t Target = CurrentPC + SignExtend(Bits(Word, 23, 5), 19) * 4;
  const uint32_t Cond = Bits(Word, 3, 0);
  if (Cond >= 0b1110) {
    ExitToPC(Target);
    return true;
  }

  auto Jump = _CondJump(InvalidNode, InvalidNode, InvalidNode, InvalidNode, MapCondition(Cond), OpSize::iInvalid, true);
  EmitConditionalExit(Jump, Target);
  return true;
}

bool IRBuilder::CompareBranch(uint32_t Word, bool IsNonZero) {
  const bool Is64 = Bit(Word, 31);
  const uint64_t Target = CurrentPC + SignExtend(Bits(Word, 23, 5), 19) * 4;
  Ref Value = LoadX(Bits(Word, 4, 0));
  auto Jump = _CondJump(Value, Constant(0), InvalidNode, InvalidNode, IsNonZero ? CondClass::NEQ : CondClass::EQ, SizeFor(Is64));
  EmitConditionalExit(Jump, Target);
  return true;
}

bool IRBuilder::CBZ(uint32_t Word) {
  return CompareBranch(Word, false);
}
bool IRBuilder::CBNZ(uint32_t Word) {
  return CompareBranch(Word, true);
}

bool IRBuilder::TestBranch(uint32_t Word, bool IsNonZero) {
  const uint32_t BitNumber = (Bits(Word, 31, 31) << 5) | Bits(Word, 23, 19);
  const uint64_t Target = CurrentPC + SignExtend(Bits(Word, 18, 5), 14) * 4;
  Ref Value = LoadX(Bits(Word, 4, 0));
  // The TSTZ/TSTNZ lowering requires the bit position as an inline constant.
  auto Jump = _CondJump(Value, _InlineConstant(BitNumber), InvalidNode, InvalidNode, IsNonZero ? CondClass::TSTNZ : CondClass::TSTZ,
                        OpSize::i64Bit);
  EmitConditionalExit(Jump, Target);
  return true;
}

bool IRBuilder::TBZ(uint32_t Word) {
  return TestBranch(Word, false);
}
bool IRBuilder::TBNZ(uint32_t Word) {
  return TestBranch(Word, true);
}

bool IRBuilder::BranchRegister(uint32_t Word, BranchHint Hint) {
  return BranchToRegister(Bits(Word, 9, 5), Hint);
}

bool IRBuilder::BranchToRegister(uint32_t Rn, BranchHint Hint) {
  // Hints drive the backend's call/return pairing: BL/BLR exit with Call and
  // the X30 value, RET with Return. A RET's target is still the register's
  // value, whatever the pairing predicted (see DEF_OP(ExitFunction)).
  Ref Target = LoadX(Rn);
  if (Hint == BranchHint::Call) {
    StoreX(30, PCValue(CurrentPC + INSTRUCTION_SIZE));
    ExitCall(Target, _InlineEntrypointOffset(OpSize::i64Bit, CurrentPC + INSTRUCTION_SIZE - Entry));
  } else {
    ExitFunction(Target, Hint);
  }
  BlockSetPC = true;
  return true;
}

bool IRBuilder::BR(uint32_t Word) {
  return BranchRegister(Word, BranchHint::None);
}
bool IRBuilder::BLR(uint32_t Word) {
  return BranchRegister(Word, BranchHint::Call);
}
bool IRBuilder::RET(uint32_t Word) {
  return BranchRegister(Word, BranchHint::Return);
}

// ---------------------------------------------------------------------------
// Pointer authentication (ARMv8.3-PAuth), the encodings outside the hint space
// ---------------------------------------------------------------------------
//
// The hint-space forms (PACIASP, AUTIBSP, ...) are NOPs through HINT and are
// all a Linux toolchain emits by default, which is why these were not needed
// until a guest built with -mbranch-protection=pac-ret+b-key style codegen for
// a v8.3 baseline turned up: its epilogues end in RETAB, an allocated
// instruction that is undefined without PAuth, and it took SIGILL on its first
// return.
//
// They are translated as on a CPU that implements PAuth with every key
// disabled (SCTLR_ELx.EnIA/EnIB/EnDA/EnDB clear): AddPAC and Auth return their
// operand unchanged. Nothing signs a pointer, so there are no PAC bits to
// check or strip, and each combined form is exactly its plain counterpart.
// That is also the only self-consistent choice for an embedder whose guest
// kernel is emulated and never programs keys.

// BRAA/BRAB/BRAAZ/BRABZ: bit 24 (Z) selects the modifier-register forms; the
// zero-modifier forms require Rm == 0b11111.
static bool ValidBranchAuthModifier(uint32_t Word) {
  return Bits(Word, 24, 24) != 0 || Bits(Word, 4, 0) == 0b11111;
}

bool IRBuilder::BRA(uint32_t Word) {
  if (!ValidBranchAuthModifier(Word)) {
    return false;
  }
  return BranchRegister(Word, BranchHint::None);
}
bool IRBuilder::BLRA(uint32_t Word) {
  if (!ValidBranchAuthModifier(Word)) {
    return false;
  }
  return BranchRegister(Word, BranchHint::Call);
}
bool IRBuilder::RETA(uint32_t) {
  // RETAA/RETAB take no register operand: the target is X30 and the modifier
  // SP. (The Rn field is fixed at 0b11111, which BranchRegister would read as
  // the zero register.)
  return BranchToRegister(30, BranchHint::Return);
}

bool IRBuilder::PointerAuthNop(uint32_t Word) {
  // PACIA/PACIB/PACDA/PACDB, AUTIA/AUTIB/AUTDA/AUTDB and their zero-modifier
  // forms, and XPACI/XPACD: Xd is both source and destination and comes out
  // unchanged. The zero-modifier forms (bit 13) and XPAC require Rn == 0b11111.
  const bool IsXPAC = Bits(Word, 15, 11) == 0b01000;
  const bool ZeroModifier = Bits(Word, 13, 13) != 0;
  if ((IsXPAC || ZeroModifier) && Bits(Word, 9, 5) != 0b11111) {
    return false;
  }
  return true;
}

bool IRBuilder::PACGA(uint32_t Word) {
  // Xd = a 32-bit generic authentication code for Xn under modifier Xm|SP, in
  // the upper half; the lower half is zero. No key exists here, so any pure
  // function of the two operands is a faithful implementation: a guest can
  // only compare two codes it computed itself.
  Ref Value = LoadX(Bits(Word, 9, 5));
  Ref Modifier = LoadXSP(Bits(Word, 20, 16));
  StoreReg(Bits(Word, 4, 0), true, _Lshl(OpSize::i64Bit, _Xor(OpSize::i64Bit, Value, Modifier), Constant(32)));
  return true;
}

// ---------------------------------------------------------------------------
// Exception generation
// ---------------------------------------------------------------------------

bool IRBuilder::SVC(uint32_t Word) {
  // The W1/W3 seam: syscall number in X8, arguments in X0-X5, result in X0.
  // Linux ignores the SVC immediate.
  //
  // Before the handler runs, State.pc holds the address after the SVC, which
  // is what the arm64 kernel records in ELR_EL1: a clone child resumes there,
  // and execve and signal frames built during the call read it.
  const uint64_t NextPC = CurrentPC + INSTRUCTION_SIZE;
  _StoreContext(OpSize::i64Bit, RegClass::GPR, PCValue(NextPC), offsetof(FEXCore::Core::CPUState, pc));

  // The Syscall lowering spills every static register (and NZCV) into
  // CPUState before calling the handler and stores the result in State.x[0].
  _Syscall(LoadX(8), LoadX(0), LoadX(1), LoadX(2), LoadX(3), LoadX(4), LoadX(5));
  // The handler may have changed the guest memory table along with everything else.
  ForgetGuestTableState();

  // CPUState is authoritative after the handler: it may have rewritten any
  // register or pc. The lowering's refill skips the static registers held in
  // non-volatile host registers unless a signal intervened, so reload every
  // static register here, then resume at State.pc rather than a constant.
  // (rt_sigreturn does not return here at all.)
  for (uint32_t Reg : FEXCore::Core::StaticGPRGuestReg) {
    StoreXSP(Reg, _LoadContext(OpSize::i64Bit, RegClass::GPR, FEXCore::Core::CPUState::GPROffset(Reg)));
  }
  ExitFunction(_LoadContext(OpSize::i64Bit, RegClass::GPR, offsetof(FEXCore::Core::CPUState, pc)));
  BlockSetPC = true;
  return true;
}

bool IRBuilder::BRK(uint32_t) {
  RaiseGuestSignal(CurrentPC, BreakDefinition {
                                .ErrorRegister = 0,
                                .Signal = FEXCore::Core::FAULT_SIGTRAP,
                                .TrapNumber = 0,
                                .si_code = 1, ///< TRAP_BRKPT
                              });
  return true;
}

// HLT is undefined at EL0 (no halting debug for user space), so the Pi raises
// SIGILL for every immediate. One immediate is ours: HLT #0x0F3F followed by a
// 32-byte SHA-256 is a guest->host thunk (Decoder.h, THUNK_MARKER_WORD).
//
// A thunk stub is entered with `bl`, X0 pointing at the packed arguments
// (ThunkLibs/include/common/PackedArguments.h). The host function reads and
// writes that struct, then the stub returns to X30. From the guest's side the
// whole stub is one AAPCS64 call: the Thunk lowering spills and refills every
// guest register around the host call, so nothing beyond what a call may
// clobber changes.
//
// A marker whose hash names no registered thunk raises SIGILL like any other
// HLT rather than calling a null host pointer. Blocks holding a thunk are never
// stored in the code cache (CodeCache.cpp), so this check is made again in
// every process.
//
// HLT #0x0F3E is the other end of a host->guest callback. The dispatcher
// enters the guest callee with X30 pointing at ThunkCallbackRet, a word
// POWERarm wrote there itself, so the callee's `ret` lands on it; its
// translation is CallbackReturn, which restores the interrupted thunk
// crossing's X30 and SP and returns to the host caller (PPC64Dispatcher.cpp
// CallbackPtr, BranchOps.cpp). At any other address, HLT #0x0F3E is SIGILL.
bool IRBuilder::HLT(uint32_t Word) {
  if (Word == CALLBACK_RETURN_WORD) {
    if (!CTX->SignalDelegation || CurrentPC != CTX->SignalDelegation->GetThunkCallbackRET()) {
      return false;
    }
    _CallbackReturn();
    // CallbackReturn leaves for the host and never falls through; the exit
    // only closes the block.
    ExitFunction(_LoadContext(OpSize::i64Bit, RegClass::GPR, offsetof(FEXCore::Core::CPUState, pc)));
    BlockSetPC = true;
    return true;
  }
  if (Word != THUNK_MARKER_WORD) {
    return false;
  }

  IR::SHA256Sum Sum {};
  // The decoder checked these bytes are readable (Decoder.cpp).
  std::memcpy(Sum.data, reinterpret_cast<const void*>(CurrentPC + INSTRUCTION_SIZE), sizeof(Sum.data));
  static_assert(sizeof(Sum.data) == THUNK_HASH_SIZE);
  if (!CTX->ThunkHandler || !CTX->ThunkHandler->LookupThunk(Sum)) {
    return false;
  }

  // A fault inside the host function is delivered with this PC.
  _StoreContext(OpSize::i64Bit, RegClass::GPR, PCValue(CurrentPC), offsetof(FEXCore::Core::CPUState, pc));
  _Thunk(LoadX(0), Sum);
  ExitFunction(LoadX(30), BranchHint::Return);
  BlockSetPC = true;
  return true;
}

// ---------------------------------------------------------------------------
// System
// ---------------------------------------------------------------------------

bool IRBuilder::HINT(uint32_t) {
  // NOP, YIELD, WFE, WFI, SEV, SEVL, BTI, PACIASP and the rest of the hint
  // space, plus ISB: no guest-visible effect at EL0 here. DSB and DMB used to
  // land here too -- see Barrier() for why that was wrong.
  return true;
}

// DMB and DSB.
//
// These were NOPs until the Claude Code installer wedged: every guest thread
// parked in an untimed futex on a word that no longer changed, because a
// lock-free handoff had lost its wakeup. AArch64 and PPC64 are both weakly
// ordered, but not equally: a guest DMB ISH that the JIT drops leaves the host
// free to reorder exactly the accesses the guest asked it not to, and every
// lock-free wakeup protocol in glibc, JSC and Bun's thread pool is built on
// them. Dropping them is only safe on a host at least as strongly ordered as
// the guest, which POWER9 is not.
//
// CRm bits 1:0 are the access types the barrier orders, and map onto what the
// PPC64 backend emits for each FenceType (MemoryOps.cpp):
//   0b01 (LD): loads before -> loads and stores after.   lwsync (Acquire)
//   0b10 (ST): stores before -> stores after.            hwsync (Store)
//   else (SY): everything before -> everything after.    hwsync
// ST takes the strong fence even though lwsync already orders store->store
// locally: an AArch64 barrier is cumulative over coherence order and lwsync is
// not. See DEF_OP(Fence) in JIT/PPC64LE/MemoryOps.cpp for the shape.
// The domain (CRm bits 3:2 -- OSH/NSH/ISH/SY) is not distinguished: every
// domain is at least inner-shareable as far as a guest thread on this host can
// observe, so the widest reading is the correct one.
bool IRBuilder::Barrier(uint32_t Word) {
  switch (Bits(Word, 9, 8)) {
  case 0b01: _Fence(IR::FenceType::Acquire); break;
  case 0b10: _Fence(IR::FenceType::Store); break;
  default: _Fence(IR::FenceType::LoadStore); break;
  }
  return true;
}

bool IRBuilder::CLREX(uint32_t) {
  _StoreContext(OpSize::i8Bit, RegClass::GPR, Constant(0), offsetof(FEXCore::Core::CPUState, excl_valid));
  return true;
}

bool IRBuilder::UnallocatedEncoding(uint32_t) {
  return false;
}

bool IRBuilder::DC_ZVA(uint32_t Word) {
  // DCZID_EL0 reports a 64-byte block (SystemRegisters.h); CacheLineZero
  // zeroes 64 bytes from the address rounded down to 64.
  _CacheLineZero(LoadX(Bits(Word, 4, 0)));
  return true;
}

// SMCChecks=icache: IC IVAU is the guest telling us which 64 bytes of code it
// just rewrote, and when they must become visible. Lower it to the helper that
// invalidates exactly those bytes' translations.
//
// In every other mode this stays the nop it has always been -- mtrack
// rediscovers the same writes by write-protecting the page and taking a
// SIGSEGV. See Interface/Core/SMCICache.h for the whole argument.
bool IRBuilder::IC_IVAU(uint32_t Word) {
  if (CTX->Config.SMCChecks != FEXCore::Config::CONFIG_SMC_ICACHE) {
    return CacheMaintenanceNop(Word);
  }
  _ICacheInvalidate(LoadX(Bits(Word, 4, 0)));
  return true;
}

// SMCChecks=icache: ISB is a context synchronisation event. After one, the PE
// must re-fetch -- which in this model means re-look-up -- so end the block and
// exit to the dispatcher at the next PC. That is what makes "patch my own
// block, ISB, continue" correct: the continuation misses (or finds an entry the
// IC IVAU erased) and is recompiled from the new bytes. BEFORE the ISB the old
// translation may keep running, exactly as DDI 0487 B2.2.5 permits.
//
// The exit is emitted directly rather than left to FinishOp: ExitToPC would
// emit an in-unit Jump if the next PC happens to be another block of this
// compile unit, and an in-unit jump is not a re-look-up.
//
// Decoder::EndsBlock agrees with this in icache mode, so nothing past the ISB
// is decoded into dead IR.
bool IRBuilder::ISB(uint32_t Word) {
  if (CTX->Config.SMCChecks != FEXCore::Config::CONFIG_SMC_ICACHE) {
    return HINT(Word);
  }
  ExitFunction(_InlineEntrypointOffset(OpSize::i64Bit, CurrentPC + INSTRUCTION_SIZE - Entry));
  // NZCV-LIVENESS.md §7.3: this exit stays conservative under the exit-deadness
  // policy. The IR gives the peek no way to tell it from any other constant
  // exit, so record the target here; NZCVPeek::Apply refuses it.
  ISBExitTargets.push_back(CurrentPC + INSTRUCTION_SIZE);
  BlockSetPC = true;
  return true;
}

bool IRBuilder::CacheMaintenanceNop(uint32_t) {
  // DC CVAU and IC IVAU: cache flushes for code the guest wrote. SMC tracking
  // (mtrack) already invalidates translations of written pages.
  // DC CVAC, CIVAC and CVAP: clean (and invalidate) to the point of coherency
  // or persistence. Linux lets EL0 run them (SCTLR_EL1.UCI); on a coherent host
  // with no device of the guest's on the other side they have no visible effect.
  // Firefox runs DC CIVAC at startup. DC IVAC and the set/way forms stay
  // unimplemented: they are EL1-only, so they SIGILL on hardware too.
  return true;
}

namespace {
  constexpr uint32_t SysReg(uint32_t Op0, uint32_t Op1, uint32_t CRn, uint32_t CRm, uint32_t Op2) {
    return (Op0 << 14) | (Op1 << 11) | (CRn << 7) | (CRm << 3) | Op2;
  }

  // op0:op1:CRn:CRm:op2 from an MRS/MSR (register) word.
  constexpr uint32_t SysRegOf(uint32_t Word) {
    return ((2 + Bit(Word, 19)) << 14) | (Bits(Word, 18, 16) << 11) | (Bits(Word, 15, 12) << 7) | (Bits(Word, 11, 8) << 3) |
           Bits(Word, 7, 5);
  }

  constexpr uint32_t REG_NZCV = SysReg(3, 3, 4, 2, 0);
  constexpr uint32_t REG_FPCR = SysReg(3, 3, 4, 4, 0);
  constexpr uint32_t REG_FPSR = SysReg(3, 3, 4, 4, 1);
  constexpr uint32_t REG_TPIDR_EL0 = SysReg(3, 3, 13, 0, 2);
  constexpr uint32_t REG_TPIDRRO_EL0 = SysReg(3, 3, 13, 0, 3);
  constexpr uint32_t REG_CTR_EL0 = SysReg(3, 3, 0, 0, 1);
  constexpr uint32_t REG_DCZID_EL0 = SysReg(3, 3, 0, 0, 7);
  // Generic timer, EL0-readable half. Exactly these two: on the Pi, CNTPCT_EL0,
  // CNTVCTSS_EL0/CNTPCTSS_EL0 (FEAT_ECV, which the A76 lacks and our ID
  // registers agree it lacks) and CNTKCTL_EL1 all SIGILL from EL0, so they must
  // stay absent here to fault the same way.
  constexpr uint32_t REG_CNTFRQ_EL0 = SysReg(3, 3, 14, 0, 0);
  constexpr uint32_t REG_CNTPCT_EL0 = SysReg(3, 3, 14, 0, 1);
  constexpr uint32_t REG_CNTVCT_EL0 = SysReg(3, 3, 14, 0, 2);
} // namespace

bool IRBuilder::MRS(uint32_t Word) {
  const uint32_t Reg = SysRegOf(Word);
  const uint32_t Rt = Bits(Word, 4, 0);

  switch (Reg) {
  case REG_NZCV: StoreX(Rt, _LoadNZCV()); return true;
  case REG_FPCR: StoreW(Rt, _LoadContext(OpSize::i32Bit, RegClass::GPR, offsetof(FEXCore::Core::CPUState, fpcr))); return true;
  case REG_FPSR: StoreW(Rt, _LoadFPSR()); return true;
  case REG_TPIDR_EL0: StoreX(Rt, _LoadContext(OpSize::i64Bit, RegClass::GPR, offsetof(FEXCore::Core::CPUState, tpidr_el0))); return true;
  case REG_TPIDRRO_EL0:
    StoreX(Rt, _LoadContext(OpSize::i64Bit, RegClass::GPR, offsetof(FEXCore::Core::CPUState, tpidrro_el0)));
    return true;
  case REG_CTR_EL0: StoreX(Rt, Constant(SystemRegisters::CTR_EL0)); return true;
  case REG_DCZID_EL0: StoreX(Rt, Constant(SystemRegisters::DCZID_EL0)); return true;

  // CNTVCT_EL0, the virtual counter. V8 reads it as its high-resolution clock,
  // which is where code-server's Node dies without it. The PPC64 lowering of
  // CycleCounter is `mftb`, the host timebase, which is a free-running upcount
  // at a fixed rate exactly like the ARM virtual counter.
  //
  // SelfSynchronizingLoads=false deliberately: that flag makes the lowering
  // emit `isync` first, which is the RDTSCP ordering guarantee, not this one.
  // Plain CNTVCT_EL0 carries no ordering requirement -- a guest that needs one
  // issues ISB itself -- and paying for a pipeline flush on every clock read in
  // a JIT's hot timing path would be a real cost for nothing. It is also why
  // CNTVCTSS_EL0, the self-synchronising form, staying unimplemented is both
  // faithful to the A76 and the cheap answer.
  //
  // An embedder can ask for a counter at a rate of its choosing
  // (Context::SetGuestCounter): its guest assumes a fixed tick rate instead of
  // dividing by CNTFRQ, so here the multiply-shift the note below avoids is the
  // point. It is one high multiply by a 0.64 fixed-point factor, and the
  // embedder computes the same product on its side so that ticks it hands the
  // guest and ticks the guest reads for itself are the same number.
  //
  // CNTPCT_EL0, the physical counter, is that embedder's case too: such a
  // guest reads it directly. It stays unimplemented otherwise, as Linux leaves
  // it at EL0 in the model this front end follows.
  case REG_CNTPCT_EL0:
    if (!CTX->GuestCounterFrequency) {
      return false;
    }
    [[fallthrough]];
  case REG_CNTVCT_EL0: {
    Ref Counter = _CycleCounter(false);
    if (CTX->GuestCounterFrequency) {
      Counter = _UMulH(OpSize::i64Bit, Counter, Constant(CTX->GuestCounterFactor));
    }
    StoreX(Rt, Counter);
    return true;
  }

  // CNTFRQ_EL0: the rate CNTVCT ticks at, so it must describe `mftb` -- the
  // real host timebase, not the Pi's 54 MHz. CNTFRQ is a board property rather
  // than a CPU feature (real arm64 hardware ranges from 24 MHz to 1 GHz) and
  // every correct guest divides by whatever it reads, so reporting the truth is
  // both honest and free; faking the Pi's value would mean a multiply-shift on
  // every counter read just to keep the pair self-consistent. This is the one
  // place the A64 system-register surface deliberately does NOT model the Pi --
  // see the note in SystemRegisters.h.
  //
  // The frequency is baked in as a constant, so it is captured in cached code.
  // That is sound here because it is a property of the host the cache is keyed
  // on, and architecturally 512 MHz on every POWER8 and later part.
  //
  // A host that cannot report a frequency leaves this unimplemented rather than
  // returning zero: zero is what a guest divides by.
  case REG_CNTFRQ_EL0:
    if (CTX->GuestCounterFrequency) {
      StoreX(Rt, Constant(CTX->GuestCounterFrequency));
      return true;
    }
    if (!CTX->CycleCounterFrequency) {
      return false;
    }
    StoreX(Rt, Constant(CTX->CycleCounterFrequency));
    return true;
  default: break;
  }

  // The ID register space Linux emulates for EL0 (arch/arm64/kernel/cpufeature.c,
  // emulate_sys_reg): op0=3, op1=0, CRn=0, CRm=0 or 2..7. Unknown registers in
  // CRm 2..7 read as zero; in CRm 0 only MIDR, MPIDR and REVIDR exist.
  const uint32_t Op0 = Reg >> 14;
  const uint32_t Op1 = (Reg >> 11) & 7;
  const uint32_t CRn = (Reg >> 7) & 15;
  const uint32_t CRm = (Reg >> 3) & 15;
  const uint32_t Op2 = Reg & 7;
  if (Op0 != 3 || Op1 != 0 || CRn != 0 || CRm == 1) {
    return false;
  }

  uint64_t Value {};
  if (!SystemRegisters::ReadIDRegister(CRm, Op2, &Value)) {
    return false;
  }
  StoreX(Rt, Constant(Value));
  return true;
}

bool IRBuilder::MSR_reg(uint32_t Word) {
  const uint32_t Reg = SysRegOf(Word);
  const uint32_t Rt = Bits(Word, 4, 0);

  switch (Reg) {
  case REG_NZCV:
    // StoreNZCV reads bits 31:28; the rest of the word is RES0.
    _StoreNZCV(LoadX(Rt));
    return true;
  case REG_FPCR: {
    Ref FPCR = _And(OpSize::i64Bit, LoadX(Rt), Constant(SystemRegisters::FPCR_WRITABLE_MASK));
    _StoreContext(OpSize::i32Bit, RegClass::GPR, FPCR, offsetof(FEXCore::Core::CPUState, fpcr));
    SyncHostRoundingMode(FPCR);
    return true;
  }
  case REG_FPSR:
    _StoreFPSR(LoadX(Rt));
    return true;
  case REG_TPIDR_EL0: _StoreContext(OpSize::i64Bit, RegClass::GPR, LoadX(Rt), offsetof(FEXCore::Core::CPUState, tpidr_el0)); return true;
  default:
    // TPIDRRO_EL0 and every ID register are read-only at EL0.
    return false;
  }
}

} // namespace FEXCore::A64
