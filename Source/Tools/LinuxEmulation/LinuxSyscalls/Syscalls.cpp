// SPDX-License-Identifier: MIT
/*
$info$
category: LinuxSyscalls ~ Linux syscall emulation, marshaling and passthrough
tags: LinuxSyscalls|common
desc: Glue logic, brk allocations
$end_info$
*/

#include "CodeLoader.h"

#include "FEXHeaderUtils/StringArgumentParser.h"
#include "Linux/Utils/ELFContainer.h"
#include "Linux/Utils/ELFParser.h"

#include "LinuxSyscalls/LinuxAllocator.h"
#include "LinuxSyscalls/SignalDelegator.h"
#include "LinuxSyscalls/SMCStoreBackpatch.h"
#include "LinuxSyscalls/Arm64/ABITranslation.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/Syscalls/Thread.h"
#include "LinuxSyscalls/ThreadCensus.h"
#include "LinuxSyscalls/Utils/Threads.h"
#include "LinuxSyscalls/Arm64/Syscalls.h"
#include "Thunks.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/Allocator.h>
#include <FEXCore/Utils/SignalScopeGuards.h>
#include <FEXCore/Utils/CompilerDefs.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/MathUtils.h>
#include <FEXCore/Utils/TypeDefines.h>
#include <FEXCore/Utils/FileLoading.h>
#include <FEXCore/fextl/fmt.h>
#include <FEXCore/fextl/sstream.h>
#include <FEXCore/fextl/string.h>
#include <FEXCore/fextl/vector.h>
#include <FEXHeaderUtils/Filesystem.h>
#include <FEXHeaderUtils/Syscalls.h>

#include <algorithm>
#include <alloca.h>
#include <atomic>
#include <charconv>
#include <functional>
#include <linux/audit.h>
#include <linux/capability.h>
#include <linux/seccomp.h>
#include <memory>
#include <regex>
#include <sched.h>
#include <span>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string.h>
#include <signal.h>
#include <system_error>
#include <syscall.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <fcntl.h>

namespace FEX::HLE {
class SignalDelegator;
SyscallHandler* _SyscallHandler {};

namespace HardwareTSO {
  std::atomic<bool> Live {false};
  std::atomic<bool> Revoked {false};
  bool Strict = false;

  bool OnRangeRefusedSAO(const char* Site, const void* Addr, size_t Length, int fd) {
    // A character device's driver may override the page cache-control
    // attribute and drop SAO; x86 gives no TSO guarantee for WC memory, so
    // that refusal is legitimate. Anything else is ordinary guest memory
    // running with neither hardware ordering nor emitted barriers.
    bool DeviceMapping = false;
    if (fd >= 0) {
      struct stat Buf;
      if (::fstat(fd, &Buf) == 0 && (S_ISCHR(Buf.st_mode) || S_ISBLK(Buf.st_mode))) {
        DeviceMapping = true;
      }
    }

    fprintf(stderr, "POWERarm: HWTSO: %s(addr=%p len=%zx fd=%d) refused PROT_SAO; %s — this range is not hardware-TSO%s\n", Site, Addr, Length,
            fd, "mapped WITHOUT it", DeviceMapping ? " (device mapping: expected, x86 makes no TSO promise for WC memory)" : "");

    if (DeviceMapping) {
      return false;
    }

    if (Strict) {
      ERROR_AND_DIE_FMT(
        "POWERARM_HWTSO_STRICT: {}(addr={}, len={:#x}) refused PROT_SAO on ORDINARY memory. "
        "Without POWERARM_HWTSO_STRICT this would have revoked hardware TSO and carried on with emitted "
        "barriers; the abort is here so the refusing range can be identified.",
        Site, Addr, Length);
    }

    // True only while hardware TSO is still live, so a second ordinary-memory
    // refusal after the downgrade warns and does nothing else. In practice
    // there is no second refusal: with Live false ApplyGuestProt is the
    // identity, HostProt == prot, and no site even attempts an SAO mapping. The
    // check is here because this and the revocation are not otherwise
    // serialised against each other.
    return Live.load(std::memory_order_acquire);
  }

  bool ProbeAndEnable() {
    // Acceptance is meaningful on powerpc: arch_validate_prot explicitly
    // rejects PROT_SAO when the CPU/MMU cannot honor it (radix, missing
    // CPU_FTR_SAO), so a successful SAO mapping implies SAO semantics.
    // Ordering itself was proven separately (notes/tools/sao_litmus.c).
    void* Probe =
      ::mmap(nullptr, FEXCore::HostPage::Size(), PROT_READ | PROT_WRITE | PROT_SAO_BIT, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (Probe == MAP_FAILED) {
      fprintf(stderr,
              "POWERarm: POWERARM_HWTSO requested but this kernel/CPU rejected PROT_SAO (errno=%d). "
              "Falling back to atomic/barrier TSO emulation.\n",
              errno);
      return false;
    }
    // Touch the page so a pathological accept-then-fault setup dies here, at
    // startup, instead of inside the guest.
    *static_cast<volatile uint32_t*>(Probe) = 1;
    ::munmap(Probe, FEXCore::HostPage::Size());
    // The only true-store. Release-ordered so the mapping choke points, which
    // acquire-load it, cannot see Live true before Strict is initialised below.
    // (There is no concurrency here yet — this runs before the syscall handler
    // and before any guest thread — but Live is a cross-thread flag from this
    // point on and is written consistently.)
    Live.store(true, std::memory_order_release);
    {
      const char* StrictEnv = getenv("FEX_HWTSO_STRICT");
      Strict = StrictEnv && StrictEnv[0] == '1';
      if (Strict) {
        fprintf(stderr, "POWERarm: HWTSO_STRICT: a refused-SAO range on ordinary memory will abort instead of revoking.\n");
      }
    }
    return true;
  }
} // namespace HardwareTSO

// FEX_HWTSO revocation. Reached only from GuestMmap / GuestMprotect /
// GuestShmat, when HardwareTSO::OnRangeRefusedSAO reported a refusal on
// ordinary (non-device) memory.
//
// WHY THIS IS SOUND, AND WHY IT IS AN EXACT CLOSURE RATHER THAN A NARROWING.
// Under FEX_HWTSO the JIT emits no TSO barriers whatsoever; ordering is carried
// entirely by PROT_SAO on the guest's pages. A range the kernel refuses SAO for
// therefore has neither, which is the hole this closes by downgrading the whole
// process to emitted barriers. The closure is exact because of WHEN this runs:
//
//   * The refused range does not exist from the guest's point of view until the
//     syscall that produced it returns. No guest thread can hold a pointer into
//     it, so no barrier-free block anywhere can have accessed it.
//   * Every range that DOES already exist is still SAO and stays correctly
//     ordered for whatever barrier-free code is still in flight against it. So
//     the pre-existing translations remain sound for exactly as long as they
//     remain reachable.
//   * By the time this returns, every translation has been dropped from every
//     lookup path, so the first time any thread needs code again it recompiles
//     with barriers -- including for the newly refused range.
//
// THE QUIESCE PRIMITIVE is the exclusive CodeInvalidationMutex that
// ThreadManager::InvalidateGuestCodeRange takes, with the flag flip performed
// in its after-callback so that it lands inside that same critical section.
// That is the stop-the-world this codebase actually has for a guest thread:
// ContextImpl::CompileBlock and PPC64JITCore::ExitFunctionLink hold that mutex
// SHARED, so while it is held exclusively no thread is compiling or linking and
// none can start until it is released. Everything compiled from then on reads
// SupportsHardwareTSO == false.
//
// ThreadManager::Pause() is NOT usable here and must not be substituted for it:
//   * it asserts it is not called from an emulation thread, and we are one;
//   * WaitForIdle waits for IdleWaitRefCount == 0, a count this very thread
//     holds above zero;
//   * its quiesce is an asynchronous PC hijack (SignalDelegator's PauseHandler
//     runs from the host-handler list, ahead of and independent of the
//     deferred-signal machinery), so it will happily park a thread in the
//     middle of CompileBlock while that thread holds the shared
//     CodeInvalidationMutex. The write-lock acquisition below would then spin
//     for InvalidateGuestCodeRangeStealTimeoutSec and ERROR_AND_DIE. It would
//     equally park threads inside the allocator that this invalidation walk
//     itself allocates and frees from.
//
// What the mutex does not do is evict a thread from a block it has already
// entered; such a thread runs barrier-free until that block ends. Per the
// second bullet above that is harmless: every page it can reach is still SAO.
//
// One residual, named rather than hidden: a thread already inside a MULTIBLOCK
// unit when the invalidation runs is delinked at its next exit, but a unit
// whose internal backedge spins on a shared flag could observe the syscall's
// return value (published by another thread after this returns), load a
// pointer into the newly refused range, and access it barrier-free within that
// same unit. That needs the spin, the publish and the dereference all inside
// one pre-revocation compilation unit racing the refusing syscall — so this is
// a near-exact closure, not an exact one. Closing it fully needs the
// stop-the-world eviction the bullets above explain this codebase does not
// have.
//
// Pages that already carry SAO keep it. Stripping them would need a walk of
// every guest VMA reissuing mprotect with each one's own protection, from a
// syscall that is holding nothing, racing every other thread's mappings -- for
// a perf refund, not for correctness. It is not free to leave them (SAO caps
// store throughput at roughly 12.4 GB/s, measured 2026-08-13, and the process
// now pays that on top of the barriers it just started emitting), but a revoked
// process has already lost the feature's win and the walk is the riskier half.
//
// LOCK ORDER. The caller must have released VMATracking.Mutex first.
// InvalidateGuestCodeRange takes ThreadCreationMutex and then the exclusive
// CodeInvalidationMutex, and holding VMATracking across that inverts the order
// used everywhere else in the syscall layer (see the same rule spelled out in
// SyscallHandler::TrackMadvise). That is why OnRangeRefusedSAO only reports and
// the revocation happens at the tail of the syscall.
//
// Thread may be nullptr: GuestMmap is called without one during image load,
// before any guest thread exists. InvalidateGuestCodeRange ignores its
// CallingThread argument entirely and iterates the (then empty) thread list, so
// the call degenerates to setting the flags -- which is exactly right, because
// nothing has been compiled yet.
void SyscallHandler::RevokeHardwareTSO(FEXCore::Core::InternalThreadState* Thread, const char* Site, const void* Addr, size_t Length) {
  if (!HardwareTSO::Live.load(std::memory_order_acquire)) {
    return;
  }

  bool DidRevoke = false;
  // Start = 0, Length = ~0 is "every guest page": LookupCache::InvalidateRange
  // walks [0 >> 12, (0 + ~0ULL - 1) >> 12], which is every tracked code page in
  // every live code buffer, and the per-thread pass clears every L1/L2 and the
  // CallRet stacks. Compiled host code is deliberately left in the buffers --
  // threads currently executing inside a block must be able to finish it -- it
  // is only made unreachable from every lookup path, exactly as an SMC
  // invalidation leaves it.
  TM.InvalidateGuestCodeRange(Thread, 0, ~0ULL, [this, &DidRevoke](uint64_t, uint64_t) {
    // Runs with ThreadCreationMutex and the EXCLUSIVE CodeInvalidationMutex
    // held. Re-checked under that mutex so two threads refusing at once produce
    // exactly one downgrade; the loser has still done a redundant (harmless)
    // whole-cache invalidation.
    if (!HardwareTSO::Live.load(std::memory_order_relaxed)) {
      return;
    }
    HardwareTSO::Live.store(false, std::memory_order_release);
    HardwareTSO::Revoked.store(true, std::memory_order_release);
    CTX->SetHardwareTSOSupport(false);
    DidRevoke = true;
  });

  if (!DidRevoke) {
    return;
  }

  // stderr rather than LogMan: FEX logging is off by default, and this is a
  // silent multi-x performance change that the user must be able to see.
  fprintf(stderr,
          "POWERarm: HWTSO: REVOKED at %s(addr=%p len=%zx). Hardware TSO is off for the rest of this process: "
          "all compiled code was invalidated and every block from here on emits TSO barriers. "
          "Run with POWERARM_HWTSO_STRICT=1 to abort at the refusing range instead.\n",
          Site, Addr, Length);
}

// 2026-08-03 diagnostic: FEX_TRACE_CLONE=1 logs the guest-visible clone
// return value alongside child-thread bring-up, so we can correlate a
// crashing probe run's fault with the sequence of clone returns that
// preceded it.  Same async-signal-safe raw write() shape as
// FEX_TRACE_SIGNALS.  Cheap fast-path; no output when unset.
namespace CloneTrace {
static std::atomic<int> Fd {-2};
inline int Get() {
  int f = Fd.load(std::memory_order_acquire);
  if (f == -2) {
    if (getenv("FEX_TRACE_CLONE")) {
      f = ::open("/tmp/fex_clone_trace.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    } else {
      f = -1;
    }
    int expected = -2;
    if (!Fd.compare_exchange_strong(expected, f)) {
      if (f >= 0) ::close(f);
      f = Fd.load(std::memory_order_acquire);
    }
  }
  return f;
}
inline void Emit(const char* line, size_t n) {
  int f = Get();
  if (f < 0) return;
  ssize_t off = 0;
  while (off < static_cast<ssize_t>(n)) {
    ssize_t w = ::write(f, line + off, n - off);
    if (w <= 0) break;
    off += w;
  }
}
inline int Hex(char* dst, uint64_t v) {
  char tmp[18];
  int n = 0;
  if (v == 0) { tmp[n++] = '0'; }
  while (v) { int d = v & 0xf; tmp[n++] = (d < 10 ? '0' + d : 'a' + d - 10); v >>= 4; }
  int len = 0;
  dst[len++] = '0'; dst[len++] = 'x';
  while (n > 0) dst[len++] = tmp[--n];
  return len;
}
}  // namespace CloneTrace

static fextl::string GetShebangInterpFile(std::span<char> Data) {
  // File isn't large enough to even contain a shebang.
  if (Data.size() <= 2) {
    return {};
  }

  // Handle shebang files.
  if (Data[0] == '#' && Data[1] == '!') {
    fextl::string InterpreterLine {Data.begin() + 2, // strip off "#!" prefix
                                   std::find(Data.begin(), Data.end(), '\n')};
    fextl::vector<std::string_view> ShebangArguments = FHU::ParseArgumentsFromString(InterpreterLine);

    if (ShebangArguments.empty()) {
      return {};
    }

    // Executable argument
    fextl::string ShebangProgram(ShebangArguments[0]);

    // For absolute interpreter paths, prefer the emulated path (rootfs / thunk overlay,
    // with symlink resolution) and fall back to the host path if the interpreter is
    // present only there. This mirrors the execve pathname lookup in ExecveHandler.
    if (ShebangProgram[0] == '/') {
      auto Path = FEX::HLE::_SyscallHandler->FM.GetEmulatedPath(ShebangProgram.c_str(), true);
      if (!Path.empty() && FHU::Filesystem::Exists(Path)) {
        return Path;
      }
    }

    if (FHU::Filesystem::Exists(ShebangProgram)) {
      return ShebangProgram;
    }
  }

  return {};
}

static fextl::string GetShebangInterpFD(int FD) {
  // We don't know the state of the FD coming in since this might be a guest tracked FD.
  // Need to be extra careful here not to adjust file offsets and status flags.
  //
  // Can't use dup since that makes the FD have the same file description backing both FDs.

  // The maximum length of the shebang line is `#!` + 255 chars
  std::array<char, 257> Header;
  const auto ChunkSize = 257l;
  const auto ReadSize = pread(FD, Header.data(), ChunkSize, 0);

  return GetShebangInterpFile(std::span<char>(Header.data(), ReadSize));
}

static fextl::string GetShebangInterpFilename(const fextl::string& Filename) {
  // Open the Filename to determine if it is a shebang file.
  int FD = open(Filename.c_str(), O_RDONLY | O_CLOEXEC);
  if (FD == -1) {
    return {};
  }

  auto Interp = GetShebangInterpFD(FD);
  close(FD);
  return Interp;
}

namespace {
  // Raising a hard limit takes CAP_SYS_RESOURCE. Only asked when the guest
  // raises a hard limit held by GuestAddressSpaceLimit, which the host process
  // never saw lowered and so cannot judge itself.
  bool HasCapSysResource() {
    struct __user_cap_header_struct Header {
      .version = _LINUX_CAPABILITY_VERSION_3, .pid = 0,
    };
    struct __user_cap_data_struct Data[_LINUX_CAPABILITY_U32S_3] {};
    if (::syscall(SYS_capget, &Header, Data) != 0) {
      return false;
    }
    return Data[CAP_TO_INDEX(CAP_SYS_RESOURCE)].effective & CAP_TO_MASK(CAP_SYS_RESOURCE);
  }

