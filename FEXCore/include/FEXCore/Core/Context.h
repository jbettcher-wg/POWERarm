// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <functional>
#include <stdint.h>

#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Core/CodeCache.h>
#include <FEXCore/IR/IR.h>
#include <FEXCore/Utils/CompilerDefs.h>
#include <FEXCore/Utils/IntervalList.h>
#include <FEXCore/fextl/memory.h>
#include <FEXCore/fextl/set.h>
#include <FEXCore/fextl/string.h>
#include <FEXCore/fextl/vector.h>
#include <FEXCore/Utils/WritePriorityMutex.h>

namespace FEXCore {
struct HostFeatures;
class ThunkHandler;
} // namespace FEXCore

namespace FEXCore::Core {
struct CPUState;
struct InternalThreadState;
} // namespace FEXCore::Core

namespace FEXCore::HLE {
class SyscallHandler;
} // namespace FEXCore::HLE

namespace FEXCore::IR {
class IREmitter;
struct SHA256Sum;
} // namespace FEXCore::IR

namespace FEXCore::Context {

using CodeRangeInvalidationFn = std::function<void(uint64_t start, uint64_t Length)>;

using CustomIREntrypointHandler = std::function<void(uintptr_t Entrypoint, IR::IREmitter*)>;

/**
 * Which guest libc memory routine a MemRedirect hook stands in for
 * (THUNKS-DESIGN.md 4.2). The kind picks both the host routine the thunk calls
 * and the AAPCS64 reading of the argument registers, so it is NOT interchangeable:
 * memset's X1 is an int fill value, memcpy's and memmove's X1 is a source pointer.
 */
enum class MemRedirectKind : uint8_t {
  None = 0,
  Memset,
  Memcpy,
  Memmove,
};

using ExitHandler = std::function<void(Core::InternalThreadState* Thread)>;

/**
 * Result of Context::AllocateJITAuxMemory: a chunk carved out of the JIT's own
 * code buffer. See that method for the contract.
 */
struct JITAuxAllocation {
  ///< Start of the chunk, or nullptr when the request could not be served.
  uint8_t* Ptr {};
  ///< Base address of the CodeBuffer the chunk was carved from.
  uint64_t BufferBase {};
  ///< Generation of that CodeBuffer; see Context::GetJITCodeBufferGeneration.
  uint64_t Generation {};
};

class Context {
public:
  virtual ~Context() = default;
  /**
   * @brief [[threadsafe]] Create a new FEXCore context object
   *
   * This is necessary to do when running threaded contexts
   *
   * @return a new context object
   */
  FEX_DEFAULT_VISIBILITY static fextl::unique_ptr<FEXCore::Context::Context> CreateNewContext(const FEXCore::HostFeatures& Features);

  /**
   * @brief Allows setting up in memory code and other things prior to launchign code execution
   *
   * @param CTX The context that we created
   * @param Loader The loader that will be doing all the code loading
   *
   * @return true if we loaded code
   */
  FEX_DEFAULT_VISIBILITY virtual bool InitCore() = 0;

  /**
   * @brief Executes the supplied thread context on the current thread until a return is requested
   */
  FEX_DEFAULT_VISIBILITY virtual void ExecuteThread(FEXCore::Core::InternalThreadState* Thread) = 0;

  FEX_DEFAULT_VISIBILITY virtual bool CheckIfBlockIsCacheable(FEXCore::Core::InternalThreadState& Thread, uint64_t GuestRIP, uint64_t MaxInst) = 0;
  FEX_DEFAULT_VISIBILITY virtual void CompileRIP(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestRIP) = 0;
  FEX_DEFAULT_VISIBILITY virtual void CompileRIPCount(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestRIP, uint64_t MaxInst) = 0;

  FEX_DEFAULT_VISIBILITY virtual void HandleCallback(FEXCore::Core::InternalThreadState* Thread, uint64_t RIP) = 0;

