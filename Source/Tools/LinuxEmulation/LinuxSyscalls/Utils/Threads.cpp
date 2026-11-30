// SPDX-License-Identifier: MIT
#include "LinuxSyscalls/Utils/Threads.h"
#include "LinuxSyscalls/HostOwnedRanges.h"
#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Core/Context.h>
#include <FEXCore/Utils/Allocator.h>
#include <FEXCore/Utils/LongJump.h>
#include <FEXCore/Utils/MathUtils.h>
#include <FEXCore/Utils/Threads.h>
#include <FEXCore/Utils/TypeDefines.h>

#include <algorithm>
#include <cstdlib>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

namespace FEX::LinuxEmulation::Threads {
namespace {
  // A stack object is STACK_SIZE bytes at the pointer handed out, with a
  // PROT_NONE guard of STACK_GUARD_SIZE directly below it.
  void* MapStackObject() {
    auto Mapping = FEXCore::Allocator::mmap(nullptr, STACK_GUARD_SIZE + STACK_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (Mapping == MAP_FAILED) {
      return nullptr;
    }
    auto Stack = reinterpret_cast<uint8_t*>(Mapping) + STACK_GUARD_SIZE;
    if (::mprotect(Stack, STACK_SIZE, PROT_READ | PROT_WRITE) != 0) {
      FEXCore::Allocator::munmap(Mapping, STACK_GUARD_SIZE + STACK_SIZE);
      return nullptr;
    }
    FEXCore::Allocator::VirtualName("POWERarmMem_Misc", Stack, STACK_SIZE);
    return Stack;
  }

  void UnmapStackObject(void* Ptr) {
    FEXCore::Allocator::munmap(reinterpret_cast<uint8_t*>(Ptr) - STACK_GUARD_SIZE, STACK_GUARD_SIZE + STACK_SIZE);
  }

  // The end of the mapping in /proc/self/maps that holds Address, or 0. Raw
  // reads into small fixed buffers: this runs at start-up, on the stack it is
  // measuring.
  uint64_t MappingEnd(uint64_t Address) {
    const int FD = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (FD == -1) {
      return 0;
    }
    char Buf[1024];
    // "<start>-<end> " is all a line needs to give; the rest is cut off.
    char Line[64];
    size_t LineLen = 0;
    uint64_t Result = 0;
    ssize_t Read;
    while (Result == 0 && (Read = ::read(FD, Buf, sizeof(Buf))) > 0) {
      for (ssize_t i = 0; i < Read && Result == 0; ++i) {
        if (Buf[i] != '\n') {
          if (LineLen + 1 < sizeof(Line)) {
            Line[LineLen++] = Buf[i];
          }
          continue;
        }
        Line[LineLen] = '\0';
        LineLen = 0;
        char* End = nullptr;
        const uint64_t Start = ::strtoull(Line, &End, 16);
        if (End && *End == '-') {
          const uint64_t Stop = ::strtoull(End + 1, nullptr, 16);
          if (Address >= Start && Address < Stop) {
            Result = Stop;
          }
        }
      }
    }
    ::close(FD);
    return Result;
  }
} // namespace

MainThreadStackRange ReserveMainThreadStack() {
  static const MainThreadStackRange Range = []() -> MainThreadStackRange {
    const uint64_t PageSize = FEXCore::HostPage::Size();
    const uint64_t SP = reinterpret_cast<uint64_t>(__builtin_frame_address(0));

    // Without /proc, the page above the stack pointer: the guard gap below
    // absorbs the difference.
    uint64_t Top = MappingEnd(SP);
    if (Top == 0) {
      Top = FEXCore::AlignUp(SP, PageSize);
    }

    // The kernel will not grow the stack past RLIMIT_STACK below its top.
    // Unlimited (or absurd) gets a fixed allowance; the guard turns anything
    // deeper into a fault.
    constexpr uint64_t MaxGrowth = 1ULL << 30;
    uint64_t Growth = MaxGrowth;
    struct rlimit Limit {};
    if (::getrlimit(RLIMIT_STACK, &Limit) == 0 && Limit.rlim_cur != RLIM_INFINITY) {
      Growth = std::min<uint64_t>(FEXCore::AlignUp(Limit.rlim_cur, PageSize), MaxGrowth);
    }
    // The kernel's default stack_guard_gap: 16 MiB on a 64K-page host.
    const uint64_t Guard = 256 * PageSize;

    MainThreadStackRange R {};
    R.Top = Top;
    R.GrowthLimit = Top > Growth ? Top - Growth : 0;
    R.GuardBase = R.GrowthLimit > Guard ? R.GrowthLimit - Guard : 0;
    if (R.GuardBase == 0) {
      return R;
    }

    // Neither MAP_GROWSDOWN nor accessible, so the kernel lets the stack grow
    // right up to it and a host frame that reaches it faults. Nothing else
    // would stop one: Linux keeps its stack guard gap only below an accessible
    // neighbour that is not itself MAP_GROWSDOWN, and the guest stack is
    // MAP_GROWSDOWN.
    auto Mapping = ::mmap(reinterpret_cast<void*>(R.GuardBase), Guard, PROT_NONE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | FEX::HLE::FEX_MAP_FIXED_NOREPLACE, -1, 0);
    if (Mapping == reinterpret_cast<void*>(R.GuardBase)) {
      FEXCore::Allocator::VirtualName("POWERarm host stack guard", Mapping, Guard);
    } else if (Mapping != MAP_FAILED) {
      // A kernel without MAP_FIXED_NOREPLACE took it as a hint.
      ::munmap(Mapping, Guard);
    }
    // The guard and the growth range are host memory: a guest MAP_FIXED there
    // would put guest memory back in the stack's way.
    FEX::HLE::HostOwnedRanges::Add(R.GuardBase, R.Top - R.GuardBase);
    return R;
  }();
  return Range;
}

void* StackTracker::AllocateStackObject() {
  std::lock_guard lk {DeadStackPoolMutex};
  // Keep the first item in the stack pool
  void* Ptr {};

  for (auto it = DeadStackPool.begin(); it != DeadStackPool.end();) {
    auto Ready = std::atomic_ref<bool>(it->ReadyToBeReaped);
    bool ReadyToBeReaped = Ready.load();
    if (Ptr == nullptr && ReadyToBeReaped) {
      Ptr = it->Ptr;
      it = DeadStackPool.erase(it);
      continue;
    }

    if (ReadyToBeReaped) {
      UnmapStackObject(it->Ptr);
      it = DeadStackPool.erase(it);
      continue;
    }

    ++it;
  }

  if (Ptr == nullptr) {
    Ptr = MapStackObject();
  }

  return Ptr;
}

bool* StackTracker::AddStackToDeadPool(void* Ptr) {
  std::lock_guard lk {DeadStackPoolMutex};
  auto& it = DeadStackPool.emplace_back(DeadStackPoolItem {Ptr, FEX::LinuxEmulation::Threads::STACK_SIZE, false});
  return &it.ReadyToBeReaped;
}

void StackTracker::AddStackToLivePool(void* Ptr) {
  std::lock_guard lk {LiveStackPoolMutex};
  LiveStackPool.emplace_back(StackPoolItem {Ptr, FEX::LinuxEmulation::Threads::STACK_SIZE});
}

void StackTracker::RemoveStackFromLivePool(void* Ptr) {
  std::lock_guard lk {LiveStackPoolMutex};
  for (auto it = LiveStackPool.begin(); it != LiveStackPool.end(); ++it) {
    if (it->Ptr == Ptr) {
      LiveStackPool.erase(it);
      return;
    }
  }
}

void StackTracker::CleanupAfterFork_PThread() {
  // We don't need to pull the mutex here
  // After a fork we are the only thread running
  // Just need to make sure not to delete our own stack
  uintptr_t StackLocation = reinterpret_cast<uintptr_t>(alloca(0));

  auto ClearStackPool = [StackLocation](auto& StackPool) {
    for (auto it = StackPool.begin(); it != StackPool.end();) {
      auto& Item = *it;
      uintptr_t ItemStack = reinterpret_cast<uintptr_t>(Item.Ptr);
      if (ItemStack <= StackLocation && (ItemStack + Item.Size) > StackLocation) {
        // This is our stack item, skip it
        ++it;
      } else {
        // Untracked stack. Clean it up
        UnmapStackObject(Item.Ptr);
        it = StackPool.erase(it);
      }
    }
  };

  // Clear both dead stacks and live stacks
  ClearStackPool(DeadStackPool);
  ClearStackPool(LiveStackPool);

  LogMan::Throw::AFmt((DeadStackPool.size() + LiveStackPool.size()) <= 1, "After fork we should only have zero or one tracked stacks!");
}

void StackTracker::Shutdown() {
  std::lock_guard lk {DeadStackPoolMutex};
  std::lock_guard lk2 {LiveStackPoolMutex};
  // Erase all the dead stack pools
  for (auto& Item : DeadStackPool) {
    UnmapStackObject(Item.Ptr);
  }

  // Now clean up any that are considered to still be live
  // We are in shutdown phase, everything in the process is dead
  for (auto& Item : LiveStackPool) {
    UnmapStackObject(Item.Ptr);
  }

  DeadStackPool.clear();
  LiveStackPool.clear();
}

void StackTracker::DeallocateStackObjectImmediately(void* Ptr) {
  if (Ptr) {
    RemoveStackFromLivePool(Ptr);
    auto ReadyToBeReaped = AddStackToDeadPool(Ptr);
    *ReadyToBeReaped = true;
  }
}

[[noreturn]]
void StackTracker::DeallocateStackObjectAndExit(void* Ptr, int Status) {
  bool* ReadyToBeReaped = nullptr;
  if (Ptr) {
    RemoveStackFromLivePool(Ptr);
    ReadyToBeReaped = AddStackToDeadPool(Ptr);
  }

  // Release this thread's rpmalloc heap back to the global pool before
  // publishing ReadyToBeReaped: raw SYS_exit below skips pthread_key
  // destructors, and once ReadyToBeReaped is set our stack may be unmapped.
  FEXCore::Allocator::FinalizeThread();

  if (ReadyToBeReaped) {
    std::atomic_ref<bool>(*ReadyToBeReaped).store(true, std::memory_order_release);
  }

#ifdef ARCHITECTURE_arm64
  __asm volatile("mov x8, %[SyscallNum];"
                 "mov w0, %w[Result];"
                 "svc #0;" ::[SyscallNum] "i"(SYSCALL_DEF(exit)),
                 [Result] "r"(Status)
                 : "memory", "x0", "x8");
#elif defined(ARCHITECTURE_ppc64le)
  __asm volatile("li %%r0, %[SyscallNum];"
                 "mr %%r3, %[Result];"
                 "sc;" ::[SyscallNum] "i"(SYSCALL_DEF(exit)),
                 [Result] "r"(Status)
                 : "memory", "r0", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "r12", "cr0");
#else
  __asm volatile("mov %[Result], %%edi;"
                 "syscall;" ::"a"(SYSCALL_DEF(exit)),
                 [Result] "r"(Status)
                 : "memory", "rdi");
#endif
  FEX_UNREACHABLE;
}

#ifdef ARCHITECTURE_arm64
__attribute__((naked)) void StackPivotAndCall(void* Arg, FEXCore::Threads::ThreadFunc Func, uint64_t StackPivot) {
  // x0: Arg
  // x1: Function to call
  // x2: StackPivot
  __asm volatile(R"(
    // Stack pivot.
    mov x3, sp;
    mov sp, x2;

    // Store stack storage location on to current stack
    stp x3, lr, [sp, -16]!;

    // x0 already has argument to pass.
    blr x1

    // Reload stack storage location
    ldp x2, lr, [sp], 16;

    // Stack pivot back
    mov sp, x2;

    ret;
    )" ::
                   : "memory");
}
#elif defined(ARCHITECTURE_ppc64le)
__attribute__((naked)) void StackPivotAndCall(void* Arg, FEXCore::Threads::ThreadFunc Func, uint64_t StackPivot) {
  // r3: Arg
  // r4: Function to call
  // r5: StackPivot
  __asm volatile(
    // ELFv2 ABI mandates caller linkage area (32 bytes) + parameter save area
    // (64 bytes for r3..r10) = 96 bytes minimum, aligned to 16 bytes.
    // Allocate 128 bytes so callee parameter spills do not exceed the stack mapping.
    // The return address is stored in caller's LR save slot at 16(r1) before pivoting,
    // ensuring stack unwinders (gdb, libgcc) can traverse back to the host caller.
    "mflr  %%r6\n\t"
    "std   %%r6, 16(%%r1)\n\t"       // save return address in caller's LR slot
    ".cfi_offset 65, 16\n\t"
    "mr    %%r7, %%r1\n\t"           // save original SP
    ".cfi_def_cfa 7, 0\n\t"
    "mr    %%r1, %%r5\n\t"           // pivot to new stack
    "stdu  %%r7, -128(%%r1)\n\t"     // back-chain at 0; 128-byte ELFv2 frame
    "std   %%r2, 24(%%r1)\n\t"       // preserve TOC across bctrl
    "mr    %%r12, %%r4\n\t"          // ELFv2 global-entry: r12 = func addr
    "mtctr %%r4\n\t"
    "bctrl\n\t"
    "ld    %%r2, 24(%%r1)\n\t"       // restore TOC
    "ld    %%r1,  0(%%r1)\n\t"       // restore original SP
    ".cfi_def_cfa 1, 0\n\t"
    "ld    %%r6, 16(%%r1)\n\t"       // reload return address from caller's LR slot
    ".cfi_restore 65\n\t"
    "mtlr  %%r6\n\t"
    "blr"
    ::
    : "memory", "r6", "r7", "r12");
}
#else
__attribute__((naked)) void StackPivotAndCall(void* Arg, FEXCore::Threads::ThreadFunc Func, uint64_t StackPivot) {
  // rdi: Arg
  // rsi: Function to call
  // rdx: StackPivot
  __asm volatile(R"(
    // Copy original stack in to RSP.
    movq %%rsp, %%rcx;

    // Store original stack on new stack
    pushq %%rcx;

    // Store stack pivot on new stack.
    pushq %%rdx;

    // rdi already contains function argument.
    callq *%%rsi;

    // Restore original stack
    popq %%rsp;

    ret;

    )" ::
                   : "memory");
}
#endif
namespace PThreads {
  void* InitializeThread(void* Ptr);

