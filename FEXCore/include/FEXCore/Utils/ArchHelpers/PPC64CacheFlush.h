// SPDX-License-Identifier: MIT
#pragma once

// ---------------------------------------------------------------------------
// Instruction-cache publication for freshly written host code, on ppc64le.
//
// WHY THIS EXISTS AT ALL — read before "simplifying" it back to a builtin.
//
// This file replaces `__builtin___clear_cache()`, which on this platform
// performs NO cache maintenance whatsoever. Measured on the AC922, 2026-08-13:
//
//   * gcc 16.1.1  `-O2`: the builtin expands to nothing. A function whose only
//     statement is the builtin compiles to a single `blr`.
//   * clang 22.1.8 `-O2` (this tree's compiler): the builtin lowers to
//     `bl __clear_cache`, which binds to `__clear_cache@GCC_3.0` in
//     /usr/lib/libgcc_s.so.1. That symbol is 0x24 bytes of prologue and
//     epilogue ending in `blr` — no dcbst, no sync, no icbi, no isync.
//
// POWER's instruction cache is NOT coherent with the data cache. Instructions
// written through the store path (the JIT emitter, a memcpy out of the code
// cache, a relocation patch) sit in the D-cache; the fetch unit reads the
// I-cache. Without explicit maintenance a branch into that memory can execute
// whatever the I-cache last held for the same physical line. Everything
// appeared to work anyway, because the window requires the line to have been
// fetched as *different* code beforehand — which is exactly what a JIT with a
// recycled code buffer eventually does.
//
// The sequence below is the one from Power ISA Book II, "Synchronization
// Requirements for Instruction Storage": for each block, `dcbst` to push the
// stored bytes out to coherent storage; one `sync` to order every dcbst ahead
// of the invalidations; for each block, `icbi` to invalidate the instruction
// cache (broadcast to all processors on this implementation); one `sync` to
// ensure the icbis have been performed; `isync` to discard anything already
// prefetched into this thread's pipeline.
//
// Residual, unchanged and inherent: a thread ALREADY executing inside the
// modified range does not itself execute the `isync`, so it may retire the old
// instruction. x86 says the same thing about cross-modifying code without a
// serialising instruction on the executing processor. Callers that patch live
// code (the block linker/delinker, SMC backpatch) are written so that both the
// old and the new word are a correct-behaviour path.
// ---------------------------------------------------------------------------

#include <atomic>
#include <cstddef>
#include <cstdint>

#ifdef __powerpc64__
#include <sys/auxv.h>
#endif