  ///< "The current block" is the JIT block containing HostPC, resolved through the per-CodeBuffer block index
  ///< (Interface/Core/CPUBackend.h). HostPC is explicit because nothing in guest state names the running block any
  ///< more: the JIT no longer stores its header address into CpuStateFrame::State.InlineJITBlockHeader on entry.
  ///< Callers already have the host PC in hand (ArchHelpers::Context::GetPc on a ucontext, or the fault PC).
  FEX_DEFAULT_VISIBILITY virtual bool
  IsAddressInCurrentBlock(FEXCore::Core::InternalThreadState* Thread, uint64_t HostPC, uint64_t Address, uint64_t Size) = 0;
  FEX_DEFAULT_VISIBILITY virtual bool IsCurrentBlockSingleInst(FEXCore::Core::InternalThreadState* Thread, uint64_t HostPC) = 0;
  FEX_DEFAULT_VISIBILITY virtual uint64_t GetGuestBlockEntry(FEXCore::Core::InternalThreadState* Thread, uint64_t HostPC) = 0;

  ///< State reconstruction helpers
  ///< Reconstructs the guest RIP from the passed in thread context and related Host PC.
  FEX_DEFAULT_VISIBILITY virtual uint64_t RestoreRIPFromHostPC(FEXCore::Core::InternalThreadState* Thread, uint64_t HostPC) = 0;

  /**
   * @brief Create a new thread object that doesn't inherit any state.
   * Used to create FEX thread objects in preparation for creating a true OS thread.
   *
   * @param InitialRIP The starting RIP of this thread
   * @param StackPointer The starting RSP of this thread
   * @param NewThreadState The thread state to inherit from if not nullptr.
   *
   * @return A new InternalThreadState object for using with a new guest thread.
   */

  FEX_DEFAULT_VISIBILITY virtual FEXCore::Core::InternalThreadState*
  CreateThread(uint64_t InitialRIP, uint64_t StackPointer, const FEXCore::Core::CPUState* NewThreadState = nullptr) = 0;

  FEX_DEFAULT_VISIBILITY virtual void DestroyThread(FEXCore::Core::InternalThreadState* Thread) = 0;

  /**
   * @brief Give back everything an InternalThreadState owns outright, without deleting the object.
   *
   * For a thread whose InternalThreadState is deliberately leaked so that a
   * signal delivered after teardown still has valid memory to read (see
   * ThreadManager::HandleThreadDeletion). The object, and every field a stale
   * signal handler reads out of it, stays allocated; the mappings and the
   * compiler-side heap it owns do not.
   *
   * The caller guarantees the thread will never execute guest code again and
   * is no longer reachable from any per-thread walk.
   *
   * Idempotent, and a superset of what DestroyThread releases before deleting.
   */
  FEX_DEFAULT_VISIBILITY virtual void ReleaseDeadThreadResources(FEXCore::Core::InternalThreadState* Thread) = 0;
#ifndef _WIN32
  FEX_DEFAULT_VISIBILITY virtual void LockBeforeFork(FEXCore::Core::InternalThreadState* Thread) {}
  FEX_DEFAULT_VISIBILITY virtual void UnlockAfterFork(FEXCore::Core::InternalThreadState* Thread, bool Child) {}
#endif
  FEX_DEFAULT_VISIBILITY virtual void SetSignalDelegator(FEXCore::SignalDelegator* SignalDelegation) = 0;
  FEX_DEFAULT_VISIBILITY virtual void SetSyscallHandler(FEXCore::HLE::SyscallHandler* Handler) = 0;
  FEX_DEFAULT_VISIBILITY virtual void SetThunkHandler(FEXCore::ThunkHandler* Handler) = 0;

  /**
   * @brief Present the guest a timer counter that ticks at FrequencyHz instead of the host's.
   *
   * For embedders whose guest assumes a fixed counter rate rather than dividing by CNTFRQ_EL0
   * (a console SDK does), and reads the physical counter. Once set:
   *  - MRS CNTVCT_EL0 and MRS CNTPCT_EL0 both yield the high 64 bits of
   *    host_counter * Factor, so the embedder can compute the identical value on its side with
   *    the same Factor (normally floor(2^64 * FrequencyHz / host_frequency));
   *  - MRS CNTFRQ_EL0 yields FrequencyHz.
   * Without it CNTVCT_EL0 is the raw host counter, CNTFRQ_EL0 the host rate, and CNTPCT_EL0 is
   * unimplemented, which is the Linux-guest model.
   *
   * Both values are baked into translated code. Call it before any guest code is compiled and
   * do not change it afterwards without clearing the code cache.
   */
  FEX_DEFAULT_VISIBILITY virtual void SetGuestCounter(uint64_t FrequencyHz, uint64_t Factor) = 0;