  class PThread final : public FEXCore::Threads::Thread {
  public:
    PThread(StackTracker* STracker, FEXCore::Threads::ThreadFunc Func, void* Arg)
      : STracker {STracker}
      , UserFunc {Func}
      , UserArg {Arg} {
      pthread_attr_t Attr {};
      Stack = STracker->AllocateStackObject();
      // pthreads allocates its dtv region behind our back and there is nothing we can do about it.
      FEXCore::Allocator::YesIKnowImNotSupposedToUseTheGlibcAllocator glibc;
      STracker->AddStackToLivePool(Stack);
      pthread_attr_init(&Attr);
      // Allocate a minimum size stack through pthreads, then stack pivot to FEX's allocated stack.
      // This is required due to a race condition with pthread's DTV/TLS regions when a stack is reused before pthreads deletes that thread's
      // DTV/TLS regions.
      // This can be seen as a crash when running Steam fairly easily, but is very confusing when debugging.
      // The cause of this race condition is from glibc associating a DTV/TLS region with a stack region until the kernel clears the
      // `set_tid_address` address construct. If the stack is reused before the address is set to zero, then glibc won't initialize the new thread's
      // DTV/TLS region, resulting in TLS usage crashing.
      // FEX-PPC64LE 2026-05-16: bumped from PTHREAD_STACK_MIN (16KB) to 128KB.
      // PTHREAD_STACK_MIN leaves no margin for the JIT's stack traffic during
      // the brief window before the stack-pivot to FEX's 8MB stack completes:
      // every ABI call out of JIT code pushes a PushDynamicRegs frame of
      // x64::kDynRegSaveSize / x32::kDynRegSaveSize bytes (ArchHelpers/
      // PPC64Emitter.h) on top of whatever mini-frame the callsite already
      // reserved, plus red-zone scratch below SP (e.g. LoadPermCtrl -16).
      // Read the constants; do not quote a number here — the frame size is a
      // function of the register pools and has already gone stale once.
      // 128KB is a fail-safe margin; the small allocation is freed once we
      // pivot, so the long-term footprint is unchanged. See
      // feedback_macro_strategy_2026-05-16 for the bug-class context.
      pthread_attr_setstacksize(&Attr, 128 * 1024);
      pthread_create(&Thread, &Attr, InitializeThread, this);
      pthread_attr_destroy(&Attr);
    }