namespace FEXCore::ArchHelpers::PPC64 {

#ifdef __powerpc64__

/**
 * @brief Cache block size in bytes to stride the dcbst/icbi loops by.
 *
 * Queried from the auxiliary vector rather than assumed: `dcbst` and `icbi`
 * each operate on one block of their respective cache, and the two sizes are
 * not architecturally required to match. Striding by the SMALLER of the two is
 * the only value that is guaranteed to touch every block of both caches.
 *
 * POWER8/POWER9 report 128 for both. A stride smaller than the true block size
 * is merely redundant work (the extra dcbst/icbi hit blocks already covered),
 * never incorrect, so a missing or nonsensical auxv value falls back to 32 —
 * the smallest block size any PowerPC implementation has used.
 *
 * SIGNAL SAFETY — why this is not a `static const size_t X = f();`.
 * FlushICacheRange is reachable from inside a SIGSEGV handler: the SMC store
 * backpatcher rewrites a faulting store instruction from HandleSegfault
 * (LinuxSyscalls/SyscallsSMCTracking.cpp). A function-local static with a
 * dynamic initialiser emits a __cxa_guard_acquire/release pair, and a signal
 * taken on the same thread while that guard is held re-enters it — recursive
 * initialisation, which aborts or deadlocks. A constant-initialised
 * std::atomic emits no guard at all; the worst case is two threads both
 * computing the same value and storing it, which is harmless.
 *
 * The `getauxval` calls themselves are not on that path in practice — the
 * first flush in any process is PPC64Dispatcher's constructor, from
 * ContextImpl::InitCore, before any guest code runs and therefore before any
 * SMC fault can be taken. Even if one did land there, glibc's getauxval for a
 * non-HWCAP tag is a walk of the auxv array saved at startup: no lock, no
 * allocation, nothing that a signal can interrupt unsafely.
 */
// Same signal-safety rules as the block-size helpers below: constant-initialised
// atomic, no guard variable. 0 = unknown, 1 = no, 2 = yes.
inline bool CoherentICache() {
  static std::atomic<uint8_t> Cached {0};
  uint8_t State = Cached.load(std::memory_order_relaxed);
  if (State == 0) [[unlikely]] {
    // Linux UAPI arch/powerpc/include/uapi/asm/cputable.h:
    // PPC_FEATURE_ICACHE_SNOOP = 0x00002000 (NOT 0x00000002, which is PPC_FEATURE_TRUE_LE).
    constexpr unsigned long PPC_FEATURE_ICACHE_SNOOP_BIT = 0x00002000UL;
    State = (::getauxval(AT_HWCAP) & PPC_FEATURE_ICACHE_SNOOP_BIT) ? 2 : 1;
    Cached.store(State, std::memory_order_relaxed);
  }
  return State == 2;
}

inline size_t DCacheBlockSize() {
  static std::atomic<size_t> Cached {0}; // constant-initialised: no guard variable
  size_t Size = Cached.load(std::memory_order_relaxed);
  if (Size != 0) [[likely]] {
    return Size;
  }

  unsigned long Chosen = ::getauxval(AT_DCACHEBSIZE);
  if (Chosen == 0 || (Chosen & (Chosen - 1)) != 0) {
    Chosen = 32;
  }

  Size = static_cast<size_t>(Chosen);
  Cached.store(Size, std::memory_order_relaxed);
  return Size;
}

inline size_t ICacheBlockSize() {
  static std::atomic<size_t> Cached {0}; // constant-initialised: no guard variable
  size_t Size = Cached.load(std::memory_order_relaxed);
  if (Size != 0) [[likely]] {
    return Size;
  }

  unsigned long Chosen = ::getauxval(AT_ICACHEBSIZE);
  if (Chosen == 0 || (Chosen & (Chosen - 1)) != 0) {
    Chosen = 32;
  }

  Size = static_cast<size_t>(Chosen);
  Cached.store(Size, std::memory_order_relaxed);
  return Size;
}

// Backwards-compatible helper returning min(DCacheBlockSize, ICacheBlockSize).
inline size_t CacheBlockSize() {
  const size_t DBlock = DCacheBlockSize();
  const size_t IBlock = ICacheBlockSize();
  return DBlock < IBlock ? DBlock : IBlock;
}

/**
 * @brief Publish freshly written instructions in [Start, Start+Length) to the
 *        fetch stream.
 *
 * Must be called AFTER the last store to the range and BEFORE anything can
 * branch into it. The "memory" clobbers keep the compiler from sinking those
 * stores past the maintenance.
 *
 * @param Start  First byte of the modified range. Need not be block-aligned;
 *               the loops align down so a partially-covered first block is
 *               still invalidated.
 * @param Length Byte length of the modified range. Zero is a no-op.
 */
inline void FlushICacheRange(const void* Start, size_t Length) {
  if (Length == 0) {
    return;
  }

  // PPC_FEATURE_ICACHE_SNOOP (POWER5 through POWER10): the processor keeps its
  // instruction cache coherent with stores, so `sync; icbi 0,%0; isync`
  // (matching Linux's arch/powerpc/kernel/vdso/cacheflush.S and
  // flush_icache_range) is all that is needed. Non-snooping implementations
  // (e.g. FPGA cores with split D/I caches such as 128B D-cache + 64B I-cache)
  // clear PPC_FEATURE_ICACHE_SNOOP and stride each loop by its own block size.
  if (CoherentICache()) [[likely]] {
    asm volatile("sync; icbi 0,%0; isync" ::"r"(Start) : "memory");
    return;
  }

  const size_t DBlockSize = DCacheBlockSize();
  const size_t IBlockSize = ICacheBlockSize();
  const uintptr_t Base = reinterpret_cast<uintptr_t>(Start);
  const uintptr_t End = Base + Length;

  const uintptr_t DBegin = Base & ~static_cast<uintptr_t>(DBlockSize - 1);
  for (uintptr_t P = DBegin; P < End; P += DBlockSize) {
    asm volatile("dcbst 0,%0" ::"r"(P) : "memory");
  }
  // Orders every dcbst above ahead of every icbi below.
  asm volatile("sync" ::: "memory");

  const uintptr_t IBegin = Base & ~static_cast<uintptr_t>(IBlockSize - 1);
  for (uintptr_t P = IBegin; P < End; P += IBlockSize) {
    asm volatile("icbi 0,%0" ::"r"(P) : "memory");
  }
  // sync: the icbis have been performed. isync: this thread refetches.
  asm volatile("sync; isync" ::: "memory");
}

/**
 * @brief Publish two freshly written instruction ranges (e.g. hot + cold code
 *        of a cached block) with a single sync/isync pair on coherent-icache
 *        POWER5–POWER10 processors.
 */
inline void FlushICacheDualRange(const void* Start1, size_t Length1, const void* Start2, size_t Length2) {
  if (Length2 == 0) {
    FlushICacheRange(Start1, Length1);
    return;
  }
  if (Length1 == 0) {
    FlushICacheRange(Start2, Length2);
    return;
  }
  if (CoherentICache()) [[likely]] {
    asm volatile("sync; icbi 0,%0; icbi 0,%1; isync" ::"r"(Start1), "r"(Start2) : "memory");
    return;
  }
  FlushICacheRange(Start1, Length1);
  FlushICacheRange(Start2, Length2);
}

#else

/**
 * @brief Non-ppc64 fallback. Retained only so shared headers (CodeEmitter,
 *        ThunkLibs) still compile off-target; this port has no other backend.
 */
inline void FlushICacheRange(const void* Start, size_t Length) {
  __builtin___clear_cache(reinterpret_cast<char*>(const_cast<void*>(Start)),
                          reinterpret_cast<char*>(const_cast<void*>(Start)) + Length);
}

inline void FlushICacheDualRange(const void* Start1, size_t Length1, const void* Start2, size_t Length2) {
  if (Length1 > 0) {
    FlushICacheRange(Start1, Length1);
  }
  if (Length2 > 0) {
    FlushICacheRange(Start2, Length2);
  }
}

#endif

} // namespace FEXCore::ArchHelpers::PPC64