  /**
   * @brief Reach guest DATA through a table instead of treating guest addresses as host addresses.
   *
   * For embedders whose guest pages cannot each be mapped where the guest expects them: a guest
   * with 4 KiB pages on a host with 64 KiB pages, where two guest pages in one host page may
   * need different backing, or one piece of memory appears at two guest addresses that are not
   * congruent modulo the host page size.
   *
   * TableBase points at an array of int64_t, one per 4 KiB guest page, indexed by bits
   * [12, 12 + IndexBits) of the guest address. Each entry is (host address of the page) minus
   * (guest address of the page), so the host address of any byte is the guest address plus the
   * entry. Every load, store, atomic, exclusive, prefetch and DC ZVA the A64 frontend emits is
   * translated this way; nothing is checked, so the embedder points unmapped pages at memory
   * that faults.
   *
   * Bit 0 of an entry is a flag (the address part is a multiple of 4 KiB, so it is free): "the
   * page after this one is not adjacent to it in host memory". An access wider than a byte that
   * starts in a flagged page and runs into the next one cannot be served by one entry, so it is
   * made to fault with bit 62 of the host address set, and the embedder's fault handler carries
   * it out. Without the flag such an access uses this page's entry for all of its bytes, which
   * is right exactly when the two pages are adjacent in the host too. The other low bits of an
   * entry must be zero.
   *
   * NOT covered: guest CODE is still fetched from the guest address itself, so code pages must
   * be readable there.
   *
   * Both values are baked into translated code. Call it before any guest code is compiled.
   */
  FEX_DEFAULT_VISIBILITY virtual void SetGuestMemoryTable(uint64_t TableBase, uint32_t IndexBits) = 0;

  /**
   * @brief Gives guest STORES a table of their own, of the same shape as the one above.
   *
   * An embedder often has pages the guest may read freely but must not write behind its back:
   * memory a GPU emulation keeps a copy of, for one. With a single table such a page has to
   * fault on every access, reads included. With this set, loads (and prefetches) use the table
   * from SetGuestMemoryTable and everything that writes -- stores, DC ZVA, the atomics, CAS,
   * and both halves of a native exclusive pair, so that the two use one address -- uses this
   * one, and the embedder can point a page at faulting memory in this table alone.
   *
   * Zero (the default) means stores use the same table as loads. Baked into translated code;
   * call it before any guest code is compiled.
   */
  FEX_DEFAULT_VISIBILITY virtual void SetGuestMemoryStoreTable(uint64_t TableBase) = 0;

  /**
   * @brief Lets a store to a page the store table has pointed at faulting memory be handed to
   * the embedder by a call, instead of by the fault.
   *
   * The embedder says where its faulting memory for stores is: one region of 2^Bits bytes at
   * Base (Base a multiple of 2^Bits), laid out so that a guest address's faulting host address
   * is Base plus the guest address -- which is what a table entry of Base gives. A plain store
   * (StoreMem; not the atomics, the exclusives, DC ZVA or a byte-reversed store, and not a
   * store through the stack pointer) then tests its host address against the region before it
   * is made: three instructions and a branch that is not taken. If the address is in the
   * region, Handler is called with the guest address, the bytes to store and their count,
   * from translated code, on the guest thread, with the guest register state written back and
   * no signal involved. If it returns true the store is done and translated code carries on
   * after it. If it returns false the store is made as before and faults.
   *
   * Zero bits (the default) turns the test off. Baked into translated code; call it before any
   * guest code is compiled.
   */
  using GuestStoreHandler = bool (*)(uint64_t GuestAddress, const void* Bytes, uint32_t Size);
  FEX_DEFAULT_VISIBILITY virtual void SetGuestStoreTrapRegion(uint64_t Base, uint32_t Bits, GuestStoreHandler Handler) = 0;