    bool joinable() override {
      pthread_attr_t Attr {};
      if (pthread_getattr_np(Thread, &Attr) == 0) {
        int AttachState {};
        if (pthread_attr_getdetachstate(&Attr, &AttachState) == 0) {
          if (AttachState == PTHREAD_CREATE_JOINABLE) {
            pthread_attr_destroy(&Attr);
            return true;
          }
        }
        pthread_attr_destroy(&Attr);
      }
      return false;
    }

    bool join(void** ret) override {
      return pthread_join(Thread, ret) == 0;
    }

    bool detach() override {
      return pthread_detach(Thread) == 0;
    }

    bool IsSelf() override {
      auto self = pthread_self();
      return self == Thread;
    }

    FEXCore::Threads::ThreadFunc GetUserFunc() const {
      return UserFunc;
    }

    void* GetUserArg() const {
      return UserArg;
    }

    void* GetPivotStack() const {
      return Stack;
    }

    StackTracker* GetStackTracker() const {
      return STracker;
    }

    void SetupLongJump(FEXCore::UncheckedLongJump::JumpBuf* exit_resolver) {
      _exit_resolver = exit_resolver;
    }

    [[noreturn]]
    void LongJumpExit(FEX::HLE::ThreadStateObject* ThreadObject, uint32_t Status) {
      this->Status = Status;
      this->ThreadObject = ThreadObject;
      FEXCore::UncheckedLongJump::LongJump(*_exit_resolver, 1);
      FEX_UNREACHABLE;
    }

