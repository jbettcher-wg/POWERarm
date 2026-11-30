// SPDX-License-Identifier: MIT
#include "VDSO_Emulation.h"

#include "Common/CPUInfo.h"
#include "LinuxSyscalls/Arm64/GuestVA.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/Utils/Threads.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/IR/IR.h>
#include <FEXCore/Utils/Allocator.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/MathUtils.h>
#include <FEXCore/Utils/SignalScopeGuards.h>
#include <FEXCore/Utils/TypeDefines.h>
#include <FEXCore/fextl/fmt.h>
#include <FEXCore/fextl/map.h>
#include <FEXHeaderUtils/Syscalls.h>

#include <array>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <filesystem>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>

namespace FEX::VDSO {
VDSOEntrypoints VDSOPointers {};
namespace VDSOHandlers {
  using TimeType = decltype(::time)*;
  using GetTimeOfDayType = decltype(::gettimeofday)*;
  using ClockGetTimeType = decltype(::clock_gettime)*;
  using ClockGetResType = decltype(::clock_getres)*;
  using GetCPUType = decltype(FHU::Syscalls::getcpu)*;
  using GetRandomType = ssize_t (*)(void*, size_t, uint32_t, void*, size_t);

  TimeType TimePtr;
  GetTimeOfDayType GetTimeOfDayPtr;
  ClockGetTimeType ClockGetTimePtr;
  ClockGetResType ClockGetResPtr;
  GetCPUType GetCPUPtr;
  GetRandomType GetRandomPtr;
} // namespace VDSOHandlers

// Published snapshot of the resolved (and, on ppc64le, shimmed) clock entry
// points, for the raw-syscall passthrough handlers. Filled at the very end of
// LoadHostVDSO(); see HostVDSOClocks in the header for the lifecycle rules.
static HostVDSOClocks HostClocks {};

using HandlerPtr = void (*)(void*);
namespace x64 {
  static uint64_t SyscallRet(uint64_t Result) {
    if (Result == -1) {
      return -errno;
    }
    return Result;
  }
  // glibc handlers
  namespace glibc {
    static void time(void* ArgsRV) {
      struct __attribute__((packed)) ArgsRV_t {
        time_t* a_0;
        uint64_t rv;
      }* args = reinterpret_cast<ArgsRV_t*>(ArgsRV);

      uint64_t Result = ::time(args->a_0);
      args->rv = SyscallRet(Result);
    }

    static void gettimeofday(void* ArgsRV) {
      struct __attribute__((packed)) ArgsRV_t {
        struct timeval* tv;
        struct timezone* tz;
        int rv;
      }* args = reinterpret_cast<ArgsRV_t*>(ArgsRV);

      int Result = ::gettimeofday(args->tv, args->tz);
      args->rv = SyscallRet(Result);
    }

    static void clock_gettime(void* ArgsRV) {
      struct __attribute__((packed)) ArgsRV_t {
        clockid_t clk_id;
        struct timespec* tp;
        int rv;
      }* args = reinterpret_cast<ArgsRV_t*>(ArgsRV);

      int Result = ::clock_gettime(args->clk_id, args->tp);
      args->rv = SyscallRet(Result);
    }

    static void clock_getres(void* ArgsRV) {
      struct __attribute__((packed)) ArgsRV_t {
        clockid_t clk_id;
        struct timespec* tp;
        int rv;
      }* args = reinterpret_cast<ArgsRV_t*>(ArgsRV);

      int Result = ::clock_getres(args->clk_id, args->tp);
      args->rv = SyscallRet(Result);
    }

    static void getcpu(void* ArgsRV) {
      struct __attribute__((packed)) ArgsRV_t {
        uint32_t* cpu;
        uint32_t* node;
        int rv;
      }* args = reinterpret_cast<ArgsRV_t*>(ArgsRV);

      int Result = FHU::Syscalls::getcpu(args->cpu, args->node);
      if (Result == 0 && args->cpu) {
        *args->cpu = FEX::CPUInfo::MapHostToGuestCPU(*args->cpu);
      }
      args->rv = SyscallRet(Result);
    }

    static void getrandom(void* ArgsRV) {
      struct vgetrandom_opaque_params {
        uint32_t size_of_opaque_state;
        uint32_t mmap_prot;
        uint32_t mmap_flags;
        uint32_t reserved[13];
      };
      static_assert(sizeof(vgetrandom_opaque_params) == sizeof(uint32_t[16]));

      struct __attribute__((packed)) ArgsRV_t {
        void* buffer;
        size_t len;
        uint32_t flags;
        vgetrandom_opaque_params* opaque_state;
        size_t opaque_len;
        ssize_t rv;
      }* args = reinterpret_cast<ArgsRV_t*>(ArgsRV);

      if (args->buffer == nullptr && args->len == 0 && args->flags == 0 && args->opaque_len == ~0ULL) [[unlikely]] {
        // Special case querying for flags
        // Since this is the syscall implementation, we need to return valid but unused data.
        // This will cause glibc to allocate a page of memory, but it ends up being unused.
        // GUEST: this size is handed to guest glibc, which mmaps it through the guest
        // mmap path. It is a guest-visible allocation size, not a host mapping length.
        args->opaque_state->size_of_opaque_state = FEXCore::Utils::FEX_GUEST_PAGE_SIZE;
        args->opaque_state->mmap_prot = PROT_NONE;
        args->opaque_state->mmap_flags = MAP_NORESERVE | MAP_ANONYMOUS | MAP_PRIVATE;
        args->rv = 0;
        return;
      }

      int Result = ::syscall(SYS_getrandom, args->buffer, args->len, args->flags);
      args->rv = SyscallRet(Result);
    }
  } // namespace glibc