  struct SpinGuard {
    std::atomic<bool>& Busy;
    explicit SpinGuard(std::atomic<bool>& Busy_)
      : Busy {Busy_} {
      while (Busy.exchange(true, std::memory_order_acquire)) {
      }
    }
    ~SpinGuard() {
      Busy.store(false, std::memory_order_release);
    }
  };
} // namespace

int SyscallHandler::GuestAddressSpaceLimit(const struct rlimit* New, struct rlimit* Old) {
  struct rlimit Host {};
  if (::getrlimit(RLIMIT_AS, &Host) != 0) {
    return -errno;
  }
  SpinGuard Lock {AddressSpaceLimitBusy};
  const struct rlimit Current = AddressSpaceLimitHeld ? HeldAddressSpaceLimit : Host;
  if (New) {
    if (New->rlim_cur > New->rlim_max) {
      return -EINVAL;
    }
    if (New->rlim_max > Current.rlim_max) {
      if (New->rlim_max > Host.rlim_max) {
        // Above the host's own hard limit: the host decides, and keeps the
        // raise, so the limit can be applied at execve.
        const struct rlimit Raise {Host.rlim_cur, New->rlim_max};
        if (::setrlimit(RLIMIT_AS, &Raise) != 0) {
          return -errno;
        }
        Host = Raise;
      } else if (!HasCapSysResource()) {
        return -EPERM;
      }
    }
  }
  if (Old) {
    *Old = Current;
  }
  if (New) {
    AddressSpaceLimitHeld = New->rlim_cur != Host.rlim_cur || New->rlim_max != Host.rlim_max;
    HeldAddressSpaceLimit = *New;
  }
  return 0;
}

SyscallHandler::HeldAddressSpaceLimitForExec SyscallHandler::ApplyHeldAddressSpaceLimit() {
  HeldAddressSpaceLimitForExec Result {};
  struct rlimit Limit {};
  {
    SpinGuard Lock {AddressSpaceLimitBusy};
    if (!AddressSpaceLimitHeld) {
      return Result;
    }
    Limit = HeldAddressSpaceLimit;
  }
  if (::getrlimit(RLIMIT_AS, &Result.Host) == 0 && ::setrlimit(RLIMIT_AS, &Limit) == 0) {
    Result.Applied = true;
  }
  return Result;
}

void SyscallHandler::RestoreAddressSpaceLimitAfterExec(const HeldAddressSpaceLimitForExec& Applied) {
  if (!Applied.Applied || ::setrlimit(RLIMIT_AS, &Applied.Host) == 0) {
    return;
  }
  // The guest lowered its hard limit, which cannot be raised back without
  // CAP_SYS_RESOURCE: the most this process can have is the soft limit at it.
  struct rlimit Now {};
  if (::getrlimit(RLIMIT_AS, &Now) == 0) {
    Now.rlim_cur = Now.rlim_max;
    ::setrlimit(RLIMIT_AS, &Now);
  }
}

uint64_t ExecveHandler(FEXCore::Core::CpuStateFrame* Frame, const char* pathname, char* const* argv, char* const* envp, ExecveAtArgs Args) {
  auto SyscallHandler = FEX::HLE::_SyscallHandler;
  Frame->Thread->CTX->FlushAndCloseCodeMap();

  fextl::string Filename {};

  fextl::string RootFS = SyscallHandler->RootFSPath();
  ELFLoader::ELFContainer::ELFType Type {};
  ELFLoader::ELFContainer::ELFType InterpreterType {};

  // AT_EMPTY_PATH is only used if the pathname is empty.
  const bool IsFDExec = (Args.flags & AT_EMPTY_PATH) && strlen(pathname) == 0;
  fextl::string FDExecEnv;
  fextl::string FDSeccompEnv;

  fextl::string ShebangInterpreter {};
  bool HostShellRedirected = false;

  const auto IsStandardShellPath = [](const char* p) -> bool {
    return strcmp(p, "/bin/sh") == 0 || strcmp(p, "/usr/bin/sh") == 0 ||
           strcmp(p, "/bin/bash") == 0 || strcmp(p, "/usr/bin/bash") == 0 ||
           strcmp(p, "/bin/zsh") == 0 || strcmp(p, "/usr/bin/zsh") == 0 ||
           strcmp(p, "/bin/fish") == 0 || strcmp(p, "/usr/bin/fish") == 0;
  };

  if (IsFDExec) {
    Type = ELFLoader::ELFContainer::GetELFType(Args.dirfd);

    ShebangInterpreter = GetShebangInterpFD(Args.dirfd);
  } else {
    // For absolute paths, check the rootfs first (if available)
    if (pathname[0] == '/') {
      // HostShell: route standard shells directly to the native host shell so
      // emulated agent harnesses and IDE terminals run native host commands
      // unless argv[1] explicitly names an absolute script present only in RootFS.
      const bool UseHostShell = [&]() {
        if (!SyscallHandler->HostShell() || !IsStandardShellPath(pathname)) {
          return false;
        }
        if (!FHU::Filesystem::Exists(pathname)) {
          return false;
        }
        if (argv && argv[0] && argv[1] && argv[1][0] == '/' && !FHU::Filesystem::Exists(argv[1])) {
          return false;
        }
        return true;
      }();

      if (UseHostShell) {
        Filename = pathname;
        HostShellRedirected = true;
      } else {
        // Deleted in the rootfs overlay: the guest must not reach a host copy.
        if (SyscallHandler->FM.IsOverlayHidden(pathname)) {
          return -ENOENT;
        }
        auto Path = SyscallHandler->FM.GetEmulatedPath(pathname, true);
        if (!Path.empty() && FHU::Filesystem::Exists(Path)) {
          Filename = std::move(Path);
        } else {
          Filename = pathname;
        }
      }
    } else {
      Filename = pathname;
    }

    // The kernel's order (do_open_execat): lookup errors (ENOENT, ENOTDIR,
    // ELOOP, ...), then EACCES for anything but a regular file or without
    // execute permission. Only after that does the format matter (ENOEXEC).
    struct stat ExecStat {};
    if (stat(Filename.c_str(), &ExecStat) == -1) {
      return -errno;
    }
    if (!S_ISREG(ExecStat.st_mode)) {
      return -EACCES;
    }
    if (faccessat(AT_FDCWD, Filename.c_str(), X_OK, AT_EACCESS) == -1) {
      return -errno;
    }

    int pid = getpid();

    char PidSelfPath[50];
    snprintf(PidSelfPath, 50, "/proc/%i/exe", pid);

    if (strcmp(pathname, "/proc/self/exe") == 0 || strcmp(pathname, "/proc/thread-self/exe") == 0 || strcmp(pathname, PidSelfPath) == 0) {
      Filename = SyscallHandler->Filename();
      if (!Filename.empty() && Filename[0] == '/') {
        auto Path = SyscallHandler->FM.GetEmulatedPath(Filename.c_str(), true);
        if (!Path.empty() && FHU::Filesystem::Exists(Path)) {
          Filename = std::move(Path);
        }
      }
    }

    Type = ELFLoader::ELFContainer::GetELFType(Filename);

    ShebangInterpreter = GetShebangInterpFilename(Filename);
  }

  const bool IsShebang = !ShebangInterpreter.empty();
  if (IsShebang) {
    InterpreterType = ELFLoader::ELFContainer::GetELFType(ShebangInterpreter);
  }

  if (!IsShebang && Type == ELFLoader::ELFContainer::ELFType::TYPE_NONE && !IsFDExec) {
    // A script whose interpreter can't be found: binfmt_script fails to open
    // the interpreter, which is ENOENT, not ENOEXEC.
    char Magic[2] {};
    int FD = open(Filename.c_str(), O_RDONLY | O_CLOEXEC);
    if (FD != -1) {
      const bool IsScript = pread(FD, Magic, sizeof(Magic), 0) == sizeof(Magic) && Magic[0] == '#' && Magic[1] == '!';
      close(FD);
      if (IsScript) {
        return -ENOENT;
      }
    }
  }

  if (!IsShebang && Type == ELFLoader::ELFContainer::ELFType::TYPE_NONE) {
    // If our interpeter doesn't support this file format AND ELF format is NONE then ENOEXEC
    // binfmt_misc could end up handling this case but we can't know that without parsing binfmt_misc ourselves
    // Return -ENOEXEC until proven otherwise
    return -ENOEXEC;
  }

  fextl::vector<const char*> EnvpArgs {};
  char* const* EnvpPtr = envp;
  bool FDExecCopy {};

  auto SeccompFD = SyscallHandler->SeccompEmulator.SerializeFilters(Frame);
  const auto HasSeccomp = SeccompFD.has_value() && *SeccompFD != -1;

  auto CloseSeccompFD = [&HasSeccomp, &SeccompFD]() {
    if (HasSeccomp) {
      close(*SeccompFD);
    }
  };

  auto CloseFDExecFD = [&FDExecCopy, &Args]() {
    if (FDExecCopy) {
      close(Args.dirfd);
    }
  };

  // If we don't have the interpreter installed we need to be extra careful for ENOEXEC
  // Reasoning is that if we try executing a file from FEXLoader then this process loses the ENOEXEC flag
  // Kernel does its own checks for file format support for this
  // We can only call execve directly if we both have an interpreter installed AND were ran with the interpreter
  // If the user ran FEX through FEXLoader then we must go down the emulated path
  uint64_t Result {};

  // In some cases the FD passed in to execveat needs to be copied.
  const bool NeedsFDCopy = [&]() {
    // No need for FD copy when not using FD.
    if (!IsFDExec) {
      return false;
    }

    if (SyscallHandler->IsHostKernelVersionAtLeast(999, 0, 0)) {
      // Older kernel versions have a bug with the combination of binfmt_misc and anonymous file FDs that set CLOEXEC.
      return false;
    }

    int Flags = fcntl(Args.dirfd, F_GETFD);
    if (!(Flags & FD_CLOEXEC)) {
      // No need for FD copy if FD_CLOEXEC isn't set.
      return false;
    }

    return true;
  }();

  // If the FEX interpreter is installed then just execve the ELF file
  // This will stay inside of our emulated environment since binfmt_misc will capture it
  const bool IsBinfmtCompatible = SyscallHandler->IsInterpreterInstalled() && !NeedsFDCopy &&
                                  Type == ELFLoader::ELFContainer::ELFType::TYPE_AARCH64;

  // We are trying to execute an ELF of a different architecture
  // We can't know if we can support this without architecture specific checks and binfmt_misc parsing
  // Just execve it and let the kernel handle the process
  const bool IsOtherELF = Type == ELFLoader::ELFContainer::ELFType::TYPE_OTHER_ELF;

  // Need to copy over envp variables if we are appending data.
  // Only situation in which an envp copy needs to occur is if we are doing an FD execveat and binfmt_misc can't handle it.
  // Additional tasks that require envp copying in the future:
  // - seccomp inheritance
  // - FEXServer FD inheritance (unshare(CLONE_NEWNET))
  // - FD_CLOEXEC set on FD on anonymous file FD.
  const bool NeedsEnvpCopy = (IsFDExec && !(IsBinfmtCompatible || IsOtherELF)) || HasSeccomp || NeedsFDCopy || HostShellRedirected;

  // We are trying to execute a shebang handled by a different architecture interpreter (e.g. /usr/bin/python from the host FS).
  // In this case we just defer to the kernel.
  const bool IsForeignShebang = (IsShebang && InterpreterType == ELFLoader::ELFContainer::ELFType::TYPE_OTHER_ELF);

  if (NeedsEnvpCopy) {
    if (envp) {
      auto OldEnvp = envp;
      while (*OldEnvp) {
        if (HostShellRedirected) {
          // Drop guest-only execution flags so nested AArch64 leaves launched
          // from the native host shell enter normally via binfmt_misc, and drop
          // guest MangoHud/RootFS LD_PRELOAD to avoid ld64 wrong-ELF-class noise.
          if (strncmp(*OldEnvp, POWERARM_ENV_PREFIX "PORTABLE=", strlen(POWERARM_ENV_PREFIX "PORTABLE=")) == 0 ||
              strncmp(*OldEnvp, POWERARM_ENV_PREFIX "EXECVEFD=", strlen(POWERARM_ENV_PREFIX "EXECVEFD=")) == 0 ||
              strncmp(*OldEnvp, POWERARM_ENV_PREFIX "SECCOMPFD=", strlen(POWERARM_ENV_PREFIX "SECCOMPFD=")) == 0) {
            ++OldEnvp;
            continue;
          }
          if (strncmp(*OldEnvp, "LD_PRELOAD=", 11) == 0 &&
              (strstr(*OldEnvp, "MangoHud") != nullptr || strstr(*OldEnvp, "/RootFS/") != nullptr)) {
            ++OldEnvp;
            continue;
          }
        }
        ///< Copy the pointers to our own vector of environment variables.
        EnvpArgs.emplace_back(*OldEnvp);
        ++OldEnvp;
      }
    }

    if ((!IsBinfmtCompatible && !IsOtherELF) || NeedsFDCopy) {
      if (NeedsFDCopy) {
        // FEX needs the FD to live past execve when binfmt_misc isn't used,
        // so duplicate the FD if FD_CLOEXEC is set, which removes the FD_CLOEXEC flag.
        Args.dirfd = dup(Args.dirfd);
        FDExecCopy = true;
      }

      // Remove AT_EMPTY_PATH flag now.
      // We need to emulate this flag with `FEX_EXECVEFD` environment variable.
      // If we passed this flag through to the real `execveat` then the target FD wouldn't get emulated by FEX.
      Args.flags &= ~AT_EMPTY_PATH;

      // Create the environment variable to pass the FD to our FEX.
      // Needs to stick around until execveat completes.
      FDExecEnv = fextl::fmt::format(POWERARM_ENV_PREFIX "EXECVEFD={}", Args.dirfd);

      // Insert the FD for FEX to track.
      EnvpArgs.emplace_back(FDExecEnv.data());
    }

    if (HasSeccomp) {
      // Create the environment variable to pass the FD to our FEX.
      // Needs to stick around until execveat completes.
      FDSeccompEnv = fextl::fmt::format(POWERARM_ENV_PREFIX "SECCOMPFD={}", *SeccompFD);

      // Insert the FD for FEX to track.
      EnvpArgs.emplace_back(FDSeccompEnv.data());
    }

    // Emplace nullptr at the end to stop
    EnvpArgs.emplace_back(nullptr);

    ///< Set the EnvpPtr to our copy.
    EnvpPtr = const_cast<char* const*>(EnvpArgs.data());
  }

  if (!IsFDExec && (IsForeignShebang || IsOtherELF || !IsBinfmtCompatible)) {
    // With a merged RootFS, the entire real filesystem is visible through the rootfs
    // prefix. If we are executing a non-emulated binary, we should do so through the host
    // path.

    auto Path = SyscallHandler->FM.GetHostPath(Filename, true);
    if (!Path.empty() && FHU::Filesystem::Exists(Path)) {
      Filename = std::move(Path);
    }
  }

  if (IsBinfmtCompatible || IsOtherELF || IsForeignShebang) {
    // Last safe point of this image: keep what it compiled.
    SyscallHandler->CodeCacheImageExit(Frame->Thread);
    FEX::HLE::VForkChildSync();
    const auto HeldLimit = SyscallHandler->ApplyHeldAddressSpaceLimit();
    Result = ::syscall(SYS_execveat, Args.dirfd, Filename.c_str(), argv, EnvpPtr, Args.flags);
    SyscallHandler->RestoreAddressSpaceLimitAfterExec(HeldLimit);
    CloseSeccompFD();
    CloseFDExecFD();
    SYSCALL_ERRNO();
  }

  // If we are executing an emulated interpreter shebang file through the loader,
  // we need to strip the RootFS prefix. The loader will pass this filename to the
  // interpreter as-is, which will access it using RootFS redirection.
  // Note that unlike above, the prefix is stripped unconditionally (AliasedOnly=false),
  // and the script path need not exist in the host.
  if (IsShebang) {
    auto Path = SyscallHandler->FM.GetHostPath(Filename, false);
    if (!Path.empty()) {
      Filename = std::move(Path);
    }
  }

  // We don't have an interpreter installed or we are executing a non-ELF executable
  // We now need to munge the arguments
  const char NullString[] = "";
  fextl::vector<const char*> ExecveArgs = SyscallHandler->GetCodeLoader()->GetExecveArguments();

  // The loader takes the program to load as its first argument. The kernel
  // hands an ELF the argv it was given, argv[0] included (multi-call binaries
  // like busybox dispatch on it), while a script's argv[0] is replaced by the
  // interpreter and the script path. So for an ELF the guest's argv[0] is
  // passed after the program path, and the loader drops the path: through
  // POWERARM_EXECVEARGV0 for a path exec, and implicitly for an FD exec,
  // where the loader already skips its first argument.
  const bool PreserveArgv0 = !IsShebang;
  fextl::string PreserveArgv0Env;

  // Overwrite the filename with the new one we are redirecting to
  ExecveArgs.emplace_back(Filename.c_str());

  // It is valid to provide a NULL or empty argv. Linux sticks an empty
  // argument in to the argv list if none are provided.
  auto OldArgv = argv;
  if (OldArgv && *OldArgv) {
    if (PreserveArgv0) {
      ExecveArgs.emplace_back(*OldArgv);
    }
    // Skip filename argument
    ++OldArgv;
    while (*OldArgv) {
      // Append the arguments together
      ExecveArgs.emplace_back(*OldArgv);
      ++OldArgv;
    }
  } else {
    ExecveArgs.emplace_back(NullString);
  }

  // Emplace nullptr at the end to stop
  ExecveArgs.emplace_back(nullptr);

  if (PreserveArgv0 && !IsFDExec) {
    // Test NeedsEnvpCopy, not EnvpPtr against EnvpArgs.data(): with a NULL
    // envp and no copy both are NULL, and pop_back would run on an empty vector.
    if (!NeedsEnvpCopy) {
      EnvpArgs.clear();
      for (auto OldEnvp = envp; OldEnvp && *OldEnvp; ++OldEnvp) {
        EnvpArgs.emplace_back(*OldEnvp);
      }
    } else {
      // Drop the terminator; it is added back below.
      EnvpArgs.pop_back();
    }
    PreserveArgv0Env = POWERARM_ENV_PREFIX "EXECVEARGV0=1";
    EnvpArgs.emplace_back(PreserveArgv0Env.data());
    EnvpArgs.emplace_back(nullptr);
    EnvpPtr = const_cast<char* const*>(EnvpArgs.data());
  }

  SyscallHandler->CodeCacheImageExit(Frame->Thread);
  FEX::HLE::VForkChildSync();
  const auto HeldLimit = SyscallHandler->ApplyHeldAddressSpaceLimit();
  Result = ::syscall(SYS_execveat, Args.dirfd, "/proc/self/exe", const_cast<char* const*>(ExecveArgs.data()), EnvpPtr, Args.flags);
  SyscallHandler->RestoreAddressSpaceLimitAfterExec(HeldLimit);
  CloseSeccompFD();
  CloseFDExecFD();

  SYSCALL_ERRNO();
}

static bool AnyFlagsSet(uint64_t Flags, uint64_t Mask) {
  return (Flags & Mask) != 0;
}

static bool AllFlagsSet(uint64_t Flags, uint64_t Mask) {
  return (Flags & Mask) == Mask;
}

struct StackFrameData {
  FEX::HLE::ThreadStateObject* Thread {};
  FEXCore::Context::Context* CTX {};
  FEXCore::Core::CpuStateFrame NewFrame {};
  FEX::HLE::clone3_args GuestArgs {};
};

struct StackFramePlusRet {
  uint64_t Ret;
  StackFrameData Data;
  uint64_t Pad;
};

[[noreturn]]
static void CloneBody(StackFrameData* Data, bool NeedsDataFree) {
  uint64_t Result = FEX::HLE::HandleNewClone(Data->Thread, Data->CTX, &Data->NewFrame, &Data->GuestArgs);
  auto Stack = Data->GuestArgs.NewStack;
  if (NeedsDataFree) {
    FEXCore::Allocator::free(Data);
  }

  FEX::LinuxEmulation::Threads::DeallocateStackObjectAndExit(Stack, Result);
  FEX_UNREACHABLE;
}

[[noreturn]]
static void Clone3HandlerRet() {
  StackFrameData* Data = (StackFrameData*)alloca(0);
  CloneBody(Data, false);
}

static int Clone2HandlerRet(void* arg) {
  StackFrameData* Data = (StackFrameData*)arg;
  CloneBody(Data, true);
}

// Clone3 flags
#ifndef CLONE_CLEAR_SIGHAND
#define CLONE_CLEAR_SIGHAND 0x100000000ULL
#endif
#ifndef CLONE_INTO_CGROUP
#define CLONE_INTO_CGROUP 0x200000000ULL
#endif
#ifndef CLONE_NEWTIME
// Overlaps CSIGNAL, can only be used with clone3 and not clone2
#define CLONE_NEWTIME 0x00000080ULL
#endif

static void PrintFlags(uint64_t Flags) {
#define FLAGPRINT(x, y) \
  if (Flags & (y)) LogMan::Msg::IFmt("\tFlag: " #x)
  FLAGPRINT(CSIGNAL, 0x000000FF);
  FLAGPRINT(CLONE_VM, 0x00000100);
  FLAGPRINT(CLONE_FS, 0x00000200);
  FLAGPRINT(CLONE_FILES, 0x00000400);
  FLAGPRINT(CLONE_SIGHAND, 0x00000800);
  FLAGPRINT(CLONE_PTRACE, 0x00002000);
  FLAGPRINT(CLONE_VFORK, 0x00004000);
  FLAGPRINT(CLONE_PARENT, 0x00008000);
  FLAGPRINT(CLONE_THREAD, 0x00010000);
  FLAGPRINT(CLONE_NEWNS, 0x00020000);
  FLAGPRINT(CLONE_SYSVSEM, 0x00040000);
  FLAGPRINT(CLONE_SETTLS, 0x00080000);
  FLAGPRINT(CLONE_PARENT_SETTID, 0x00100000);
  FLAGPRINT(CLONE_CHILD_CLEARTID, 0x00200000);
  FLAGPRINT(CLONE_DETACHED, 0x00400000);
  FLAGPRINT(CLONE_UNTRACED, 0x00800000);
  FLAGPRINT(CLONE_CHILD_SETTID, 0x01000000);
  FLAGPRINT(CLONE_NEWCGROUP, 0x02000000);
  FLAGPRINT(CLONE_NEWUTS, 0x04000000);
  FLAGPRINT(CLONE_NEWIPC, 0x08000000);
  FLAGPRINT(CLONE_NEWUSER, 0x10000000);
  FLAGPRINT(CLONE_NEWPID, 0x20000000);
  FLAGPRINT(CLONE_NEWNET, 0x40000000);
  FLAGPRINT(CLONE_IO, 0x80000000);
  FLAGPRINT(CLONE_PIDFD, 0x00001000);
#undef FLAGPRINT
};

static uint64_t Clone2Handler(FEXCore::Core::CpuStateFrame* Frame, FEX::HLE::clone3_args* args) {
  StackFrameData* Data = (StackFrameData*)FEXCore::Allocator::malloc(sizeof(StackFrameData));
  Data->Thread = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
  Data->CTX = Frame->Thread->CTX;
  Data->GuestArgs = *args;

  // Create a copy of the parent frame
  memcpy(&Data->NewFrame, Frame, sizeof(FEXCore::Core::CpuStateFrame));

  // Remove flags that will break us
  constexpr uint64_t INVALID_FOR_HOST = CLONE_SETTLS;
  uint64_t Flags = (args->args.flags & ~INVALID_FOR_HOST) | args->args.exit_signal;
  uint64_t Result = ::clone(Clone2HandlerRet,                                    // To be called function
                            (void*)((uint64_t)args->NewStack + args->StackSize), // Stack
                            Flags,                                               // Flags
                            Data,                                                // Argument
                            (pid_t*)args->args.parent_tid,                       // parent_tid
                            0,                                                   // XXX: What is correct for this? tls
                            (pid_t*)args->args.child_tid);                       // child_tid

  // Only parent will get here
  SYSCALL_ERRNO();
}

static uint64_t Clone3Handler(FEXCore::Core::CpuStateFrame* Frame, FEX::HLE::clone3_args* args) {
  constexpr size_t Offset = sizeof(StackFramePlusRet);
  StackFramePlusRet* Data = (StackFramePlusRet*)(reinterpret_cast<uint64_t>(args->NewStack) + args->StackSize - Offset);
  Data->Ret = (uint64_t)Clone3HandlerRet;
  Data->Data.Thread = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
  Data->Data.CTX = Frame->Thread->CTX;
  Data->Data.GuestArgs = *args;

  FEX::HLE::kernel_clone3_args HostArgs {};
  HostArgs.flags = args->args.flags;
  HostArgs.pidfd = args->args.pidfd;
  HostArgs.child_tid = args->args.child_tid;
  HostArgs.parent_tid = args->args.parent_tid;
  HostArgs.exit_signal = args->args.exit_signal;
  // Host stack is always created
  HostArgs.stack = reinterpret_cast<uint64_t>(args->NewStack);
  HostArgs.stack_size = args->StackSize - Offset; // Needs to be 16 byte aligned
  HostArgs.tls = 0;                               // XXX: What is correct for this?
  HostArgs.set_tid = args->args.set_tid;
  HostArgs.set_tid_size = args->args.set_tid_size;
  HostArgs.cgroup = args->args.cgroup;

  // Create a copy of the parent frame
  memcpy(&Data->Data.NewFrame, Frame, sizeof(FEXCore::Core::CpuStateFrame));
  uint64_t Result = ::syscall(SYSCALL_DEF(clone3), &HostArgs, sizeof(HostArgs));

  // Only parent will get here
  SYSCALL_ERRNO();
};

uint64_t CloneHandler(FEXCore::Core::CpuStateFrame* Frame, FEX::HLE::clone3_args* args) {
  uint64_t flags = args->args.flags;
  {
    // FEX_TRACE_CLONE=1 diagnostic entry: log the flags + calling TID
    // before we branch into any of the fork/thread paths.
    char buf[192];
    int len = 0;
    const char* p = "CLONE-ENTRY caller_tid=";
    while (*p) buf[len++] = *p++;
    len += CloneTrace::Hex(buf + len, (uint64_t)::syscall(SYS_gettid));
    p = " flags="; while (*p) buf[len++] = *p++;
    len += CloneTrace::Hex(buf + len, flags);
    p = " type="; while (*p) buf[len++] = *p++;
    len += CloneTrace::Hex(buf + len, (uint64_t)args->Type);
    p = " stack="; while (*p) buf[len++] = *p++;
    len += CloneTrace::Hex(buf + len, args->args.stack);
    p = " tls="; while (*p) buf[len++] = *p++;
    len += CloneTrace::Hex(buf + len, args->args.tls);
    buf[len++] = '\n';
    CloneTrace::Emit(buf, len);
  }

  // CLONE_CLEAR_SIGHAND (kernel 5.5+) is the posix_spawn-style optimisation:
  // the child resets all non-default sigactions to SIG_DFL atomically with the
  // clone, so glibc doesn't have to do a sigaction() loop after fork. We can't
  // pass the flag through to the host kernel because it would also reset
  // *FEX's own* host signal handlers (SIGSEGV/SIGILL/SIGBUS for the dispatcher,
  // SIGUSR1/SIGUSR2 for thread management, the SignalDelegator pause signal),
  // breaking the runtime — observed as a futex-wait deadlock on Steam i686.
  //
  // Silently strip the flag and proceed. The guest's tracked GuestAction
  // entries in SignalDelegator::HostHandlers will be slightly stale (set to
  // whatever the parent had rather than SIG_DFL), but the real consumers of
  // CLONE_CLEAR_SIGHAND (glibc posix_spawn and pressure-vessel container
  // setup) all execve() immediately after the clone, which resets the entire
  // SignalDelegator state in the new address space anyway. Returning EINVAL —
  // as we used to — left pressure-vessel stuck partway through container init.
  flags &= ~CLONE_CLEAR_SIGHAND;
  args->args.flags &= ~CLONE_CLEAR_SIGHAND;

  auto HasUnhandledFlags = [](FEX::HLE::clone3_args* args) -> bool {
    constexpr uint64_t UNHANDLED_FLAGS = CLONE_NEWNS |
                                         // CLONE_UNTRACED |
                                         CLONE_NEWCGROUP | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET |
                                         CLONE_IO | CLONE_INTO_CGROUP;

    if ((args->args.flags & UNHANDLED_FLAGS) != 0) {
      // Basic unhandled flags
      return true;
    }

    if (args->args.set_tid_size > 0) {
      // set_tid isn't exposed through anything other than clone3
      return true;
    }

    if (args->Type == TypeOfClone::TYPE_CLONE3) {
      if (AnyFlagsSet(args->args.flags, CLONE_NEWTIME)) {
        // New time namespace overlaps with CSIGNAL, only available in clone3
        return true;
      }
    }

    if (AnyFlagsSet(args->args.flags, CLONE_THREAD)) {
      if (!AllFlagsSet(args->args.flags, CLONE_SYSVSEM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND)) {
        LogMan::Msg::IFmt("clone: CLONE_THREAD: Unsupported flags w/ CLONE_THREAD (Shared Resources), {:X}", args->args.flags);
        return false;
      }
    } else {
      if (AnyFlagsSet(args->args.flags, CLONE_SYSVSEM | CLONE_SIGHAND | CLONE_VM)) {
        // CLONE_VM is particularly nasty here
        // Memory regions at the point of clone(More similar to a fork) are shared
        LogMan::Msg::IFmt("clone: Unsupported flags w/o CLONE_THREAD (Shared Resources), {:X}", args->args.flags);
        return false;
      }
    }

    // We support everything here
    return false;
  };

  // If there are flags that can't be handled regularly then we need to hand off to the true clone handler
  if (HasUnhandledFlags(args)) {
    if (!AnyFlagsSet(flags, CLONE_THREAD)) {
      // Has an unsupported flag
      // Fall to a handler that can handle this case

      args->SignalMask = ~0ULL;
      ::syscall(SYS_rt_sigprocmask, SIG_SETMASK, &args->SignalMask, &args->SignalMask, sizeof(args->SignalMask));

      // Need to create a stack for the host thread.
      // LockBeforeFork grabs the allocator mutex to block allocations temporarily, so this must be allocated before
      args->StackSize = FEX::LinuxEmulation::Threads::STACK_SIZE;
      args->NewStack = FEX::LinuxEmulation::Threads::AllocateStackObject();

      FEX::HLE::_SyscallHandler->LockBeforeFork(Frame->Thread);

      uint64_t Result {};
      if (args->Type == TYPE_CLONE2) {
        Result = Clone2Handler(Frame, args);
      } else {
        Result = Clone3Handler(Frame, args);
      }

      if (Result != 0) {
        // Parent
        // Unlock the mutexes on both sides of the fork
        FEX::HLE::_SyscallHandler->UnlockAfterFork(Frame->Thread, false);

        ::syscall(SYS_rt_sigprocmask, SIG_SETMASK, &args->SignalMask, nullptr, sizeof(args->SignalMask));

        // Census: the "unhandled flags" path, where FEX hands the clone
        // straight to the host kernel instead of building a FEX thread
        // object. Result is the raw kernel return, so only a positive value
        // is a child TID.
        if (static_cast<int64_t>(Result) > 0 && FEX::HLE::ThreadCensus::Enabled()) {
          FEX::HLE::ThreadCensus::OnThreadCreate(FEX::HLE::ThreadCensus::CloneKind::RawClone, Result, Result, FHU::Syscalls::gettid(),
                                                 Frame->State.pc, args->args.flags);
        }
      }
      return Result;
    } else {
      LogMan::Msg::IFmt("Unsupported flag with CLONE_THREAD. This breaks TLS, falling down classic thread path");
      PrintFlags(flags);
    }
  }

  // arm64 copy_thread loads the tls argument into TPIDR_EL0 as-is; unlike
  // x86-64 there is no canonical-address check to reproduce.

  auto Thread = Frame->Thread;

  if (AnyFlagsSet(flags, CLONE_PTRACE)) {
    PrintFlags(flags);
    LogMan::Msg::DFmt("clone: Ptrace* not supported");
  }

  if (!(flags & CLONE_THREAD)) {
    // CLONE_PARENT is ignored (Implied by CLONE_THREAD)
    return FEX::HLE::ForkGuest(Thread, Frame, args);
  } else {
    auto NewThread = FEX::HLE::CreateNewThread(Thread->CTX, Frame, args);

    // Return the new threads TID
    uint64_t Result = NewThread->ThreadInfo.TID;

    if (flags & CLONE_VFORK) {
      // If VFORK is set then the calling process is suspended until the thread exits with execve or exit
      NewThread->ExecutionThread->join(nullptr);

      // Normally a thread cleans itself up on exit. But because we need to join, we are now responsible
      FEX::HLE::_SyscallHandler->TM.DestroyThread(NewThread);
    }

    // Belt-and-braces: zero is never a valid child TID and glibc's
    // create_thread only tests `< 0` for failure, so a stray 0 would be
    // accepted as success and stored as `pd->tid`, corrupting downstream
    // pthread_join / pthread_kill / pd-recycling. The primary fix moves
    // the DestroyThread zombie marker off TID (ThreadInfo.IsZombie), so
    // this branch should never be taken. If it is, we've introduced a
    // second instance of the same overload — surface it as EAGAIN, which
    // is the errno glibc treats as "transient, try again."
    if (Result == 0) {
      LogMan::Msg::EFmt("CLONE_THREAD returned TID=0 to guest (should be impossible); returning EAGAIN");
      Result = static_cast<uint64_t>(-EAGAIN);
    }

    {
      // FEX_TRACE_CLONE=1: log the value we return to the guest for the
      // thread-creating clone. Result carries the child TID unless the
      // never-return-zero guard rewrote it to -EAGAIN.
      char buf[192];
      int len = 0;
      const char* p = "CLONE-RETURN-THREAD caller_tid=";
      while (*p) buf[len++] = *p++;
      len += CloneTrace::Hex(buf + len, (uint64_t)::syscall(SYS_gettid));
      p = " child_tid=";
      while (*p) buf[len++] = *p++;
      len += CloneTrace::Hex(buf + len, Result);
      p = " errno=";
      while (*p) buf[len++] = *p++;
      len += CloneTrace::Hex(buf + len, (uint64_t)errno);
      buf[len++] = '\n';
      CloneTrace::Emit(buf, len);
    }
    SYSCALL_ERRNO();
  }
};

uint64_t SyscallHandler::HandleBRK(FEXCore::Core::CpuStateFrame* Frame, void* Addr) {
  std::lock_guard<std::mutex> lk(MMapMutex);

  uint64_t Result;

  if (Addr == nullptr) { // Just wants to get the location of the program break atm
    Result = DataSpace + DataSpaceSize;
  } else {
    // Allocating out data space
    uint64_t NewEnd = reinterpret_cast<uint64_t>(Addr);
    if (NewEnd < DataSpace) {
      // mm/mmap.c brk: a break below the start of the data segment is refused
      // and the current break is returned, with nothing unmapped. This used to
      // unmap the whole break area, taking a live malloc heap with it.
    } else {
      uint64_t NewSize = NewEnd - DataSpace;
      // HOST: DataSpaceMappedSize describes real mappings, so the emulated break
      // region is grown and shrunk in host granules. DataSpaceSize, which is what
      // the guest is told the break is, stays the byte-exact value it asked for --
      // the guest-visible brk contract does not change with the host page size
      // (design Part 2 section 2, the audit's GUEST rounding).
      uint64_t NewSizeAligned = FEXCore::HostPage::AlignUp(NewSize);

      if (NewSizeAligned < DataSpaceMappedSize) {
        // If we are shrinking the brk then munmap the ranges
        // That way we gain the memory back and also give the application zero pages if it allocates again
        // DataspaceMaxSize is always page aligned

        uint64_t RemainingSize = DataSpaceMappedSize - NewSizeAligned;
        // We have pages we can unmap
        auto ok = GuestMunmap(Frame->Thread, reinterpret_cast<void*>(DataSpace + NewSizeAligned), RemainingSize);
        LOGMAN_THROW_A_FMT(ok != -1, "Munmap failed");

        DataSpaceMappedSize = NewSizeAligned;
      } else if (NewSize > DataSpaceMappedSize) {
        uint64_t AllocateNewSize = NewSizeAligned - DataSpaceMappedSize;
        uint64_t NewBRK {};
        NewBRK = (uint64_t)GuestMmap(Frame->Thread, (void*)(DataSpace + DataSpaceMappedSize), AllocateNewSize, PROT_READ | PROT_WRITE,
                                     MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (FEX::HLE::HasSyscallError(NewBRK)) {
          // If we couldn't allocate a new region then out of memory
          return DataSpace + DataSpaceSize;
        } else {
          // Increase our BRK size
          DataSpaceMappedSize += AllocateNewSize;
        }
      }

      DataSpaceSize = NewSize;
    }
    Result = DataSpace + DataSpaceSize;
  }
  return Result;
}

void SyscallHandler::DefaultProgramBreak(uint64_t Base, uint64_t Size) {
  DataSpace = Base;

  // The frontend passes this a full 8MB of SBRK space that is mapped PROT_READ | PROT_WRITE.
  // This ensures there is some free space in front of brk, but isn't required to be reserved.
  // Unmap it now to ensure other allocations can be put in the intersecting range.
  [[maybe_unused]] auto ok = GuestMunmap(nullptr, reinterpret_cast<void*>(DataSpace), Size);
  LOGMAN_THROW_A_FMT(ok != -1, "Munmap failed");
  DataSpaceMappedSize = 0;
}

SyscallHandler::SyscallHandler(FEXCore::Context::Context* _CTX, FEX::HLE::SignalDelegator* _SignalDelegation, FEX::HLE::ThunkHandler* ThunkHandler)
  : TM {_CTX, _SignalDelegation}
  , SeccompEmulator {this, _SignalDelegation}
  , FM {_CTX}
  , CTX {_CTX}
  , SignalDelegation {_SignalDelegation}
  , ThunkHandler {ThunkHandler} {
  FEX::HLE::_SyscallHandler = this;
  HostKernelVersion = CalculateHostKernelVersion();
  GuestKernelVersion = CalculateGuestKernelVersion();
  Alloc32Handler = FEX::HLE::Create32BitAllocator();

  SignalDelegation->RegisterHostSignalHandler(SIGSEGV, HandleSegfault, true);

  ExtendedMetaData = FEX::VolatileMetadata::ParseExtendedVolatileMetadata(FEXCore::Config::Get_EXTENDEDVOLATILEMETADATA()());

  // There was a host-page-size warning here. It has moved, whole, to
  // FEX::HostPageGate::CheckHostPageSize (Source/Common/HostPageGate.h), which runs
  // before any InternalThreadState is allocated and aborts rather than warns.
  //
  // Do not re-add a check here. The version that used to live at this spot
  // warned only when SMCChecks==mtrack and otherwise printed "SMCChecks is not
  // mtrack so the SMC path is not affected", which was actively false: the SMC
  // path is not even the worst of it. InterruptFaultPage's arming mprotect and
  // the call-ret stack's commit mprotect both fail on any non-4K host no matter
  // how SMC is configured, and both fail silently — their return values are not
  // checked, and they cannot be, because they run on signal-delivery paths where
  // LogMan is not async-signal-safe. By the time this constructor runs the
  // process is already committed; the startup gate is where a refusal is clean.
  // See docs/PAGE_SIZE_AUDIT.md.

  // FEX_SMCFILEIMMUTABLE only has anything to skip where mtrack installs
  // protection in the first place; with SMCChecks=none nothing is tracked and
  // with =full every block is validated before it runs.  Log and ignore rather
  // than silently doing nothing.
  if (SMCFileImmutable()) {
    if (SMCChecks == FEXCore::Config::CONFIG_SMC_MTRACK) {
      LogMan::Msg::IFmt("POWERARM_SMCFILEIMMUTABLE: private file-backed code is assumed immutable and will NOT be "
                        "write-protected. Relaxed correctness: in-place patching of file-backed .text through an "
                        "already-writable mapping will go undetected.");
    } else {
      LogMan::Msg::EFmt("POWERARM_SMCFILEIMMUTABLE needs POWERARM_SMCCHECKS=mtrack; ignoring it.");
    }
  }

  // FEX_SMCLAZYINVAL (DELIBERATELY UNSOUND -- see
  // LinuxSyscalls/SMCLazyInvalidate.h). It is a relaxation of v3's drain
  // discipline, so v3's machinery has to be there for it to relax: without
  // SMCSoftInvalidate a deferred page would have to be hard-invalidated at the
  // drain (throwing away exactly the amortization this is chasing), and without
  // mtrack there are no SMC write faults to defer in the first place.
  // Publishing the dirty-count pointer is what arms drain point (a) inside
  // FEXCore; leaving it null is what makes the option cost nothing when off.
  if (SMCLazyInval() && SMCSoftInvalidate() && SMCChecks == FEXCore::Config::CONFIG_SMC_MTRACK) {
    SMCLazyInvalEnabled.store(true, std::memory_order_relaxed);
    LazySMCDirtyCount = &SMCLazyDirtyCount;
    // FEX_SMCLAZYSCRUB (default on) scrubs the faulting thread's L1 and makes
    // it drain in the lookup slow path, which closes the same-thread
    // patch-then-call hole. Only meaningful once lazy is actually armed.
    SMCLazyScrubEnabled.store(SMCLazyScrub(), std::memory_order_relaxed);
    // FEX_SMCLAZYCROSSPOKE (default OFF, opt-in with =1): bound EVERY thread's
    // staleness to its next block entry, not just the writer's. Measured
    // 2026-08-25 on the HotSpot Churn harness: closes a provable hole but does
    // NOT cure the JVM crashes (3/6 pass vs 2/6 without — noise at that N), so
    // it does not yet buy the safety that would justify charging every lazy
    // title one mprotect per thread per dirty epoch plus a spurious SIGSEGV per
    // thread. Residual suspects: multiblock internal loops never cross a block
    // entry, and a poke-settled thread still resumes into the entered stale
    // body. Until those are closed and the cost is measured on a CP2077-class
    // title, this stays opt-in. Env rather than a Config.json option because it
    // exists to A/B a fix in progress; same getenv style as the FEX_ZEXTOPT
    // switches in the PPC64LE JIT.
    {
      const char* CrossPokeEnv = getenv("FEX_SMCLAZYCROSSPOKE");
      const bool CrossPoke = CrossPokeEnv && CrossPokeEnv[0] == '1';
      SMCLazyCrossPokeEnabled.store(CrossPoke, std::memory_order_relaxed);
      if (CrossPoke) {
        LogMan::Msg::IFmt("POWERARM_SMCLAZYCROSSPOKE armed: a lazy SMC fault that opens a dirty epoch arms EVERY "
                          "thread's InterruptFaultPage, so every thread drains at its next block entry. "
                          "This narrows but does NOT close the lazy cross-thread hole; JVM-class guests "
                          "should run with POWERARM_SMCLAZYINVAL=0 instead.");
      }
    }
    // FEX_SMCLAZYLINK: fault-page-armed drains for linked chains. Only arms if
    // the scrub (the guarantee being extended) is itself on. The JIT makes the
    // matching decision from the same two options; keep the predicates in sync.
    if (SMCLazyLink() && SMCLazyScrub()) {
      SMCLazyLinkEnabled.store(true, std::memory_order_relaxed);
      LogMan::Msg::IFmt("POWERARM_SMCLAZYLINK armed: SMC faults will arm the writer's InterruptFaultPage so "
                        "linked block chains drain at their next block entry.");
    } else if (SMCLazyLink()) {
      LogMan::Msg::EFmt("POWERARM_SMCLAZYLINK needs POWERARM_SMCLAZYSCRUB=1; staying off.");
    }
    if (SMCLazyScrub()) {
      LogMan::Msg::IFmt("POWERARM_SMCLAZYINVAL is ON: SMC invalidation is deferred to drain points. Same-thread "
                        "self-modifying code stays correct via POWERARM_SMCLAZYSCRUB; cross-thread modification "
                        "without a serializing event on the reader can still observe STALE translations, as "
                        "x86 already permits.");
    } else {
      LogMan::Msg::EFmt("POWERARM_SMCLAZYINVAL is ON with POWERARM_SMCLAZYSCRUB=0: SMC invalidation is deferred to drain "
                        "points and guest code can execute STALE translations, including code the SAME thread "
                        "just wrote. This is deliberately unsound -- expect self-modifying guests (runtime "
                        "codegen, JITs) to miscompute or crash.");
    }
  } else if (SMCLazyInval()) {
    LogMan::Msg::EFmt("POWERARM_SMCLAZYINVAL needs POWERARM_SMCSOFTINVALIDATE=1 and POWERARM_SMCCHECKS=mtrack; staying off.");
  }

#ifdef ARCHITECTURE_ppc64le
  // FEX_SMCSTOREBACKPATCH rides on the store decoder that SMCStoreEmulation
  // owns: without that path there is no fault site to rewrite. Arm the page
  // filter once, here, so every hot-path entry point is a relaxed atomic load
  // that is false for the entire process when the feature is off.
  if (SMCStoreBackpatch() && CodeCacheWriteEnabled()) {
    // Backpatching rewrites a store site inside an already-compiled block into
    // a branch to a stub carved out of the code buffer's free tail
    // (Context::AllocateJITAuxMemory). That stub lives outside the block's
    // JITCodeTail-recorded extent, which is exactly the extent the code cache
    // serializes — so a patched block would be written to disk with a relative
    // branch to bytes the cache file does not contain. Refuse the combination
    // rather than emit a cache that jumps into whatever follows on load.
    LogMan::Msg::EFmt("POWERARM_SMCSTOREBACKPATCH is incompatible with code cache writing; staying off.");
  } else if (SMCStoreBackpatch() && SMCStoreEmulation() && SMCChecks == FEXCore::Config::CONFIG_SMC_MTRACK) {
    FEX::HLE::SMCBackpatch::SetEnabled(true);
    LogMan::Msg::IFmt("SMC store backpatching enabled (POWERARM_SMCSTOREBACKPATCH).");
  } else if (SMCStoreBackpatch()) {
    LogMan::Msg::EFmt("POWERARM_SMCSTOREBACKPATCH needs POWERARM_SMCSTOREEMULATION=1 and POWERARM_SMCCHECKS=mtrack; staying off.");
  }
#endif
}

SyscallHandler::~SyscallHandler() {
  FEXCore::Allocator::munmap(reinterpret_cast<void*>(DataSpace), DataSpaceMappedSize);
}

uint32_t SyscallHandler::CalculateHostKernelVersion() {
  struct utsname buf {};
  if (uname(&buf) == -1) {
    return 0;
  }

  uint32_t Major {};
  uint32_t Minor {};
  uint32_t Patch {};

  // Parse kernel version in the form of `<Major>.<Minor>.<Patch>[Optional Data]`
  const auto End = buf.release + sizeof(buf.release);
  auto Results = std::from_chars(buf.release, End, Major, 10);
  Results = std::from_chars(Results.ptr + 1, End, Minor, 10);
  Results = std::from_chars(Results.ptr + 1, End, Patch, 10);

  return (Major << 24) | (Minor << 16) | Patch;
}

uint32_t SyscallHandler::CalculateGuestKernelVersion() {
  // We currently only emulate a kernel between the ranges of Kernel 5.15.0 and 6.11.0
  return std::max(KernelVersion(5, 15), std::min(KernelVersion(6, 11), GetHostKernelVersion()));
}

#ifdef ARCHITECTURE_ppc64le
namespace {
  // Guest SA_RESTART support: which AArch64 guest syscalls may be transparently
  // re-issued after a guest signal handler with SA_RESTART ran.
  //
  // The list follows what a real Linux kernel restarts (-ERESTARTSYS): blocking
  // I/O on slow objects, the socket families, the wait family, futex waits.
  // Deliberately NOT here, matching the kernel:
  //   - pause, rt_sigsuspend, rt_sigtimedwait: their whole contract is to return
  //     EINTR once a handler has run.
  //   - poll/ppoll, select/pselect6, epoll_wait/epoll_pwait, nanosleep,
  //     clock_nanosleep: Linux converts these to EINTR whenever a handler runs
  //     (they only auto-resume via restart_block, which carries the *remaining*
  //     timeout). Re-issuing them here would restart the FULL timeout, so under
  //     a signal storm -- which is exactly the Mono GC workload this feature
  //     targets -- a 1s sleep pulsed every 100ms would never return.
  // FEX_SA_RESTART_TIMED=1 opts the timeout-carrying set in anyway, for
  // experiments; it is not on by default because of the hazard above.
  bool IsRestartableGuestSyscall_Arm64(const FEXCore::HLE::SyscallArguments* Args) {
    switch (Args->Argument[0]) {
    case FEX::HLE::Arm64::SYSCALL_Arm64_read:
    case FEX::HLE::Arm64::SYSCALL_Arm64_write:
    case FEX::HLE::Arm64::SYSCALL_Arm64_ioctl:
    case FEX::HLE::Arm64::SYSCALL_Arm64_pread64:
    case FEX::HLE::Arm64::SYSCALL_Arm64_pwrite64:
    case FEX::HLE::Arm64::SYSCALL_Arm64_readv:
    case FEX::HLE::Arm64::SYSCALL_Arm64_writev:
    case FEX::HLE::Arm64::SYSCALL_Arm64_connect:
    case FEX::HLE::Arm64::SYSCALL_Arm64_accept:
    case FEX::HLE::Arm64::SYSCALL_Arm64_sendto:
    case FEX::HLE::Arm64::SYSCALL_Arm64_recvfrom:
    case FEX::HLE::Arm64::SYSCALL_Arm64_sendmsg:
    case FEX::HLE::Arm64::SYSCALL_Arm64_recvmsg:
    case FEX::HLE::Arm64::SYSCALL_Arm64_wait4:
    case FEX::HLE::Arm64::SYSCALL_Arm64_flock:
    case FEX::HLE::Arm64::SYSCALL_Arm64_waitid:
    case FEX::HLE::Arm64::SYSCALL_Arm64_accept4:
    case FEX::HLE::Arm64::SYSCALL_Arm64_preadv:
    case FEX::HLE::Arm64::SYSCALL_Arm64_pwritev:
    case FEX::HLE::Arm64::SYSCALL_Arm64_recvmmsg:
    case FEX::HLE::Arm64::SYSCALL_Arm64_sendmmsg:
    case FEX::HLE::Arm64::SYSCALL_Arm64_preadv2:
    case FEX::HLE::Arm64::SYSCALL_Arm64_pwritev2: return true;

    case FEX::HLE::Arm64::SYSCALL_Arm64_futex: {
      // Same shape restriction the internal-EINTR restart uses
      // (Passthrough.cpp ObservedFutexSyscall): only the wait commands, whose
      // re-issue is either exact (WAIT_BITSET carries an absolute deadline) or
      // over-waits by at most one interval (WAIT with a relative timeout).
      constexpr uint64_t FUTEX_CMD_MASK_LOCAL = ~uint64_t(128 | 256); // ~(PRIVATE_FLAG|CLOCK_REALTIME)
      const uint64_t Cmd = Args->Argument[2] & FUTEX_CMD_MASK_LOCAL;
      return Cmd == 0 /* FUTEX_WAIT */ || Cmd == 9 /* FUTEX_WAIT_BITSET */;
    }

    case FEX::HLE::Arm64::SYSCALL_Arm64_ppoll:
    case FEX::HLE::Arm64::SYSCALL_Arm64_pselect6:
    case FEX::HLE::Arm64::SYSCALL_Arm64_nanosleep:
    case FEX::HLE::Arm64::SYSCALL_Arm64_epoll_pwait: {
      static const bool Timed = (getenv("FEX_SA_RESTART_TIMED") != nullptr);
      return Timed;
    }
    case FEX::HLE::Arm64::SYSCALL_Arm64_clock_nanosleep: {
      static const bool Timed = (getenv("FEX_SA_RESTART_TIMED") != nullptr);
      // TIMER_ABSTIME(1) sleeps could be re-issued exactly, relative ones cannot.
      return Timed && (Args->Argument[2] & 1) == 0;
    }

    default: return false;
    }
  }
} // namespace
#endif

uint64_t SyscallHandler::HandleSyscall(FEXCore::Core::CpuStateFrame* Frame, FEXCore::HLE::SyscallArguments* Args) {
  // Grab the return address which will be inside the JIT. Must be captured in
  // this frame: it is the one the JIT calls directly.
  const uint64_t JITPC = reinterpret_cast<uint64_t>(__builtin_extract_return_addr(__builtin_return_address(0)));

  // A guest that jumped out of a signal handler is found here while its SP is
  // still above the handler's frame (SignalDelegator.cpp, "Abandoned guest
  // handlers"). Frame->State.sp is spilled for the syscall.
  GetSignalDelegator()->NoteGuestSyscall(Frame->Thread);

#ifndef ARCHITECTURE_ppc64le
  return HandleSyscallImpl(Frame, Args, JITPC);
#else
  // Guest SA_RESTART semantics.
  //
  // PPC64LE strips SA_RESTART from every *host* sigaction (SignalDelegator.cpp
  // UpdateHostThunk) because the deferred-signal queue is drained by the -EINTR
  // unwind of this very function -- host-kernel restart would strand the queued
  // guest signal forever. The guest's SA_RESTART is recorded in GuestAction but
  // was never acted on, so a guest whose handler asked for restart still saw
  // EINTR. Unity's semaphore wrapper treats that as failure ("Failed to wait on
  // a semaphore (Interrupted system call)") and parks its render thread.
  //
  // Implement the restart here rather than by rewriting the guest signal frame:
  // the guest frame's RAX/RIP are built by HandleDispatcherGuestSignal from
  // Frame->State, and at delivery time from the guard destructor that state has
  // NOT yet been given the syscall's return value (the JIT writes RAX only after
  // this function returns). There is nothing to rewrite -- the C++ frame here is
  // merely suspended across the handler and resumes to return -EINTR. So: re-run
  // the attempt.
  //
  // Conditions, all required:
  //   - the attempt returned -EINTR,
  //   - at least one guest signal was actually delivered during the attempt,
  //   - every one of those handlers was registered SA_RESTART,
  //   - the syscall is one Linux would restart (IsRestartableGuestSyscall_Arm64).
  // An internal-only interruption (no guest delivery) is not restarted here;
  // that case is handled per-syscall (Passthrough.cpp WrappedFutexObserved).
  //
  // Escape hatch: FEX_NO_GUEST_SA_RESTART=1 restores the old always-EINTR
  // behaviour.
  //
  // A handler that returns into the syscall with X0 edited replaces the result
  // (SignalInfo.InGuestSyscall and HasSyscallResultOverride, set by
  // SignalDelegator::RestoreFrame_Arm64), and ends any restart.
  static const bool Disabled = (getenv("FEX_NO_GUEST_SA_RESTART") != nullptr);

  auto& SignalInfo = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame)->SignalInfo;
  SignalInfo.InGuestSyscall = true;
  uint64_t Result;
  while (true) {
    // Snapshot/diff rather than reset: a guest handler runs nested inside the
    // attempt below and issues syscalls of its own, each of which re-enters
    // this function. Resetting would let the innermost frame erase the outer
    // frame's delivery record.
    const uint32_t DeliveredBefore = SignalInfo.DeliveredGuestSignals;
    const uint32_t NoRestartBefore = SignalInfo.DeliveredGuestSignalsWithoutRestart;

    Result = HandleSyscallImpl(Frame, Args, JITPC);

    const uint32_t Delivered = SignalInfo.DeliveredGuestSignals - DeliveredBefore;
    const uint32_t NoRestart = SignalInfo.DeliveredGuestSignalsWithoutRestart - NoRestartBefore;

    if (Disabled || SignalInfo.HasSyscallResultOverride || static_cast<int64_t>(Result) != -EINTR || Delivered == 0 || NoRestart != 0 ||
        !IsRestartableGuestSyscall_Arm64(Args)) {
      break;
    }
  }
  SignalInfo.InGuestSyscall = false;
  if (SignalInfo.HasSyscallResultOverride) [[unlikely]] {
    SignalInfo.HasSyscallResultOverride = false;
    Result = SignalInfo.SyscallResultOverride;
  }
  return Result;
#endif
}

// See the FEX_HOSTFAULT_INJECT comment in HandleSyscallImpl. Resolved once at
// load so the per-syscall check is a compare against a constant.
static const uint64_t HostFaultInjectSyscall = [] {
  const char* Env = getenv("FEX_HOSTFAULT_INJECT");
  return (Env && *Env) ? strtoull(Env, nullptr, 0) : ~0ull;
}();
static const bool HostFaultInjectSegv = [] {
  const char* Env = getenv("FEX_HOSTFAULT_INJECT");
  return Env && strstr(Env, ",segv") != nullptr;
}();
[[maybe_unused]] static const bool HostFaultInjectUnwind = [] {
  const char* Env = getenv("FEX_HOSTFAULT_INJECT");
  return Env && strstr(Env, ",unwind") != nullptr;
}();

#ifdef ARCHITECTURE_ppc64le
// FEX_HOSTFAULT_INJECT's ",unwind": the null store, from a frame whose return
// address is unmapped, so that the fatal-fault report's backtrace faults too:
// libgcc has no FDE for that address and its ELFv2 fallback reads the
// instructions there, looking for a signal trampoline. That is the shape of the
// unwinder faults that used to recurse through the report. Whichever of the
// saved slot and LR this frame's CFI names, both hold the bad address.
[[gnu::noinline]] static void InjectHostFaultUnderUnmappedReturn() {
  uint64_t SP;
  asm volatile("mr %0, 1" : "=r"(SP));
  // ELFv2: 0(r1) is the back chain, and a function's return address is saved
  // 16 bytes into its caller's frame.
  auto* const CallerFrame = reinterpret_cast<volatile uint64_t*>(*reinterpret_cast<volatile uint64_t*>(SP));
  CallerFrame[2] = 0x10;
  asm volatile("li 0, 0x10\n\tmtlr 0" ::: "r0", "lr");
  *reinterpret_cast<volatile uint32_t*>(8) = 0;
  __builtin_unreachable();
}
#endif

uint64_t SyscallHandler::HandleSyscallImpl(FEXCore::Core::CpuStateFrame* Frame, FEXCore::HLE::SyscallArguments* Args, uint64_t JITPC) {
  // Phase 3 of signal-cluster fix: defer async signals across the entire
  // host syscall body. Background:
  //
  // Without this guard, the host kernel can deliver an async signal at any
  // point inside the host C++ syscall handler (often deep inside a libc
  // ::syscall call). FEX's signal handler then captures host context with
  // the guest SRA in a partially-mutated state -- some registers were spilled
  // to State by the JIT's Syscall op, some are still live in host registers
  // per the InSyscallInfo bitmask. When the guest signal handler runs and
  // returns, FEX restores that partially-spilled snapshot, leaving certain
  // guest registers wrong.
  //
  // The visible symptoms include: bash $() returning stack-pointer-shaped
  // bytes (project_steam_nul_underlying_cause.md); 4 POSIX signal API
  // conformance failures (project_posix_signal_cluster_open.md); and Steam
  // i686 SEGV'ing at __kernel_rt_sigreturn after 5.4M dispatches with EBX=0
  // (project_steam_vdso_sigreturn_segv.md).
  //
  // Deferring across the host syscall is safe: blocking host syscalls still
  // get interrupted by the kernel (::syscall returns -EINTR, which propagates
  // to the JIT exactly as a real Linux kernel would); the queued signal then
  // gets delivered at the natural clean point when this guard destructs.
  // The destructor's InterruptFaultPage->Store(0) is what triggers delivery
  // when a deferred signal is pending -- the page is PROT_NONE in that case,
  // the store faults, and FEX's SIGSEGV handler (recognising the InterruptFaultPage
  // address) drains the deferred queue and resumes.
  //
  // Phase 1 (commit 8774c7dda) added InSyscallInfo bookkeeping. Phase 2
  // (today's d441d9869) made PPC64LE handle the InterruptFaultPage refcount-store
  // fault correctly. This Phase 3 closes the loop by actually arming the guard
  // at the right scope.
  FEXCore::DeferredSignalRefCountGuard SignalGuard(Frame->Thread);

  // FEX_HOSTFAULT_INJECT=<guest syscall nr>[,segv]: test hook for the
  // SignalDelegator host-fault gate. Raises a fault in FEX's own host code,
  // inside this deferred-signal section, whenever the guest makes that
  // syscall: a `trap` (SIGTRAP, the shape of every FEX assert) or, with
  // ",segv", a store through a null pointer (SIGSEGV). unittests/FEXLinuxTests
  // signal/hostfault_gate.cpp drives it with getppid. ",unwind" (PPC64LE) is
  // the null store with an unmapped return address above it, so the report's
  // own backtrace faults (run.sh's hostfault_report). One load and one
  // predictable compare per syscall when unset.
  if (Args->Argument[0] == HostFaultInjectSyscall) [[unlikely]] {
#ifdef ARCHITECTURE_ppc64le
    if (HostFaultInjectUnwind) {
      InjectHostFaultUnderUnmappedReturn();
    }
#endif
    if (HostFaultInjectSegv) {
      *reinterpret_cast<volatile uint32_t*>(8) = 0;
    } else {
      FEX_TRAP_EXECUTION;
    }
  }

  // FEX_SMCLAZYINVAL drain point (b): guest syscall entry.
  //
  // x86 requires a serializing event before cross-modified code may run, and a
  // syscall is the one every real guest actually uses; it is also the natural
  // bound on how long a same-thread patch may stay invisible in practice. The
  // drain must happen at entry (before the syscall body can, say, hand the page
  // to another thread or change its protection), not on the way out.
  //
  // Lock protocol: nothing is held here. The JIT has exited its block, no
  // shared CodeInvalidationMutex is outstanding, and the drain's own
  // ReleaseAllPendingSharedLocks is therefore a no-op. Taking the exclusive
  // CodeInvalidationMutex from inside a syscall body is what every mm-related
  // syscall already does (GuestMunmap et al. via InvalidateCodeRangeIfNecessary),
  // including under this same DeferredSignalRefCountGuard.
  //
  // Cost with the option off: one relaxed load of SMCLazyInvalEnabled.
  if (SMCLazyInvalActive()) {
    DrainSMCLazyDirtyPages(Frame->Thread, FEX::HLE::SMCLazy::DrainPoint::Syscall);
  }

  // Gate on the filter list here rather than inside ExecuteFilter: this call
  // sits on every syscall, and even ExecuteFilter's cache-probe wrapper costs
  // a frame. Most processes (including wine, which currently declines to
  // install its dispatch filter under FEX's low-address library layout) never
  // install any filter.
  if (!FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame)->Filters.empty()) [[unlikely]] {
    const auto SeccompResult = SeccompEmulator.ExecuteFilter(Frame, JITPC, Args);

    if (SeccompResult.EarlyReturn) {
      return SeccompResult.Result;
    }
  }

  if (Args->Argument[0] >= Definitions.size()) {
    return -ENOSYS;
  }

  auto& Def = Definitions[Args->Argument[0]];
  uint64_t Result {};
  switch (Def.NumArgs) {
  case 0: Result = std::invoke(Def.Ptr0, Frame); break;
  case 1: Result = std::invoke(Def.Ptr1, Frame, Args->Argument[1]); break;
  case 2: Result = std::invoke(Def.Ptr2, Frame, Args->Argument[1], Args->Argument[2]); break;
  case 3: Result = std::invoke(Def.Ptr3, Frame, Args->Argument[1], Args->Argument[2], Args->Argument[3]); break;
  case 4: Result = std::invoke(Def.Ptr4, Frame, Args->Argument[1], Args->Argument[2], Args->Argument[3], Args->Argument[4]); break;
  case 5:
    Result = std::invoke(Def.Ptr5, Frame, Args->Argument[1], Args->Argument[2], Args->Argument[3], Args->Argument[4], Args->Argument[5]);
    break;
  case 6:
    Result = std::invoke(Def.Ptr6, Frame, Args->Argument[1], Args->Argument[2], Args->Argument[3], Args->Argument[4], Args->Argument[5],
                         Args->Argument[6]);
    break;
  // for missing syscalls
  case 255: return std::invoke(Def.Ptr1, Frame, Args->Argument[0]);
  default:
    LOGMAN_MSG_A_FMT("Unhandled syscall: {}", Args->Argument[0]);
    return -1;
    break;
  }
#ifdef DEBUG_STRACE
  Strace(Args, Result);
#endif
  // powerpc has its own EDEADLOCK value; everything else matches asm-generic.
  return FEX::HLE::Arm64::ABI::HostResultToGuest(Result);
}

#ifdef DEBUG_STRACE
void SyscallHandler::Strace(FEXCore::HLE::SyscallArguments* Args, uint64_t Ret) {
  auto& Def = Definitions[Args->Argument[0]];
  switch (Def.NumArgs) {
  case 0: LogMan::Msg::DFmt(Def.StraceFmt.c_str(), Ret); break;
  case 1: LogMan::Msg::DFmt(Def.StraceFmt.c_str(), Args->Argument[1], Ret); break;
  case 2: LogMan::Msg::DFmt(Def.StraceFmt.c_str(), Args->Argument[1], Args->Argument[2], Ret); break;
  case 3: LogMan::Msg::DFmt(Def.StraceFmt.c_str(), Args->Argument[1], Args->Argument[2], Args->Argument[3], Ret); break;
  case 4: LogMan::Msg::DFmt(Def.StraceFmt.c_str(), Args->Argument[1], Args->Argument[2], Args->Argument[3], Args->Argument[4], Ret); break;
  case 5:
    LogMan::Msg::DFmt(Def.StraceFmt.c_str(), Args->Argument[1], Args->Argument[2], Args->Argument[3], Args->Argument[4], Args->Argument[5], Ret);
    break;
  case 6:
    LogMan::Msg::DFmt(Def.StraceFmt.c_str(), Args->Argument[1], Args->Argument[2], Args->Argument[3], Args->Argument[4], Args->Argument[5],
                      Args->Argument[6], Ret);
    break;
  default: break;
  }
}
#endif

uint64_t UnimplementedSyscall(FEXCore::Core::CpuStateFrame* Frame, uint64_t SyscallNumber) {
  ERROR_AND_DIE_FMT("Unhandled system call: {}", SyscallNumber);
  return -ENOSYS;
}

uint64_t UnimplementedSyscallSafe(FEXCore::Core::CpuStateFrame* Frame, uint64_t SyscallNumber) {
  return -ENOSYS;
}

void SyscallHandler::LockBeforeFork(FEXCore::Core::InternalThreadState* Thread) {
  TM.LockBeforeFork();
  Thread->CTX->LockBeforeFork(Thread);
  VMATracking.Mutex.lock();
}

void SyscallHandler::UnlockAfterFork(FEXCore::Core::InternalThreadState* LiveThread, bool Child) {
  if (Child) {
    // Code maps are closed upon fork in the child
    FM.SetProtectedCodeMapFD(-1);

    // glibc reinstalls its SETXID handler when the child first calls
    // pthread_create.  Re-arm NeedToCheckXID so we re-capture that handler
    // for the child — without this the first setuid() in a forked child can
    // run glibc native handler in JIT context and corrupt the SRA.
    EnableXIDCheck();

    VMATracking.Mutex.StealAndDropActiveLocks();

    // Held only for a few loads and stores, but possibly by a thread that is
    // not in the child.
    AddressSpaceLimitBusy.store(false, std::memory_order_relaxed);
  } else {
    VMATracking.Mutex.unlock();
  }

  CTX->UnlockAfterFork(LiveThread, Child);

  // Clear all the other threads that are being tracked
  TM.UnlockAfterFork(LiveThread, Child);
}

void SyscallHandler::RegisterTLSState(FEX::HLE::ThreadStateObject* Thread) {
  SignalDelegation->RegisterTLSState(Thread);
  ThunkHandler->RegisterTLSState(Thread);
}

void SyscallHandler::UninstallTLSState(FEX::HLE::ThreadStateObject* Thread) {
  SignalDelegation->UninstallTLSState(Thread);
}

static bool isHEX(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

fextl::unique_ptr<FEXCore::HLE::SourcecodeMap> SyscallHandler::GenerateMap(std::string_view GuestBinaryFile, std::string_view GuestBinaryFileId) {
  ELFParser GuestELF;

  if (!GuestELF.ReadElf(fextl::string(GuestBinaryFile))) {
    LogMan::Msg::DFmt("GenerateMap: '{}' is not an elf file?", GuestBinaryFile);
    return {};
  }

  struct stat GuestBinaryFileStat;

  if (stat(GuestBinaryFile.data(), &GuestBinaryFileStat)) {
    LogMan::Msg::DFmt("GenerateMap: failed to stat '{}'", GuestBinaryFile);
    return {};
  }

  const auto FexSrcPath = fextl::fmt::format("{}/fexsrc", FEXCore::Config::GetDataDirectory());

  if (!FHU::Filesystem::CreateDirectories(FexSrcPath)) {
    LogMan::Msg::DFmt("GenerateMap: failed to create_directories '{}'", FexSrcPath);
    return {};
  }

  auto GuestSourceFile = fextl::fmt::format("{}/{}.src", FexSrcPath, GuestBinaryFileId);

  struct stat GuestSourceFileStat;

  if (stat(GuestSourceFile.data(), &GuestSourceFileStat) != 0 || GuestBinaryFileStat.st_mtime > GuestSourceFileStat.st_mtime) {
    LogMan::Msg::DFmt("GenerateMap: Generating source for '{}'", GuestBinaryFile);
    auto command = fextl::fmt::format("x86_64-linux-gnu-objdump -SC \'{}\' > '{}'", GuestBinaryFile, GuestSourceFile);
    if (system(command.c_str()) != 0) {
      LogMan::Msg::DFmt("GenerateMap: '{}' failed", command);
      return {};
    }
  }

  const auto GuestIndexFile = fextl::fmt::format("{}/{}.idx", FexSrcPath, GuestBinaryFileId);
  struct stat GuestIndexFileStat;

  bool GenerateIndex = stat(GuestIndexFile.data(), &GuestIndexFileStat) != 0 || GuestSourceFileStat.st_mtime > GuestIndexFileStat.st_mtime;

  constexpr char SrcHeaderString[] = "fexsrcindex0";
  if (!GenerateIndex) {
    // Index file de-serialization
    LogMan::Msg::DFmt("GenerateMap: Reading index '{}'", GuestIndexFile);

    int FD = ::open(GuestIndexFile.c_str(), O_RDONLY | O_CLOEXEC);

    if (FD == -1) {
      LogMan::Msg::DFmt("GenerateMap: Failed to open '{}'", GuestIndexFile);
      goto DoGenerate;
    }

    //"fexsrcindex0"
    char filemagic[12];
    ::read(FD, filemagic, sizeof(filemagic));
    if (memcmp(filemagic, SrcHeaderString, sizeof(filemagic)) != 0) {
      LogMan::Msg::DFmt("GenerateMap: '{}' has invalid magic '{}'", GuestIndexFile, filemagic);
      close(FD);
      goto DoGenerate;
    }

    auto rv = fextl::make_unique<FEXCore::HLE::SourcecodeMap>();

    {
      auto len = rv->SourceFile.size();
      ::read(FD, (char*)&len, sizeof(len));
      rv->SourceFile.resize(len);
      ::read(FD, rv->SourceFile.data(), len);
    }

    {
      auto len = rv->SortedLineMappings.size();

      ::read(FD, (char*)&len, sizeof(len));

      rv->SortedLineMappings.resize(len);

      for (auto& Mapping : rv->SortedLineMappings) {
        ::read(FD, (char*)&Mapping.FileGuestBegin, sizeof(Mapping.FileGuestBegin));
        ::read(FD, (char*)&Mapping.FileGuestEnd, sizeof(Mapping.FileGuestEnd));
        ::read(FD, (char*)&Mapping.LineNumber, sizeof(Mapping.LineNumber));
      }
    }

    {
      auto len = rv->SortedSymbolMappings.size();

      ::read(FD, (char*)&len, sizeof(len));

      rv->SortedSymbolMappings.resize(len);

      for (auto& Mapping : rv->SortedSymbolMappings) {
        ::read(FD, (char*)&Mapping.FileGuestBegin, sizeof(Mapping.FileGuestBegin));
        ::read(FD, (char*)&Mapping.FileGuestEnd, sizeof(Mapping.FileGuestEnd));

        {
          auto len = Mapping.Name.size();
          ::read(FD, (char*)&len, sizeof(len));
          Mapping.Name.resize(len);
          ::read(FD, Mapping.Name.data(), len);
        }
      }
    }

    LogMan::Msg::DFmt("GenerateMap: Finished reading index");
    close(FD);
    return rv;
  } else {
// objdump output parsing,  index generation, index file serialization
DoGenerate:
    LogMan::Msg::DFmt("GenerateMap: Generating index for '{}'", GuestSourceFile);

    fextl::string SourceData;
    if (!FEXCore::FileLoading::LoadFile(SourceData, GuestSourceFile)) {
      LogMan::Msg::DFmt("GenerateMap: Failed to open '{}'", GuestSourceFile);
      return {};
    }
    fextl::istringstream Stream(SourceData);

    constexpr int USER_PERMS = S_IRWXU | S_IRWXG | S_IRWXO;
    int IndexStream = ::open(GuestIndexFile.c_str(), O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, USER_PERMS);

    if (IndexStream == -1) {
      LogMan::Msg::DFmt("GenerateMap: Failed to open '{}' for writing", GuestIndexFile);
      return {};
    }

    ::write(IndexStream, SrcHeaderString, strlen(SrcHeaderString));

    // objdump parsing
    fextl::string Line;
    int LineNum = 0;

    bool PreviousLineWasEmpty = false;

    uintptr_t LastSymbolOffset {};
    uintptr_t CurrentSymbolOffset {};
    fextl::string LastSymbolName;

    uintptr_t LastOffset {};
    uintptr_t CurrentOffset {};
    int LastOffsetLine;

    auto rv = fextl::make_unique<FEXCore::HLE::SourcecodeMap>();

    rv->SourceFile = std::move(GuestSourceFile);

    auto EndSymbol = [&] {
      if (LastSymbolOffset) {
        rv->SortedSymbolMappings.push_back({LastSymbolOffset, CurrentSymbolOffset, LastSymbolName});

        // LogMan::Msg::DFmt("Ended Symbol {} - {:x}...{:x}", LastSymbolName, LastSymbolOffset, CurrentSymbolOffset);
      }
      LastSymbolOffset = {};
    };

    auto EndLine = [&] {
      if (LastOffset) {
        rv->SortedLineMappings.push_back({LastOffset, CurrentOffset, LastOffsetLine});

        // LogMan::Msg::DFmt("Ended Line {} - {:x}...{:x}", LastOffsetLine, LastOffset, CurrentOffset);
      }
      LastOffset = {};
    };

    while (std::getline(Stream, Line)) {
      LineNum++;

      auto LineIsEmpty = Line.empty();

      if (LineIsEmpty) {
        PreviousLineWasEmpty = true;
      } else {

        // LogMan::Msg::DFmt("Line: '{}'", Line);

        if (isHEX(Line[0])) {
          fextl::string addr;
          int offs = 1;
          for (; offs < Line.size() && !isspace(Line[offs]); offs++)
            ;

          if (offs == Line.size()) {
            continue;
          }
          if (offs != 8 && offs != 16) {
            continue;
          }

          auto VAOffset = std::strtoul(Line.substr(0, offs).c_str(), nullptr, 16);

          auto FileOffset = GuestELF.VAToFile(VAOffset);

          if (FileOffset == 0) {
            LogMan::Msg::EFmt("File Offset {:x} did not map to file?! {}", VAOffset, Line);
          }

          CurrentSymbolOffset = FileOffset;

          if (PreviousLineWasEmpty) {
            EndSymbol();
          }
          LastSymbolOffset = CurrentSymbolOffset;

          for (; offs < Line.size() && Line[offs] != '<'; offs++)
            ;

          if (offs == Line.size()) {
            continue;
          }

          offs++;

          LastSymbolName = Line.substr(offs, Line.size() - 2 - offs);

          // LogMan::Msg::DFmt("Symbol {} @ {:x} -> Line {}", LastSymbolName, LastSymbolOffset, LineNum);
        } else if (isspace(Line[0])) {
          int offs = 1;
          for (; offs < Line.size() && isspace(Line[offs]); offs++)
            ;

          if (offs == Line.size()) {
            continue;
          }

          int start = offs;

          for (; offs < Line.size() && Line[offs] != ':'; offs++)
            ;

          if (offs == Line.size()) {
            continue;
          }

          if (Line[offs + 1] == '\t') {
            auto VAOffsetStr = Line.substr(start, offs - start);
            auto VAOffset = std::strtoul(VAOffsetStr.c_str(), nullptr, 16);
            auto FileOffset = GuestELF.VAToFile(VAOffset);
            if (FileOffset == 0) {
              LogMan::Msg::EFmt("File Offset {:x} did not map to file?! {}", VAOffset, Line);
            } else {
              if (LastOffset > FileOffset) {
                LogMan::Msg::EFmt("File Offset {:x} less than previous {:} ?!  {}", FileOffset, LastOffset, Line);
              }
              CurrentOffset = FileOffset;

              EndLine();

              LastOffset = CurrentOffset;
              LastOffsetLine = LineNum;
            }
          }
        }
        // something else -- keep going
      }
    }

    CurrentOffset = LastOffset + 4;
    CurrentSymbolOffset = CurrentOffset;

    EndSymbol();
    EndLine();

    // Index post processing - entires are sorted for faster lookups

    std::sort(rv->SortedLineMappings.begin(), rv->SortedLineMappings.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.FileGuestEnd <= rhs.FileGuestBegin; });

    std::sort(rv->SortedSymbolMappings.begin(), rv->SortedSymbolMappings.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.FileGuestEnd <= rhs.FileGuestBegin; });

    // Index serialization
    {
      auto len = rv->SourceFile.size();
      ::write(IndexStream, (const char*)&len, sizeof(len));
      ::write(IndexStream, rv->SourceFile.c_str(), len);
    }

    {
      auto len = rv->SortedLineMappings.size();

      ::write(IndexStream, (const char*)&len, sizeof(len));

      for (const auto& Mapping : rv->SortedLineMappings) {
        ::write(IndexStream, (const char*)&Mapping.FileGuestBegin, sizeof(Mapping.FileGuestBegin));
        ::write(IndexStream, (const char*)&Mapping.FileGuestEnd, sizeof(Mapping.FileGuestEnd));
        ::write(IndexStream, (const char*)&Mapping.LineNumber, sizeof(Mapping.LineNumber));
      }
    }

    {
      auto len = rv->SortedSymbolMappings.size();

      ::write(IndexStream, (char*)&len, sizeof(len));

      for (const auto& Mapping : rv->SortedSymbolMappings) {
        ::write(IndexStream, (const char*)&Mapping.FileGuestBegin, sizeof(Mapping.FileGuestBegin));
        ::write(IndexStream, (const char*)&Mapping.FileGuestEnd, sizeof(Mapping.FileGuestEnd));

        {
          auto len = Mapping.Name.size();
          ::write(IndexStream, (const char*)&len, sizeof(len));
          ::write(IndexStream, Mapping.Name.c_str(), len);
        }
      }
    }

    if (IndexStream != -1) {
      close(IndexStream);
    }

    LogMan::Msg::DFmt("GenerateMap: Finished generating index", GuestIndexFile);
    return rv;
  }
}

// Linux Mono runtime detection — flip MonoDetected when the guest opens a
// libmono / libmonosgen / libmonoboehm / mono-2.0-bdwgc shared library.
// Cheap atomic gate after first detection so the openat hot path stays fast.
static bool StartsWithNoCase(std::string_view Haystack, std::string_view Prefix) {
  if (Haystack.size() < Prefix.size()) {
    return false;
  }
  for (size_t i = 0; i < Prefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(Haystack[i])) != std::tolower(static_cast<unsigned char>(Prefix[i]))) {
      return false;
    }
  }
  return true;
}