    uint32_t GetStatus() const {
      return Status;
    }

    FEX::HLE::ThreadStateObject* GetThreadObject() const {
      return ThreadObject;
    }

  private:
    pthread_t Thread;
    StackTracker* STracker;
    FEXCore::Threads::ThreadFunc UserFunc;
    void* UserArg;
    void* Stack {};

    // Use FEXCore's UncheckedLongJump to avoid fortification checks.
    // This avoids a false positive since glibc does not understand stack pivots.
    FEXCore::UncheckedLongJump::JumpBuf* _exit_resolver {};
    FEX::HLE::ThreadStateObject* ThreadObject {};
    uint32_t Status {};
  };

  void* InitializeThread(void* Ptr) {
    void* StackBase {};
    StackTracker* STracker {};
    PThread* Thread {reinterpret_cast<PThread*>(Ptr)};
    StackBase = Thread->GetPivotStack();
    STracker = Thread->GetStackTracker();
    FEXCore::UncheckedLongJump::JumpBuf exit_resolver {};

    bool LongJumpExit {};

    if (FEXCore::UncheckedLongJump::SetJump(exit_resolver) == 0) {
      Thread->SetupLongJump(&exit_resolver);
      // Run the user function.
      // `Thread` object is dead after this function returns.
      StackPivotAndCall(Thread->GetUserArg(), Thread->GetUserFunc(),
                        reinterpret_cast<uint64_t>(StackBase) + FEX::LinuxEmulation::Threads::STACK_SIZE);
    } else {
      LongJumpExit = true;
    }

    const auto Status = Thread->GetStatus();
    auto ThreadObject = Thread->GetThreadObject();
    // TLS/DTV teardown is something FEX can't control. Disable glibc checking when we leave a pthread.
    FEXCore::Allocator::YesIKnowImNotSupposedToUseTheGlibcAllocator::HardDisable();

    // Detach to ensure thread teardown occurs.
    Thread->detach();

    if (LongJumpExit) {
      // We have ownership of the thread object. Make sure to clean it up to prevent memory leaks.
      FEX::HLE::_SyscallHandler->TM.DestroyThread(ThreadObject, true);
      if (Status == 0) {
        // If status is zero then we can safely deallocate this thread's pivot stack (Which is no longer used).
        STracker->DeallocateStackObjectImmediately(StackBase);
        StackBase = nullptr;
      }
    }

    if (!LongJumpExit || Status != 0) {
      // If we didn't have a long jump exit (So not a pthread thread) OR status wasn't zero then we need to terminate locally.
      // There is an api limitation in glibc/pthreads where a function's return value is ignored and not passed to SYS_exit.
      // In or to match error condition thread exits, we must call SYS_exit ourselves in this case.
      //
      // This is a memory leak if this is a pthread based thread! We can't work around this.
      // - Leaks 128KB PTHREAD_STACK_MIN
      // - Leaks some glibc internal dtv tracking data.
      STracker->DeallocateStackObjectAndExit(StackBase, Status);
      FEX_UNREACHABLE;
    }

    // Give control back to pthreads.
    // This is required so glibc puts this thread's stack back in the stack cache, preventing a memory leak.
    // We can't use pthread_exit since that requires libgcc_s.so unwinder support which might not be available.
    // We are /expecting/ pthreads to return this status to the _exit syscall.
    FEXCore::Allocator::FinalizeThread();
    return (void*)(uint64_t)Status;
  }