  virtual AbstractCodeCache& GetCodeCache() = 0;
  virtual void SetCodeMapWriter(fextl::unique_ptr<CodeMapWriter>) = 0;
  virtual void FlushAndCloseCodeMap() = 0;

  // Stops and joins any background translation thread (the translate-ahead
  // helper). The frontend calls this at every terminal point -- thread-manager
  // Stop, and before a code-cache image save -- because the cache writer
  // fork()s without the LockBeforeFork handshake and must not inherit a helper
  // that was holding an internal lock. Idempotent and safe to call when no
  // helper was ever started.
  FEX_DEFAULT_VISIBILITY virtual void StopBackgroundTranslation() {}

  FEX_DEFAULT_VISIBILITY virtual void ClearCodeCache(FEXCore::Core::InternalThreadState* Thread, bool NewCodeBuffer = true) = 0;
  FEX_DEFAULT_VISIBILITY virtual void InvalidateCodeBuffersCodeRange(uint64_t Start, uint64_t Length) = 0;
  // SMC v3 (FEX_SMCSOFTINVALIDATE): like InvalidateCodeBuffersCodeRange, but
  // retains the compiled code and its guest-content hash so that a later
  // dispatch can revalidate and relink it instead of recompiling. See
  // FEXCore/Source/Interface/Core/SMCSoftInvalidate.h.
  FEX_DEFAULT_VISIBILITY virtual void SoftInvalidateCodeBuffersCodeRange(uint64_t Start, uint64_t Length) = 0;
  FEX_DEFAULT_VISIBILITY virtual void
  InvalidateThreadCachedCodeRange(FEXCore::Core::InternalThreadState* Thread, uint64_t Start, uint64_t Length) = 0;

  /**
   * @brief FEX_SMCLAZYSCRUB: make this thread's next dispatch take the lookup
   *        slow path, and record that it owes a lazy-SMC drain.
   *
   * Called from the SMC write-fault signal handler, on the faulting thread and
   * only for that thread, when FEX_SMCLAZYINVAL defers the invalidation.  It
   * zeroes the thread's L1 block-lookup table and sets a per-thread flag that
   * the lookup slow path consumes (draining the deferred invalidations before
   * it consults the shared L2/L3 caches).  That pair is what makes lazy
   * invalidation sound for same-thread self-modifying code.
   *
   * Takes no lock and issues no allocation; safe from a signal handler.  See
   * Source/Tools/LinuxEmulation/LinuxSyscalls/SMCLazyInvalidate.h.
   */
  FEX_DEFAULT_VISIBILITY virtual void ScrubThreadLookupCacheForLazySMC(FEXCore::Core::InternalThreadState* Thread) = 0;

  /**
   * @brief FEX_SMCLAZYCROSSPOKE: record a pending lazy-SMC drain debt on a
   * thread that is NOT the caller, without touching its lookup caches.
   *
   * The caller pairs this with an mprotect(PROT_NONE) of that thread's
   * InterruptFaultPage: the flag is what SettleLazySMCDrainIfPending consumes
   * once the fault-page poke at the thread's next block entry traps. Set the
   * flag BEFORE the mprotect so a thread that races the mprotect still owes
   * (and settles) the debt at its next ExitFunctionLink/CompileBlock.
   *
   * A single relaxed store; safe from a signal handler and safe to run against
   * a thread executing concurrently.
   */
  FEX_DEFAULT_VISIBILITY virtual void ArmLazySMCDrainPending(FEXCore::Core::InternalThreadState* Thread) = 0;

  /**
   * @brief FEX_SMCLAZYLINK: consume this thread's pending lazy-SMC drain debt,
   * if any, and run the drain. Called from the frontend's InterruptFaultPage
   * SIGSEGV branch — with block linking live under lazy invalidation, the
   * fault page is the only trap a linked chain cannot skip, so the drain must
   * be settled here before translated code resumes. Takes the same locks the
   * ExitFunctionLink drain does; only call at a block-entry fault boundary.
   */
  FEX_DEFAULT_VISIBILITY virtual void SettleLazySMCDrainIfPending(FEXCore::Core::InternalThreadState* Thread) = 0;
  FEX_DEFAULT_VISIBILITY virtual FEXCore::Utils::WritePriorityMutex::Mutex& GetCodeInvalidationMutex() = 0;