  namespace VDSO {
    // VDSO handlers
    static void time(void* ArgsRV) {
      struct __attribute__((packed)) ArgsRV_t {
        time_t* a_0;
        uint64_t rv;
      }* args = reinterpret_cast<ArgsRV_t*>(ArgsRV);

      args->rv = VDSOHandlers::TimePtr(args->a_0);
    }

    static void gettimeofday(void* ArgsRV) {
      struct __attribute__((packed)) ArgsRV_t {
        struct timeval* tv;
        struct timezone* tz;
        int rv;
      }* args = reinterpret_cast<ArgsRV_t*>(ArgsRV);

      args->rv = VDSOHandlers::GetTimeOfDayPtr(args->tv, args->tz);
    }

    static void clock_gettime(void* ArgsRV) {
      struct __attribute__((packed)) ArgsRV_t {
        clockid_t clk_id;
        struct timespec* tp;
        int rv;
      }* args = reinterpret_cast<ArgsRV_t*>(ArgsRV);

      args->rv = VDSOHandlers::ClockGetTimePtr(args->clk_id, args->tp);
    }

    static void clock_getres(void* ArgsRV) {
      struct __attribute__((packed)) ArgsRV_t {
        clockid_t clk_id;
        struct timespec* tp;
        int rv;
      }* args = reinterpret_cast<ArgsRV_t*>(ArgsRV);

      args->rv = VDSOHandlers::ClockGetResPtr(args->clk_id, args->tp);
    }

    static void getcpu(void* ArgsRV) {
      struct __attribute__((packed)) ArgsRV_t {
        uint32_t* cpu;
        uint32_t* node;
        int rv;
      }* args = reinterpret_cast<ArgsRV_t*>(ArgsRV);

      const auto Result = VDSOHandlers::GetCPUPtr(args->cpu, args->node);
      if (Result == 0 && args->cpu) {
        *args->cpu = FEX::CPUInfo::MapHostToGuestCPU(*args->cpu);
      }
      args->rv = Result;
    }

    static void getrandom(void* ArgsRV) {
      struct __attribute__((packed)) ArgsRV_t {
        void* buffer;
        size_t len;
        uint32_t flags;
        void* opaque_state;
        size_t opaque_len;
        ssize_t rv;
      }* args = reinterpret_cast<ArgsRV_t*>(ArgsRV);

      args->rv = VDSOHandlers::GetRandomPtr(args->buffer, args->len, args->flags, args->opaque_state, args->opaque_len);
    }
  } // namespace VDSO

  HandlerPtr Handler_time = FEX::VDSO::x64::glibc::time;
  HandlerPtr Handler_gettimeofday = FEX::VDSO::x64::glibc::gettimeofday;
  HandlerPtr Handler_clock_gettime = FEX::VDSO::x64::glibc::clock_gettime;
  HandlerPtr Handler_clock_getres = FEX::VDSO::x64::glibc::clock_getres;
  HandlerPtr Handler_getcpu = FEX::VDSO::x64::glibc::getcpu;
  HandlerPtr Handler_getrandom = FEX::VDSO::x64::glibc::getrandom;
} // namespace x64

class VDSOParser final {
public:
  VDSOParser(const uint8_t* HeaderBase);