bool SyscallHandler::IsMonoRuntimeLibraryPath(std::string_view pathname) {
  // Take the basename — everything after the last '/'.
  if (auto Slash = pathname.find_last_of('/'); Slash != std::string_view::npos) {
    pathname.remove_prefix(Slash + 1);
  }
  // Match known Mono runtime library prefixes.  Cheap prefix match, no regex.
  //
  // The Windows names matter as much as the Linux ones. A Unity title run under
  // wine loads its runtime as a PE, and the only Windows name here used to be
  // Unity 2017+'s mono-2.0-bdwgc: Unity 4 and 5 ship a plain "mono.dll", which
  // matched nothing, so MonoDetected never fired and every MonoHacks path --
  // the hook-based SMC scheme, the smaller JIT blocks, the spin-loop clamp --
  // stayed off for the entire Windows-Unity catalogue. Native Dex opens
  // libmono.so and reaches gameplay; the same game's Windows build opens
  // mono.dll and dies in MonoManager ReloadAssembly.
  //
  // Prefix-matching a basename is deliberately narrow: "mono.dll" does not
  // match MonoPosixHelper.dll or Mono.Security.dll, which are managed
  // assemblies rather than the runtime.
  return pathname.starts_with("libmonosgen-")   || // mainline mono runtime (sgen GC)
         pathname.starts_with("libmono-2.0")    || // older mono runtime
         pathname.starts_with("libmonoboehm-")  || // Boehm-GC mono variant
         pathname.starts_with("libmonobdwgc-")  || // Unity 2017+ / modern Unity runtime
         pathname.starts_with("libmono.so")     || // generic libmono (Unity 4/5)
         pathname.starts_with("mono.so") ||
         // Windows names are matched case-insensitively: these arrive through
         // wine from a case-insensitive filesystem view, so a title shipping
         // Mono.dll rather than mono.dll would otherwise go undetected. The
         // prefixes stay narrow enough that Mono.Security.dll and
         // MonoPosixHelper.dll -- managed assemblies, not the runtime -- do not
         // match.
         StartsWithNoCase(pathname, "mono-2.0-bdwgc") || // Unity 2017+ Windows-side name
         StartsWithNoCase(pathname, "mono-2.0-sgen") ||  // mono's own Windows build
         StartsWithNoCase(pathname, "mono.dll");         // Unity 4/5 Windows player
}