  FEX_DEFAULT_VISIBILITY virtual void
  ConfigureAOTGen(FEXCore::Core::InternalThreadState* Thread, fextl::set<uint64_t>* ExternalBranches, uint64_t SectionMaxAddress) = 0;

  /**
   * @brief Checks if a PC is inside any code buffer used by the thread's JIT.
   *
   * @param Thread Which thread's code buffers to check inside of.
   * @param Address The PC to check against.
   *
   * @return true if PC is inside the thread's code buffers.
   */
  FEX_DEFAULT_VISIBILITY virtual bool IsAddressInCodeBuffer(FEXCore::Core::InternalThreadState* Thread, uintptr_t Address) const = 0;

  /**
   * @brief SMC store backpatching (FEX_SMCSTOREBACKPATCH, ppc64le): carve a
   *        chunk of scratch space out of the JIT's own code buffer.
   *
   * The ppc64le backpatcher needs executable memory within the reach of a
   * PowerISA `b` (+-32MiB) from a host PC that lives inside a CodeBuffer.
   * Independent mmap()s cannot satisfy that: the JIT code buffer is a single
   * large RWX mapping and any address hint inside it is ignored by the kernel,
   * which then returns memory far outside branch reach. The only memory
   * reliably near JIT code is the code buffer itself, so hand out its free
   * tail -- the same bytes and the same cursor that block emission advances.
   *
   * Carving a gap is invisible to the emitters: every compile re-bases its
   * cursor from the shared write offset, so a hole simply becomes bytes no
   * block occupies.
   *
   * LOCKING: this is callable from a SIGSEGV handler. It NEVER blocks -- it
   * try-locks the code buffer write mutex and refuses on contention, and it
   * refuses outright if the calling thread already owns that (non-recursive)
   * mutex. It also never rotates or allocates a code buffer.
   *
   * @param Thread The faulting thread.
   * @param Bytes Size of the requested chunk.
   * @param Alignment Power-of-two alignment for the returned pointer.
   * @param NearHostPC Host PC the chunk must be reachable from.
   * @param MaxDelta Maximum |chunk - NearHostPC| in bytes, applied to both ends
   *        of the chunk. Zero disables the check.
   *
   * @return The carved chunk, or a JITAuxAllocation with a null Ptr if the
   *         request could not be served. Nothing is modified on failure.
   */
  FEX_DEFAULT_VISIBILITY virtual JITAuxAllocation AllocateJITAuxMemory(FEXCore::Core::InternalThreadState* Thread, size_t Bytes,
                                                                       size_t Alignment, uint64_t NearHostPC, uint64_t MaxDelta) = 0;

  /**
   * @brief Monotonic id of the code buffer new code is currently emitted into.
   *
   * Bumped every time a new CodeBuffer is allocated, i.e. every time previously
   * handed-out JITAuxAllocations may be freed underneath their holder. Callers
   * that cache anything derived from a code buffer address must drop that cache
   * when this changes.
   */
  FEX_DEFAULT_VISIBILITY virtual uint64_t GetJITCodeBufferGeneration() const = 0;
  // SMC store-emulation support: true if [Start, Start+Length) of guest
  // address space intersects any compiled block's guest bytes for this
  // thread's (shared) lookup cache.
  FEX_DEFAULT_VISIBILITY virtual bool GuestRangeOverlapsCompiledCode(FEXCore::Core::InternalThreadState* Thread, uint64_t Start, uint64_t Length) = 0;

