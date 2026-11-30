// SPDX-License-Identifier: MIT
/*
$info$
tags: frontend|a64|memredirect
desc: The size-gated prologue that hands a guest memset/memcpy/memmove to the host's
$end_info$
*/

// The guest side of the libc memory-routine redirect (docs/powerarm/THUNKS-DESIGN.md
// 4.2; DESIGN.md 6.3 is why a FULL libc thunk is refused instead).
//
// What this emits, ahead of the hooked routine's own translation:
//
//     entry:   if (X2 < Threshold) goto fallthrough
//              State.pc = <routine's guest address>      ; precise PC for faults
//              MemRedirect(X0, X1, X2, Kind)             ; zero-spill in-JIT VSX/dcbz
//              ExitFunction(X30, Return)
//     fallthrough:
//              ... the normal decode of the same address, unchanged ...
//
// Three things about that shape are load-bearing.
//
// 1. It is a PREFIX, not a replacement. The routine is still decoded and still
//    registers its guest code ranges, so SMCChecks=mtrack keeps covering the
//    routine's own bytes and a call below the threshold is the guest's own code
//    running. That is why this is NOT built on AddCustomIREntrypoint: a custom IR
//    handler IS the whole block (Core.cpp GenerateIR) and sets
//    NeedsAddGuestCodeRanges=false, both of which are the opposite of what a gate
//    needs. The block structure here is instead the one the full-SMC
//    validate/continue pair already uses, which needs no contract change at all.
//
// 2. The State.pc store sets the guest PC to the routine's own entry before the
//    in-JIT copy runs. Because DEF_OP(MemRedirect) executes inside the JIT code
//    buffer with WasInJIT == true and leaves all pinned guest registers intact,
//    a mid-copy guest page fault (guard page, GC write barrier, mtrack SMC) or
//    async signal spills SRA with State.pc == RoutinePC, copies the kernel's
//    si_addr verbatim, and resumes the exact faulting instruction via
//    RestoreContext when the guest handler returns without redirecting PC.
//
// 3. DEF_OP(MemRedirect) uses only backend scratch registers, avoiding the
//    ~110-cycle 32-VSR spill/refill of DEF_OP(Thunk) and leaving X0 holding the
//    destination pointer (the C return value of all three routines).

#include "Interface/Context/Context.h"
#include "Interface/Core/A64Frontend/IRBuilder.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/IR/IR.h>

namespace FEXCore::A64 {

bool IRBuilder::EmitMemRedirectGate(uint64_t RoutinePC) {
  if (UsesGuestMemoryTable()) {
    return false;
  }
  const auto Kind = CTX->LookupMemRedirect(RoutinePC);
  if (Kind == FEXCore::Context::MemRedirectKind::None) {
    return false;
  }

  // AAPCS64: X0 = dest, X1 = src (memcpy/memmove) or fill byte (memset),
  // X2 = n, X30 = return address. X2 is the gate's input.
  //
  // Unsigned compare: n is a size_t, so a "negative" count from a caller bug is
  // an enormous unsigned one. Taking the native path for it is the right answer --
  // the routine then faults the same way the guest's own loop would, and the
  // fault reaches the guest with State.pc == RoutinePC.
  const uint64_t Threshold = CTX->Config.MemRedirectThreshold();
  auto Size = LoadX(2);
  auto Gate = _CondJump(Size, _Constant(Threshold), InvalidNode, InvalidNode, FEXCore::IR::CondClass::UGE, OpSize::i64Bit);

  auto FallthroughPred = GetCurrentBlock();
  auto RedirectBlock = CreateNewCodeBlockAtEnd();
  SetTrueJumpTarget(Gate, RedirectBlock);

  SetCurrentCodeBlock(RedirectBlock);
  _StoreContext(OpSize::i64Bit, FEXCore::IR::RegClass::GPR, PCValue(RoutinePC), offsetof(FEXCore::Core::CPUState, pc));
  _MemRedirect(LoadX(0), LoadX(1), LoadX(2), static_cast<uint8_t>(Kind));
  // X0 remains untouched (holding dest, the C return value of all three routines),
  // and BranchHint::Return lets the exit use the shadow return stack.
  ExitFunction(LoadX(30), FEXCore::IR::BranchHint::Return);

  // Fall through into the routine's own translation, which the caller continues
  // emitting into this block.
  auto FallthroughBlock = CreateNewCodeBlockAfter(FallthroughPred);
  SetFalseJumpTarget(Gate, FallthroughBlock);
  SetCurrentCodeBlock(FallthroughBlock);
  StartContinuationBlock();
  return true;
}

} // namespace FEXCore::A64