void SyscallHandler::MaybeDetectMonoFromPath(std::string_view pathname) {
  // Relaxed load is enough — we only need eventually-consistent short-circuit;
  // the first writer pays the cost of going through MarkMonoDetected once.
  if (MonoDetectionComplete.load(std::memory_order_relaxed)) {
    return;
  }
  // Skip the path check if MonoHacks isn't even configured — the detected
  // flag would have no consumers, so don't pay the strstr cost.
  FEX_CONFIG_OPT(MonoHacksConfig, MONOHACKS);
  if (!MonoHacksConfig()) {
    MonoDetectionComplete.store(true, std::memory_order_relaxed);
    return;
  }

  if (!IsMonoRuntimeLibraryPath(pathname)) {
    return;
  }

  // Windows gates the mono hacks on Multiblock with a large MaxInst, because the
  // scheme assumes every SMC site in the backpatcher can be hooked inside a
  // single recompiled block.  Apply the same gate here rather than half-enabling
  // the hacks under -O0-style configs.
  FEX_CONFIG_OPT(Multiblock, MULTIBLOCK);
  FEX_CONFIG_OPT(MaxInst, MAXINST);
  if (!Multiblock() || MaxInst() < 500) {
    if (!MonoDetectionComplete.exchange(true, std::memory_order_acq_rel)) {
      LogMan::Msg::IFmt("Mono runtime seen via '{}' but NOT applying mono hacks: "
                        "Multiblock with MaxInst >= 500 required (Multiblock={}, MaxInst={}).",
                        pathname, Multiblock(), MaxInst());
    }
    return;
  }

  // Mark only once.  compare_exchange ensures only the winning thread invokes
  // MarkMonoDetected; subsequent callers short-circuit.
  bool expected = false;
  if (MonoDetectionComplete.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    LogMan::Msg::IFmt("Mono runtime detected via '{}' — MonoHacks active.", pathname);
    CTX->MarkMonoDetected();
    MonoHacksActive.store(true, std::memory_order_release);
  }
}