  /**
   * @brief SMCChecks=icache: can the SMC code-granule bitmap PROVE that no
   *        translation anywhere in this process covers [Start, Start+Length)?
   *
   * Lock-free and allowed false negatives ("not provably clear" when in fact
   * clear) but never a false positive. Every live CodeBuffer is consulted, not
   * just the calling thread's, because a buffer the thread has migrated off can
   * still hold a translation of these bytes for a thread that has not.
   */
  FEX_DEFAULT_VISIBILITY virtual bool GuestRangeProvablyHasNoCode(FEXCore::Core::InternalThreadState* Thread, uint64_t Start, uint64_t Length) = 0;

  /**
   * @brief SMCChecks=icache: erase only the translations whose decoded guest
   *        bytes overlap [Start, Start+Length), in every live CodeBuffer.
   *
   * MUST be called with the exclusive CodeInvalidationMutex held.
   */
  FEX_DEFAULT_VISIBILITY virtual void InvalidateCodeBuffersCodeRangePrecise(uint64_t Start, uint64_t Length) = 0;

  /**
   * @brief Informs the context if hardware TSO is supported.
   * Once hardware TSO is enabled, then TSO emulation through atomics is disabled and relies on the hardware.
   *
   * @param HardwareTSOSupported If the hardware supports the TSO memory model or not.
   */
  FEX_DEFAULT_VISIBILITY virtual void SetHardwareTSOSupport(bool HardwareTSOSupported) = 0;

  /**
   * @brief Enable exiting the JIT when HLT is hit.
   *
   * This is to workaround a bug in Wine's longjump function which breaks our unittests.
   *
   */
  FEX_DEFAULT_VISIBILITY virtual void EnableExitOnHLT() = 0;

  /**
   * @brief Adds a new Thunk trampoline handler
   *
   * @param Entrypoint The guest PC that the custom thunk trampoline IR handler will be installed at.
   * @param GuestThunkEntrypoint The thunk entrypoint that the IR handler will redirect to.
   */
  FEX_DEFAULT_VISIBILITY virtual void AddThunkTrampolineIRHandler(uintptr_t Entrypoint, uintptr_t GuestThunkEntrypoint) = 0;

  /**
   * @brief Hooks a guest libc memory routine, so that calls to it at or above the
   * MemRedirectThreshold are handed to the HOST routine instead of being translated.
   *
   * The hook is a PREFIX on the routine's own translation, not a replacement for it:
   * a call below the threshold falls through into the normal decode of the same
   * address, so both sides of the gate are the guest's own observable semantics.
   * No-op unless the MemRedirect config option is enabled.
   *
   * @param Entrypoint Guest address of the routine. Must be the routine itself --
   *        never an IFUNC symbol's value, which is the resolver, not the routine.
   * @param Kind Which routine this address is.
   */
  FEX_DEFAULT_VISIBILITY virtual void AddMemRedirect(uint64_t Entrypoint, MemRedirectKind Kind) = 0;

  /**
   * @brief Drops every mem-routine hook inside [Start, Start+Length).
   *
   * Must be called when guest memory holding hooked routines goes away, because a
   * hook is keyed by ADDRESS: if the range were later reused by unrelated code, a
   * surviving hook would gate that code and hand calls to the host's memcpy. That
   * is silent wrong code, so the hook has to die with its mapping.
   */
  FEX_DEFAULT_VISIBILITY virtual void RemoveMemRedirectRange(uint64_t Start, uint64_t Length) = 0;

  /**
   * @brief Adds additional per-instruction granularity TSO enable/disable information for the given range.
   *
   * @param ValidRanges The set of address ranges covered by this information
   * @param Instructions The set of instruction addresses within the given ranges for which TSO should be enabled
   */
  FEX_DEFAULT_VISIBILITY virtual void AddForceTSOInformation(const IntervalList<uint64_t>& ValidRanges, fextl::set<uint64_t>&& Instructions) = 0;

  FEX_DEFAULT_VISIBILITY virtual void RemoveForceTSOInformation(uint64_t Address, uint64_t Size) = 0;

  FEX_DEFAULT_VISIBILITY virtual void MarkMonoDetected() = 0;

  FEX_DEFAULT_VISIBILITY virtual void MarkMonoBackpatcherBlock(uint64_t BlockEntry) = 0;
private:
};
} // namespace FEXCore::Context