  void* FindSymbol(std::string_view Name) const {
    auto it = Symbols.find(Name);
    if (it == Symbols.end()) {
      return nullptr;
    }
    return it->second;
  }
private:
  fextl::map<std::string_view, void*> Symbols;
};

VDSOParser::VDSOParser(const uint8_t* HeaderBase) {
  // Minimal ELF parser that only knows how to scan for dynamic symbols from VDSO.
  auto Header = reinterpret_cast<const Elf64_Ehdr*>(HeaderBase);
  auto SectionHeaderOffset = Header->e_shoff;
  auto SectionHeaderCount = Header->e_shnum;
  auto SectionHeaders = reinterpret_cast<const Elf64_Shdr*>(&HeaderBase[SectionHeaderOffset]);

  // Scan for the symbol and string headers.
  const Elf64_Shdr* DynamicSymbolHeader {};
  const Elf64_Shdr* DynamicStringHeader {};
  for (size_t i = 0; i < SectionHeaderCount; ++i) {
    if (DynamicSymbolHeader && DynamicStringHeader) {
      // Found both headers.
      break;
    }

    if (SectionHeaders[i].sh_type == SHT_DYNSYM) {
      // Dynamic symbol header found.
      DynamicSymbolHeader = &SectionHeaders[i];
    }

    if (SectionHeaders[i].sh_type == SHT_STRTAB && SectionHeaders[i].sh_addr) {
      // Dynamic string header found.
      DynamicStringHeader = &SectionHeaders[i];
    }
  }

  if (!DynamicSymbolHeader || !DynamicStringHeader) {
    LogMan::Msg::DFmt("Couldn't parse host VDSO symbols. Falling back to glibc implementations.");
    return;
  }

  auto NumberOfDynamicSymbols = DynamicSymbolHeader->sh_size / DynamicSymbolHeader->sh_entsize;
  const char* DynamicStringTable = reinterpret_cast<const char*>(&HeaderBase[DynamicStringHeader->sh_offset]);

  // Scan all the symbols and populate the look-up table.
  for (size_t i = 0; i < NumberOfDynamicSymbols; ++i) {
    auto Offset = DynamicSymbolHeader->sh_offset + (i * DynamicSymbolHeader->sh_entsize);
    auto Symbol = reinterpret_cast<const Elf64_Sym*>(&HeaderBase[Offset]);

    if (Symbol->st_info != 0) {
      // Save the symbol.
      const char* Name = &DynamicStringTable[Symbol->st_name];
      auto SymbolPtr = HeaderBase + Symbol->st_value;
      Symbols[Name] = const_cast<void*>(static_cast<const void*>(SymbolPtr));
    }
  }
}

#ifdef ARCHITECTURE_ppc64le
// PowerPC64 Linux's vDSO (__kernel_clock_getres, __kernel_clock_gettime,
// __kernel_gettimeofday, __kernel_time, __kernel_getcpu) returns POSITIVE
// errno on error -- e.g. EINVAL=22 instead of -EINVAL. x86_64 callers and
// FEX's VDSO::* handlers expect 0 on success and -errno on failure. Adapt
// via thin sign-flipping shims installed in place of the raw kernel
// function pointers.
//
// Soundness: Linux MAX_ERRNO is 4095. Legitimate success returns from these
// functions are either 0 (clock_gettime, clock_getres, gettimeofday, getcpu)
// or seconds-since-epoch (time(), > 1.5e9 since 2017). Neither overlaps the
// errno space, so `r > 0 && r <= 4095` is a clean discriminant per-function.
// getrandom is excluded -- its byte-count return CAN fall in errno space, so
// it stays on the libc fallback.
namespace ppc_kernel_vdso {
  static VDSOHandlers::TimeType         RawTime         = nullptr;
  static VDSOHandlers::GetTimeOfDayType RawGetTimeOfDay = nullptr;
  static VDSOHandlers::ClockGetTimeType RawClockGetTime = nullptr;
  static VDSOHandlers::ClockGetResType  RawClockGetRes  = nullptr;
  static VDSOHandlers::GetCPUType       RawGetCPU       = nullptr;

  static constexpr int MAX_ERRNO_PPC = 4095;
  static inline int FlipErrno(int r) {
    return (r > 0 && r <= MAX_ERRNO_PPC) ? -r : r;
  }