namespace {
// FEX_MONO_DETECT: gates the statically-linked-Mono fallback signal (mono
// data-file opens -- mscorlib.dll / machine.config).  Default on.  Dynamic
// libmono*.so detection (MaybeDetectMonoFromPath / IsMonoRuntimeLibraryPath)
// is unaffected either way -- this only controls the *fallback*.
bool MonoDetectFallbackEnabled() {
  static const bool Enabled = [] {
    const char* p = getenv("FEX_MONO_DETECT");
    return !p || strtol(p, nullptr, 10) != 0;
  }();
  return Enabled;
}

// FEX_FORCE_MONO_DETECT: unconditionally treats the main executable as the
// mono runtime, bypassing both the dynamic-library and data-file signals.
// For experiments where neither signal is reachable -- default off.
bool ForceMonoDetectRequested() {
  static const bool Forced = [] {
    const char* p = getenv("FEX_FORCE_MONO_DETECT");
    return p && strtol(p, nullptr, 10) != 0;
  }();
  return Forced;
}
} // namespace

bool SyscallHandler::IsMonoDataFilePath(std::string_view Path) {
  // Require the match to land on a path-component boundary -- either the
  // whole path is the name, or the character immediately before it is '/'.
  // This is what keeps e.g. "custommscorlib.dll" from matching.
  auto EndsWithComponent = [](std::string_view P, std::string_view Name) {
    if (P.size() < Name.size() || !P.ends_with(Name)) {
      return false;
    }
    return P.size() == Name.size() || P[P.size() - Name.size() - 1] == '/';
  };
  return EndsWithComponent(Path, "mscorlib.dll") || EndsWithComponent(Path, "machine.config");
}