  StackTracker* STracker {};

  fextl::unique_ptr<FEXCore::Threads::Thread> CreateThread_PThread(FEXCore::Threads::ThreadFunc Func, void* Arg) {
    return fextl::make_unique<PThread>(STracker, Func, Arg);
  }

  void CleanupAfterFork_PThread() {
    STracker->CleanupAfterFork_PThread();
  }

}; // namespace PThreads

fextl::unique_ptr<StackTracker> SetupThreadHandlers() {
  FEXCore::Threads::Pointers Ptrs = {
    .CreateThread = PThreads::CreateThread_PThread,
    .CleanupAfterFork = PThreads::CleanupAfterFork_PThread,
  };

  FEXCore::Threads::Thread::SetInternalPointers(Ptrs);

  PThreads::STracker = new StackTracker();
  return fextl::unique_ptr<StackTracker>(PThreads::STracker);
}

void* AllocateStackObject() {
  return PThreads::STracker->AllocateStackObject();
}

[[noreturn]]
void DeallocateStackObjectAndExit(void* Ptr, int Status) {
  PThreads::STracker->DeallocateStackObjectAndExit(Ptr, Status);
  FEX_UNREACHABLE;
}

[[noreturn]]
void LongjumpDeallocateAndExit(FEX::HLE::ThreadStateObject* ThreadObject, int Status) {
  auto ThreadObject_P = reinterpret_cast<PThreads::PThread*>(ThreadObject->ExecutionThread.get());
  ThreadObject_P->LongJumpExit(ThreadObject, Status);
  FEX_UNREACHABLE;
}

void* GetStackBase(FEXCore::Threads::Thread* ThreadObject) {
  auto ThreadObject_P = reinterpret_cast<PThreads::PThread*>(ThreadObject);
  return ThreadObject_P->GetPivotStack();
}

void Shutdown(fextl::unique_ptr<StackTracker> STracker) {
  STracker->Shutdown();
  STracker.reset();
  PThreads::STracker = nullptr;
}
} // namespace FEX::LinuxEmulation::Threads