  static time_t ShimTime(time_t* t) {
    return RawTime(t);
  }
  static int ShimGetTimeOfDay(struct timeval* tv, struct timezone* tz) {
    return FlipErrno(RawGetTimeOfDay(tv, tz));
  }
  static int ShimClockGetTime(clockid_t clk_id, struct timespec* tp) {
    return FlipErrno(RawClockGetTime(clk_id, tp));
  }
  static int ShimClockGetRes(clockid_t clk_id, struct timespec* tp) {
    return FlipErrno(RawClockGetRes(clk_id, tp));
  }
  static int32_t ShimGetCPU(uint32_t* cpu, uint32_t* node) {
    return FlipErrno(RawGetCPU(cpu, node));
  }
} // namespace ppc_kernel_vdso
#endif

void LoadHostVDSO() {
  // Linux gives the VDSO ELF header base in the auxv value AT_SYSINFO_EHDR.
  auto VDSOHeader = ::getauxval(AT_SYSINFO_EHDR);

  if (!VDSOHeader) {
    // We couldn't load VDSO, fallback to C implementations. Which will still be faster than emulated libc versions.
    LogMan::Msg::IFmt("linux-vdso implementation falling back to libc. Consider enabling VDSO in your kernel.");
    return;
  }

  auto VDSO = VDSOParser(reinterpret_cast<const uint8_t*>(VDSOHeader));

  auto SymbolPtr = VDSO.FindSymbol("__kernel_time");
  if (!SymbolPtr) {
    SymbolPtr = VDSO.FindSymbol("__vdso_time");
  }
  if (SymbolPtr) {
    VDSOHandlers::TimePtr = reinterpret_cast<VDSOHandlers::TimeType>(SymbolPtr);
    x64::Handler_time = x64::VDSO::time;
  }

  SymbolPtr = VDSO.FindSymbol("__kernel_gettimeofday");
  if (!SymbolPtr) {
    SymbolPtr = VDSO.FindSymbol("__vdso_gettimeofday");
  }

  if (SymbolPtr) {
    VDSOHandlers::GetTimeOfDayPtr = reinterpret_cast<VDSOHandlers::GetTimeOfDayType>(SymbolPtr);
    x64::Handler_gettimeofday = x64::VDSO::gettimeofday;
  }

  SymbolPtr = VDSO.FindSymbol("__kernel_clock_gettime");
  if (!SymbolPtr) {
    SymbolPtr = VDSO.FindSymbol("__vdso_clock_gettime");
  }

  if (SymbolPtr) {
    VDSOHandlers::ClockGetTimePtr = reinterpret_cast<VDSOHandlers::ClockGetTimeType>(SymbolPtr);
    x64::Handler_clock_gettime = x64::VDSO::clock_gettime;
  }

  SymbolPtr = VDSO.FindSymbol("__kernel_clock_getres");
  if (!SymbolPtr) {
    SymbolPtr = VDSO.FindSymbol("__vdso_clock_getres");
  }

  if (SymbolPtr) {
    VDSOHandlers::ClockGetResPtr = reinterpret_cast<VDSOHandlers::ClockGetResType>(SymbolPtr);
    x64::Handler_clock_getres = x64::VDSO::clock_getres;
  }

  SymbolPtr = VDSO.FindSymbol("__kernel_getcpu");
  if (!SymbolPtr) {
    SymbolPtr = VDSO.FindSymbol("__vdso_getcpu");
  }

  if (SymbolPtr) {
    VDSOHandlers::GetCPUPtr = reinterpret_cast<VDSOHandlers::GetCPUType>(SymbolPtr);
    x64::Handler_getcpu = x64::VDSO::getcpu;
  }

  SymbolPtr = VDSO.FindSymbol("__kernel_getrandom");
  if (!SymbolPtr) {
    SymbolPtr = VDSO.FindSymbol("__vdso_getrandom");
  }

  if (SymbolPtr) {
    VDSOHandlers::GetRandomPtr = reinterpret_cast<VDSOHandlers::GetRandomType>(SymbolPtr);
    x64::Handler_getrandom = x64::VDSO::getrandom;
    // 32-bit doesn't have getrandom vdso
  }

#ifdef ARCHITECTURE_ppc64le
  // The PPC kernel vDSO uses the +errno return convention. Wrap each populated
  // pointer in a sign-flipping shim so callers see the standard 0/-errno
  // convention that FEX's VDSO::* handlers expect. See ppc_kernel_vdso above.
  // getrandom is NOT shimmed -- its byte-count return overlaps errno space.
  // reinterpret_cast bridges the difference between our shim signatures
  // (non-restricted, non-noexcept, clockid_t-aliased) and the strict glibc
  // function-pointer types in VDSOHandlers. The underlying ABI matches.
  uint32_t ShimmedCount = 0;
  if (VDSOHandlers::TimePtr) {
    ppc_kernel_vdso::RawTime = VDSOHandlers::TimePtr;
    VDSOHandlers::TimePtr = reinterpret_cast<VDSOHandlers::TimeType>(&ppc_kernel_vdso::ShimTime);
    ++ShimmedCount;
  }
  if (VDSOHandlers::GetTimeOfDayPtr) {
    ppc_kernel_vdso::RawGetTimeOfDay = VDSOHandlers::GetTimeOfDayPtr;
    VDSOHandlers::GetTimeOfDayPtr = reinterpret_cast<VDSOHandlers::GetTimeOfDayType>(&ppc_kernel_vdso::ShimGetTimeOfDay);
    ++ShimmedCount;
  }
  if (VDSOHandlers::ClockGetTimePtr) {
    ppc_kernel_vdso::RawClockGetTime = VDSOHandlers::ClockGetTimePtr;
    VDSOHandlers::ClockGetTimePtr = reinterpret_cast<VDSOHandlers::ClockGetTimeType>(&ppc_kernel_vdso::ShimClockGetTime);
    ++ShimmedCount;
  }
  if (VDSOHandlers::ClockGetResPtr) {
    ppc_kernel_vdso::RawClockGetRes = VDSOHandlers::ClockGetResPtr;
    VDSOHandlers::ClockGetResPtr = reinterpret_cast<VDSOHandlers::ClockGetResType>(&ppc_kernel_vdso::ShimClockGetRes);
    ++ShimmedCount;
  }
  if (VDSOHandlers::GetCPUPtr) {
    ppc_kernel_vdso::RawGetCPU = VDSOHandlers::GetCPUPtr;
    VDSOHandlers::GetCPUPtr = reinterpret_cast<VDSOHandlers::GetCPUType>(&ppc_kernel_vdso::ShimGetCPU);
    ++ShimmedCount;
  }
  // getrandom intentionally left raw -> stays on the libc fallback handler.
  if (VDSOHandlers::GetRandomPtr) {
    VDSOHandlers::GetRandomPtr = nullptr;
    x64::Handler_getrandom = x64::glibc::getrandom;
  }
  LogMan::Msg::IFmt("PPC64LE: kernel vDSO fast-path enabled via sign-flipping shims ({} of 5 symbols)", ShimmedCount);
#endif

  // Publish the resolved clock entry points for the raw-syscall passthrough
  // handlers. Must be the LAST thing this function does: on ppc64le the
  // pointers above are rewritten in place to the sign-flipping shims, and it
  // is the shims -- not the bare kernel entries -- that carry the negative-
  // errno convention the passthrough handlers return. Snapshotting earlier
  // would hand out raw kernel pointers whose +errno returns would be read as
  // enormous positive success values. See HostVDSOClocks in the header.
  HostClocks.ClockGetTime = VDSOHandlers::ClockGetTimePtr;
  HostClocks.ClockGetRes  = VDSOHandlers::ClockGetResPtr;
  HostClocks.GetTimeOfDay = VDSOHandlers::GetTimeOfDayPtr;
  HostClocks.Time         = VDSOHandlers::TimePtr;
}

const HostVDSOClocks& GetHostVDSOClocks() {
  return HostClocks;
}

static std::array<FEXCore::IR::ThunkDefinition, 7> VDSODefinitions = {{
  {
    // sha256(libVDSO:time)
    {0x37, 0x63, 0x46, 0xb0, 0x79, 0x06, 0x5f, 0x9d, 0x00, 0xb6, 0x8d, 0xfd, 0x9e, 0x4a, 0x62, 0xcd,
     0x1e, 0x6c, 0xcc, 0x22, 0xcd, 0xb2, 0xc0, 0x17, 0x7d, 0x42, 0x6a, 0x40, 0xd1, 0xeb, 0xfa, 0xe0},
    nullptr,
  },
  {
    // sha256(libVDSO:gettimeofday)
    {0x77, 0x2a, 0xde, 0x1c, 0x13, 0x2d, 0xe9, 0x48, 0xaf, 0xe0, 0xba, 0xcc, 0x6a, 0x89, 0xff, 0xca,
     0x4a, 0xdc, 0xd5, 0x63, 0x2c, 0xc5, 0x62, 0x8b, 0x5d, 0xde, 0x0b, 0x15, 0x35, 0xc6, 0xc7, 0x14},
    nullptr,
  },
  {
    // sha256(libVDSO:clock_gettime)
    {0x3c, 0x96, 0x9b, 0x2d, 0xc3, 0xad, 0x2b, 0x3b, 0x9c, 0x4e, 0x4d, 0xca, 0x1c, 0xe8, 0x18, 0x4a,
     0x12, 0x8a, 0xe4, 0xc1, 0x56, 0x92, 0x73, 0xce, 0x65, 0x85, 0x5f, 0x65, 0x7e, 0x94, 0x26, 0xbe},
    nullptr,
  },

  {
    // sha256(libVDSO:clock_gettime64)
    {0xba, 0xe9, 0x6d, 0x30, 0xc0, 0x68, 0xc6, 0xd7, 0x59, 0x04, 0xf7, 0x10, 0x06, 0x72, 0x88, 0xfd,
     0x4c, 0x57, 0x0f, 0x31, 0xa5, 0xea, 0xa9, 0xb9, 0xd3, 0x8d, 0x03, 0x81, 0x50, 0x16, 0x22, 0x71},
    nullptr,
  },

  {
    // sha256(libVDSO:clock_getres)
    {0xe4, 0xa1, 0xf6, 0x23, 0x35, 0xae, 0xb7, 0xb6, 0xb0, 0x37, 0xc5, 0xc3, 0xa3, 0xfd, 0xbf, 0xa2,
     0xa1, 0xc8, 0x95, 0x78, 0xe5, 0x76, 0x86, 0xdb, 0x3e, 0x6c, 0x54, 0xd5, 0x02, 0x60, 0xd8, 0x6d},
    nullptr,
  },
  {
    // sha256(libVDSO:getcpu)
    {0x39, 0x83, 0x39, 0x36, 0x0f, 0x68, 0xd6, 0xfc, 0xc2, 0x3a, 0x97, 0x11, 0x85, 0x09, 0xc7, 0x25,
     0xbb, 0x50, 0x49, 0x55, 0x6b, 0x0c, 0x9f, 0x50, 0x37, 0xf5, 0x9d, 0xb0, 0x38, 0x58, 0x57, 0x12},
    nullptr,
  },
  {
    // sha256(libVDSO:getrandom)
    {0xf8, 0x03, 0xe2, 0x70, 0xe3, 0xf1, 0xbb, 0xc1, 0x7d, 0xa7, 0x8b, 0xb3, 0x1f, 0x3e, 0xbd, 0xc6,
     0x8a, 0x50, 0xd3, 0x4a, 0x1f, 0xb3, 0x4b, 0x7e, 0x32, 0xcb, 0x1e, 0x18, 0x3b, 0x7c, 0xeb, 0x4b},
    nullptr,
  },
}};

void LoadGuestVDSOSymbols(char* VDSOBase) {
  using ELFHeaderType = Elf64_Ehdr;
  using ELFSHeaderType = Elf64_Shdr;
  using ELFSymbolType = Elf64_Sym;
  constexpr auto ELFClass = ELFCLASS64;
  constexpr auto ELFMachine = EM_AARCH64;

  // We need to load symbols we care about.
  auto Header = reinterpret_cast<const ELFHeaderType*>(VDSOBase);

  // Check ELF magic.
  if (Header->e_ident[EI_MAG0] != ELFMAG0 || Header->e_ident[EI_MAG1] != ELFMAG1 || Header->e_ident[EI_MAG2] != ELFMAG2 ||
      Header->e_ident[EI_MAG3] != ELFMAG3) {
    return;
  }

  // Check ELF class and Machine.
  if (Header->e_ident[EI_CLASS] != ELFClass || Header->e_machine != ELFMachine) {
    return;
  }

  // First walk the section headers to find the symbol table.
  auto RawShdrs = reinterpret_cast<const ELFSHeaderType*>(VDSOBase + Header->e_shoff);

  const auto StrHeader = &RawShdrs[Header->e_shstrndx];
  const char* SHStrings = VDSOBase + StrHeader->sh_offset;

  struct SymbolTypes {
    const char* name;
    int sh_type;
  };

  constexpr std::array<SymbolTypes, 2> symbol_table_names = {{{".dynsym", SHT_DYNSYM}, {".symtab", SHT_SYMTAB}}};

  for (auto sym_table : symbol_table_names) {
    const ELFSHeaderType* SymTableHeader {};
    const ELFSHeaderType* StringTableHeader {};

    for (size_t i = 0; i < Header->e_shnum; ++i) {
      const auto& Header = RawShdrs[i];
      if (Header.sh_type == sym_table.sh_type && strcmp(&SHStrings[Header.sh_name], sym_table.name) == 0) {
        SymTableHeader = &Header;
        StringTableHeader = &RawShdrs[SymTableHeader->sh_link];
        break;
      }
    }

    if (!SymTableHeader) {
      // Couldn't find symbol table
      continue;
    }

    const char* StrTab = VDSOBase + StringTableHeader->sh_offset;
    size_t NumSymbols = SymTableHeader->sh_size / SymTableHeader->sh_entsize;

    for (size_t i = 0; i < NumSymbols; ++i) {
      uint64_t offset = SymTableHeader->sh_offset + i * SymTableHeader->sh_entsize;
      auto Symbol = reinterpret_cast<const ELFSymbolType*>(VDSOBase + offset);
      if (ELF32_ST_VISIBILITY(Symbol->st_other) != STV_HIDDEN && Symbol->st_value != 0) {
        const char* Name = &StrTab[Symbol->st_name];
        if (Name[0] != '\0') {
          if (strcmp(Name, "__kernel_sigreturn") == 0) {
            VDSOPointers.VDSO_kernel_sigreturn = VDSOBase + Symbol->st_value;
          } else if (strcmp(Name, "__kernel_rt_sigreturn") == 0) {
            VDSOPointers.VDSO_kernel_rt_sigreturn = VDSOBase + Symbol->st_value;
          } else if (strcmp(Name, "__fex_callback_ret") == 0) {
            VDSOPointers.VDSO_FEX_CallbackRET = VDSOBase + Symbol->st_value;
          }
        }
      }
    }
  }
}

void LoadFEXGeneratedCode(FEXCore::Core::InternalThreadState* Thread, VDSOMapping* Mapping, FEX::HLE::SyscallHandler* const Handler) {
  if (VDSOPointers.VDSO_FEX_CallbackRET && VDSOPointers.VDSO_kernel_rt_sigreturn) {
    // Unnecessary if all VDSO paths have already been loaded.
    return;
  }

  // Hardcoded to one page for now
  auto PageSize = sysconf(_SC_PAGESIZE);
  PageSize = PageSize > 0 ? PageSize : static_cast<long>(FEXCore::HostPage::Size());
  Mapping->X86GeneratedCodeSize = PageSize;

  auto Result = Handler->GuestMmap(true, Thread, nullptr, Mapping->X86GeneratedCodeSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (!FEX::HLE::HasSyscallError(Result)) {
    Mapping->X86GeneratedCodePtr = Result;
  }

  // Can't do anything about this
  // Here's hoping the application doesn't use signals
  if (!Mapping->X86GeneratedCodePtr) {
    return;
  }

  FEXCore::Allocator::VirtualName("POWERarmMem_Misc", Mapping->X86GeneratedCodePtr, Mapping->X86GeneratedCodeSize);

  size_t CurrentCodeOffset {};
  if (!VDSOPointers.VDSO_FEX_CallbackRET) {
    // ThunkCallbackRet: where a host->guest callback's X30 points. The A64
    // frontend translates this word, at this address only, as CallbackReturn
    // (TranslateBranchSystem.cpp IRBuilder::HLT); anywhere else it is a HLT
    // and raises SIGILL.
    constexpr std::array<uint32_t, 1> CallbackRetCode = {
      0xd441e7c0, // hlt #0x0f3e
    };

    VDSOPointers.VDSO_FEX_CallbackRET = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(Mapping->X86GeneratedCodePtr) + CurrentCodeOffset);
    memcpy(VDSOPointers.VDSO_FEX_CallbackRET, CallbackRetCode.data(), sizeof(CallbackRetCode));
    CurrentCodeOffset += sizeof(CallbackRetCode);
  }

  if (!VDSOPointers.VDSO_kernel_rt_sigreturn) {
    // arm64 has no SA_RESTORER convention in its libcs: glibc and musl leave
    // sa_restorer NULL and the kernel points x30 at the vDSO's
    // __kernel_rt_sigreturn (arch/arm64/kernel/vdso/sigreturn.S). Without a
    // guest vDSO, provide the same code here. The NOP ahead of the symbol is
    // the kernel's unwinder marker.
    constexpr std::array<uint32_t, 3> RTSigReturnCode = {
      0xd503201f, // nop
      0xd2801168, // mov x8, #139 (__NR_rt_sigreturn)
      0xd4000001, // svc #0
    };
    CurrentCodeOffset = FEXCore::AlignUp(CurrentCodeOffset, 4);
    const auto Base = reinterpret_cast<uintptr_t>(Mapping->X86GeneratedCodePtr) + CurrentCodeOffset;
    memcpy(reinterpret_cast<void*>(Base), RTSigReturnCode.data(), sizeof(RTSigReturnCode));
    VDSOPointers.VDSO_kernel_rt_sigreturn = reinterpret_cast<void*>(Base + sizeof(uint32_t));
    CurrentCodeOffset += sizeof(RTSigReturnCode);
  }

  Handler->GuestMprotect(Thread, Mapping->X86GeneratedCodePtr, Mapping->X86GeneratedCodeSize, PROT_READ | PROT_EXEC);
}

void UnloadVDSOMapping(FEXCore::Core::InternalThreadState* Thread, FEX::HLE::SyscallHandler* const Handler, const VDSOMapping& Mapping) {
  if (Mapping.VDSOBase) {
    Handler->GuestMunmap(Thread, Mapping.VDSOBase, Mapping.VDSOSize);
  }

  if (Mapping.X86GeneratedCodePtr) {
    Handler->GuestMunmap(Thread, Mapping.X86GeneratedCodePtr, Mapping.X86GeneratedCodeSize);
  }
}

VDSOMapping LoadVDSOThunks(FEXCore::Core::InternalThreadState* Thread, FEX::HLE::SyscallHandler* const Handler) {
  VDSOMapping Mapping {};
  FEX_CONFIG_OPT(ThunkGuestLibs, THUNKGUESTLIBS);
  fextl::string ThunkGuestPath = ThunkGuestLibs();
  while (ThunkGuestPath.ends_with('/')) {
    ThunkGuestPath.pop_back();
  }
  // The arm64 guest vDSO (ThunkLibs/libVDSO): __kernel_clock_gettime,
  // __kernel_gettimeofday and __kernel_clock_getres as guest->host thunks, and
  // __kernel_rt_sigreturn. Without it no AT_SYSINFO_EHDR is passed and guest
  // libcs make the clock syscalls.
  //
  // The file name is deliberately not the inherited libVDSO-guest.so. Every
  // POWERarm build before the HLT #0x0F3F thunk marker maps any AArch64 file of
  // that name and then SIGILLs on the guest's first clock read, and old
  // emulators stay in service: binfmt runs the promoted stable build for every
  // guest child process, and a POWERARM_THUNKGUESTLIBS in the environment
  // reaches those children too.
  int VDSOFD = -1;
  auto TryOpen = [&](std::string_view Path) -> bool {
    fextl::string NullTerminated(Path);
    int FD = ::open(NullTerminated.c_str(), O_RDONLY);
    if (FD == -1) {
      return false;
    }
    // An x86 guest vDSO from a fastppcx86 install must never be mapped into an
    // arm64 guest.
    Elf64_Ehdr Header {};
    if (::pread(FD, &Header, sizeof(Header), 0) != sizeof(Header) || memcmp(Header.e_ident, ELFMAG, SELFMAG) != 0 ||
        Header.e_ident[EI_CLASS] != ELFCLASS64 || Header.e_machine != EM_AARCH64) {
      LogMan::Msg::IFmt("Ignoring {}: not an AArch64 ELF", NullTerminated);
      close(FD);
      return false;
    }
    VDSOFD = FD;
    return true;
  };

  if (!ThunkGuestPath.empty()) {
    TryOpen(fextl::fmt::format("{}/libVDSO-a64-guest.so", ThunkGuestPath));
  }

  // Fallback: look relative to POWERarm executable in build or install layouts
  if (VDSOFD == -1) {
    std::error_code EC;
    auto ExePath = std::filesystem::read_symlink("/proc/self/exe", EC);
    if (!EC) {
      auto ExeDir = ExePath.parent_path();
      auto Prefix = ExeDir.parent_path();
      std::array<std::filesystem::path, 4> Candidates = {
        Prefix / "Guest" / "libVDSO-a64-guest.so",
        Prefix / "GuestThunks" / "libVDSO-a64-guest.so",
        Prefix / "share" / "powerarm" / "GuestThunks" / "libVDSO-a64-guest.so",
        Prefix / "lib" / "powerarm" / "GuestThunks" / "libVDSO-a64-guest.so",
      };
      for (const auto& Cand : Candidates) {
        if (TryOpen(Cand.native())) {
          break;
        }
      }
    }
  }

  // Always resolve host vDSO symbols (__kernel_clock_gettime, etc.) up front so
  // Passthrough.cpp's raw-syscall ShimClockGetTime fast path works even when
  // libVDSO-a64-guest.so is absent or ThunkGuestLibs is unconfigured.
  LoadHostVDSO();

  if (VDSOFD != -1) {
    // Get file size
    Mapping.VDSOSize = lseek(VDSOFD, 0, SEEK_END);

    if (Mapping.VDSOSize >= std::min(sizeof(Elf32_Ehdr), sizeof(Elf64_Ehdr))) {
      // Reset to beginning
      lseek(VDSOFD, 0, SEEK_SET);
      // HOST: this length reaches a real file-backed mmap through GuestMmap; the guest
      // observes the (larger) rounded size, which is legal because a host page is always
      // a multiple of the guest page.
      Mapping.VDSOSize = FEXCore::HostPage::AlignUp(Mapping.VDSOSize);

      // Calculate the highest point the vdso could go: the top of the guest VA.
      uint64_t VDSOHint = FEX::HLE::Arm64::GuestVA::Limit() - Mapping.VDSOSize;

      auto PageSize = sysconf(_SC_PAGESIZE);
      PageSize = PageSize > 0 ? PageSize : static_cast<long>(FEXCore::HostPage::Size());

      // Protect the main thread host stack and its growth range from being
      // collided into by the vDSO mapping.
      const auto HostStack = FEX::LinuxEmulation::Threads::ReserveMainThreadStack();

      // Scan top down and try to allocate a location
      void* VDSOPointerBase {};
      do {
        if (HostStack.GuardBase > Mapping.VDSOSize && VDSOHint < HostStack.Top && VDSOHint + Mapping.VDSOSize > HostStack.GuardBase) {
          VDSOHint = HostStack.GuardBase - Mapping.VDSOSize;
        }
        VDSOPointerBase = Handler->GuestMmap(true, Thread, reinterpret_cast<void*>(VDSOHint), Mapping.VDSOSize, PROT_READ | PROT_EXEC,
                                             MAP_FIXED_NOREPLACE | MAP_SHARED, VDSOFD, 0);
        // Scan-downward until we fit.
        VDSOHint -= PageSize;
      } while (FEX::HLE::HasSyscallError(VDSOPointerBase) && static_cast<int64_t>(VDSOHint) > 0);

      if (FEX::HLE::HasSyscallError(VDSOPointerBase)) {
        LogMan::Msg::EFmt("Couldn't Map VDSO");
        close(VDSOFD);
        return {};
      }

      Mapping.VDSOBase = VDSOPointerBase;
    }
    close(VDSOFD);

    if (!Mapping.VDSOBase) {
      return {};
    }

    LoadGuestVDSOSymbols(reinterpret_cast<char*>(Mapping.VDSOBase));
  }

  // If VDSO couldn't find sigreturn then FEX needs to provide unique implementations.
  LoadFEXGeneratedCode(Thread, &Mapping, Handler);

  VDSODefinitions[0].ThunkFunction = FEX::VDSO::x64::Handler_time;
  VDSODefinitions[1].ThunkFunction = FEX::VDSO::x64::Handler_gettimeofday;
  VDSODefinitions[2].ThunkFunction = FEX::VDSO::x64::Handler_clock_gettime;
  VDSODefinitions[3].ThunkFunction = FEX::VDSO::x64::Handler_clock_gettime;
  VDSODefinitions[4].ThunkFunction = FEX::VDSO::x64::Handler_clock_getres;
  VDSODefinitions[5].ThunkFunction = FEX::VDSO::x64::Handler_getcpu;
  VDSODefinitions[6].ThunkFunction = FEX::VDSO::x64::Handler_getrandom;

  return Mapping;
}

uint64_t GetVSyscallEntry(const void* VDSOBase) {
  if (!VDSOBase) {
    return 0;
  }

  // Extract the vsyscall location from the VDSO header.
  auto Header = reinterpret_cast<const Elf32_Ehdr*>(VDSOBase);

  if (Header->e_entry) {
    return reinterpret_cast<uint64_t>(VDSOBase) + Header->e_entry;
  }

  return 0;
}

const std::span<FEXCore::IR::ThunkDefinition> GetVDSOThunkDefinitions() {
  return std::span(VDSODefinitions.begin(), VDSODefinitions.end());
}

const VDSOEntrypoints& GetVDSOSymbols() {
  return VDSOPointers;
}
} // namespace FEX::VDSO