void SyscallHandler::ArmMonoFallbackRange(std::string_view Reason, std::string_view Detail) {
  // Dynamic-library detection (or an earlier fallback call) already owns a
  // range -- never move or re-register it.
  if (MonoHacksActive.load(std::memory_order_acquire) || MonoFallbackArmed.load(std::memory_order_acquire)) {
    return;
  }

  FEX_CONFIG_OPT(MonoHacksConfig, MONOHACKS);
  if (!MonoHacksConfig()) {
    return;
  }

  const uint64_t Base = MainExeBase.load(std::memory_order_relaxed);
  const uint64_t End = MainExeEnd.load(std::memory_order_relaxed);
  if (Base == 0 || End <= Base) {
    // The main executable's own range isn't known yet.  This can't happen
    // once the guest has started running (the main ELF finishes loading
    // before Execute() ever runs guest code), but bail defensively rather
    // than arming a bogus [0, 0) range; a later call can retry.
    return;
  }

  // Same Multiblock/MaxInst gate MaybeDetectMonoFromPath applies to the
  // dynamic-library path -- the backpatcher scheme assumes every SMC site
  // is hookable inside a single recompiled block.
  FEX_CONFIG_OPT(Multiblock, MULTIBLOCK);
  FEX_CONFIG_OPT(MaxInst, MAXINST);
  if (!Multiblock() || MaxInst() < 500) {
    if (!MonoFallbackArmed.exchange(true, std::memory_order_acq_rel)) {
      LogMan::Msg::IFmt("Mono runtime inferred from {} ('{}') but NOT applying mono hacks: "
                        "Multiblock with MaxInst >= 500 required (Multiblock={}, MaxInst={}).",
                        Reason, Detail, Multiblock(), MaxInst());
    }
    return;
  }

  // Claim the one-shot.  Whoever wins this is the only caller that mutates
  // MonoBase/MonoEnd/MonoHacksActive/MonoBackpatcherDetectionPending; the
  // range is immutable from here on.
  bool expected = false;
  if (!MonoFallbackArmed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }

  MonoBase.store(Base, std::memory_order_relaxed);
  MonoEnd.store(End, std::memory_order_relaxed);
  LogMan::Msg::IFmt("Mono runtime inferred from {} ('{}') — assuming a statically-linked runtime "
                    "and registering the main executable's own range {:#x}-{:#x} as the backpatcher "
                    "range (watching for the XCHG backpatcher block).",
                    Reason, Detail, Base, End);
  if (FEX::HLE::ThreadCensus::Enabled()) {
    FEX::HLE::ThreadCensus::OnMonoFallbackArmed(Reason, Detail, Base, End);
  }
  CTX->MarkMonoDetected();
  MonoHacksActive.store(true, std::memory_order_release);
  MonoBackpatcherDetectionPending.store(true, std::memory_order_release);
}

void SyscallHandler::MaybeForceMonoDetect() {
  if (MonoFallbackArmed.load(std::memory_order_acquire) || MonoHacksActive.load(std::memory_order_acquire)) {
    return;
  }
  if (!ForceMonoDetectRequested()) {
    return;
  }
  ArmMonoFallbackRange("POWERARM_FORCE_MONO_DETECT", "main executable");
}

void SyscallHandler::MaybeDetectMonoFallbackFromPath(std::string_view pathname) {
  // Cheap relaxed gate: false for every process that isn't mono (or has
  // MonoHacks configured off), and for every call after we're done looking.
  if (MonoFallbackDetectionComplete.load(std::memory_order_relaxed)) {
    return;
  }

  FEX_CONFIG_OPT(MonoHacksConfig, MONOHACKS);
  if (!MonoHacksConfig()) {
    MonoFallbackDetectionComplete.store(true, std::memory_order_relaxed);
    return;
  }

  // Dynamic-library detection already gives us a range; nothing left for the
  // fallback to do once that's happened.
  if (MonoHacksActive.load(std::memory_order_acquire)) {
    MonoFallbackDetectionComplete.store(true, std::memory_order_relaxed);
    return;
  }

  // FEX_FORCE_MONO_DETECT is checked unconditionally (independent of
  // FEX_MONO_DETECT, which only gates the path-signal half below) on every
  // openat/openat2 call until something arms the range -- by the first
  // guest syscall the main executable is already fully mapped, so this
  // effectively fires "at startup" from the guest's perspective.
  MaybeForceMonoDetect();

  if (!MonoHacksActive.load(std::memory_order_acquire) && MonoDetectFallbackEnabled() && IsMonoDataFilePath(pathname)) {
    ArmMonoFallbackRange("mono data file open", pathname);
  }

  if (MonoHacksActive.load(std::memory_order_acquire)) {
    MonoFallbackDetectionComplete.store(true, std::memory_order_relaxed);
  }
}

} // namespace FEX::HLE
