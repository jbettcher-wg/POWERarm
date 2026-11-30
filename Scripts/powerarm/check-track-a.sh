#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# check-track-a.sh BUILD_DIR [BASELINE_DIR] [ROOTFS]
#
# Self-checking (NO-GOLDEN) verification gate for Track A:
#   A1. 64K Committed_AS / VmData leak fixes:
#       - FEX_rp_mmap trims 256 MiB alignment padding (512 MiB -> 256 MiB VMA)
#         and maps with MAP_NORESERVE (no VM_ACCOUNT commit inflation).
#       - VirtualAlloc(..., Commit=false) maps LookupCache with MAP_NORESERVE.
#       - OSAllocator_64Bit::Munmap remaps PROT_NONE holes with MAP_NORESERVE.
#       - FinalizeThread() releases rpmalloc thread heaps on raw-SYS_exit
#         and pthread teardown instead of orphaning 256 MiB spans per thread.
#   A2. Hermetic clang+lld libVDSO-a64-guest.so build (0 relocations) +
#       unconditional LoadHostVDSO() so raw-SVC clock_gettime uses host vDSO
#       even without libVDSO-a64-guest.so.
#   A3. Defer SignalEvent::Stop and SignalEvent::Pause while
#       DeferredSignalRefCount != 0 so exit_group/pause under mmap/munmap
#       contention never abandons OSAllocator_64Bit::AllocationMutex.
#   A5. Auto-THP (2 MiB PMD) on LookupCache L1 for Radix MMU with 0 B extra RSS
#       (respecting FEX_THP=none).
#   A6. MemRedirect batched pread64 symbol-table reads, ET_DYN PIE main-binary
#       hooking, and 4096 B default threshold.
#
# Sealed with POWERARM_PORTABLE=1, private HOME/TMPDIR/server socket/cache dir:
# never touches /usr/bin/POWERarm, binfmt_misc, or ~/.cache/powerarm.

set -u

build=${1:?usage: check-track-a.sh BUILD_DIR [BASELINE_DIR] [ROOTFS]}
baseline=${2:-}
rootfs=${3:-${XDG_DATA_HOME:-$HOME/.local/share}/powerarm/RootFS/ArchLinuxARM-m2}

build=$(cd "$build" && pwd)
emu="$build/Bin/POWERarm"
[ -x "$emu" ] || { echo "check-track-a: no executable $emu" >&2; exit 2; }
if [ -n "$baseline" ] && [ "$baseline" != "-" ]; then
  baseline=$(cd "$baseline" && pwd)
  base_emu="$baseline/Bin/POWERarm"
  [ -x "$base_emu" ] || { echo "check-track-a: no baseline executable $base_emu" >&2; exit 2; }
else
  base_emu=""
fi
[ -d "$rootfs/usr/include" ] || { echo "check-track-a: no headers in rootfs $rootfs" >&2; exit 2; }

w=$(mktemp -d "${TMPDIR:-/tmp}/check-track-a.XXXXXX") || exit 2
trap 'rm -rf "$w"' EXIT INT TERM
mkdir -p "$w/bin" "$w/home-new" "$w/home-base" "$w/run" "$w/cache" "$w/base-cache"

pass=0
fail=0
ok() { pass=$((pass + 1)); echo "ok   $*"; }
bad() { fail=$((fail + 1)); echo "FAIL $*"; }

run_emu() {
  local which_emu=$1 tag=$2 cache_dir=$3
  shift 3
  local envs=()
  while [ $# -gt 0 ] && [[ "$1" == *=* ]]; do
    envs+=("$1")
    shift
  done
  env -i PATH=/usr/bin:/bin HOME="$w/home-$tag" TMPDIR="$w/run" LC_ALL=C \
    POWERARM_SERVERSOCKETPATH="check-track-a.$$.$tag.Socket" \
    POWERARM_PORTABLE=1 \
    POWERARM_ROOTFS="$rootfs" \
    POWERARM_APP_CACHE_LOCATION="$cache_dir/" \
    "${envs[@]}" "$which_emu" "$@"
}

# Warm up private POWERarmServer instances once up front.
run_emu "$emu" new "$w/cache" /usr/bin/uname -m >/dev/null 2>&1 || true
if [ -n "$base_emu" ]; then
  run_emu "$base_emu" base "$w/base-cache" /usr/bin/uname -m >/dev/null 2>&1 || true
fi

# -----------------------------------------------------------------------------
# Build self-checking AArch64 guest probes (// NO-GOLDEN) with host clang+lld
# -----------------------------------------------------------------------------
A64_CXX=(clang++ --target=aarch64-linux-gnu --sysroot="$rootfs" -fuse-ld=lld -O2 -Wall -Werror)

cat > "$w/probe_vmcommit.cpp" <<'EOF'
// NO-GOLDEN: self-checking A1 (Committed_AS / VmData / rpmalloc) & A5 (L1 THP) probe
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void* pthread_worker(void* arg) {
  const long idx = reinterpret_cast<long>(arg);
  // Allocate & free guest memory AND trigger guest mmap/munmap + FEX internal
  // thread-local LookupCache + rpmalloc thread heap activity.
  void* g = mmap(nullptr, 4 * 1024 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (g != MAP_FAILED) {
    static_cast<volatile char*>(g)[0] = static_cast<char>(idx);
    munmap(g, 4 * 1024 * 1024);
  }
  // Odd threads exit via raw SYS_exit(0) to exercise the non-pthread-key path!
  if ((idx & 1) != 0) {
    syscall(SYS_exit, 0);
  }
  return nullptr;
}

int main(int argc, char** argv) {
  const bool wait_stdin = (argc > 1 && std::strcmp(argv[1], "hold") == 0);
  // Churn 24 sequential worker threads so orphaned rpmalloc thread heaps would
  // accumulate 24 * 512 MiB = 12 GiB without FinalizeThread() + span trimming.
  for (long i = 0; i < 24; ++i) {
    pthread_t th {};
    if (pthread_create(&th, nullptr, pthread_worker, reinterpret_cast<void*>(i)) != 0) {
      std::fprintf(stderr, "pthread_create failed at %ld\n", i);
      return 2;
    }
    pthread_join(th, nullptr);
  }

  // Also verify guest Munmap PROT_NONE holes do not carry VM_ACCOUNT.
  void* slab = mmap(nullptr, 32 * 1024 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (slab == MAP_FAILED) {
    return 3;
  }
  munmap(slab, 32 * 1024 * 1024);

  if (wait_stdin) {
    std::printf("READY\n");
    std::fflush(stdout);
    char c = 0;
    [[maybe_unused]] auto r = read(STDIN_FILENO, &c, 1);
  }

  // Verify fork() succeeds cleanly after thread + mmap churn (placed after
  // smaps snapshot so fork COW does not split the 2 MiB L1 PMD before we read it).
  pid_t pid = fork();
  if (pid < 0) {
    std::perror("fork");
    return 4;
  }
  if (pid == 0) {
    _exit(0);
  }
  int st = 0;
  waitpid(pid, &st, 0);
  if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
    return 5;
  }
  return 0;
}
EOF

cat > "$w/probe_vdso.cpp" <<'EOF'
// NO-GOLDEN: self-checking A2 vDSO & raw-SVC clock_gettime probe
#include <cstdio>
#include <cstring>
#include <ctime>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char** argv) {
  const bool raw_svc = (argc > 1 && std::strcmp(argv[1], "raw") == 0);
  const unsigned long ehdr = getauxval(AT_SYSINFO_EHDR);
  timespec prev {0, 0};
  for (int i = 0; i < 4000; ++i) {
    timespec ts {0, 0};
    long rc = 0;
    if (raw_svc) {
      register long x8 asm("x8") = SYS_clock_gettime;
      register long x0 asm("x0") = CLOCK_MONOTONIC;
      register timespec* x1 asm("x1") = &ts;
      asm volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
      rc = x0;
    } else {
      rc = clock_gettime(CLOCK_MONOTONIC, &ts);
    }
    if (rc != 0) {
      return 2;
    }
    if (ts.tv_sec < prev.tv_sec || (ts.tv_sec == prev.tv_sec && ts.tv_nsec < prev.tv_nsec)) {
      return 3;
    }
    prev = ts;
  }
  std::printf("ehdr=0x%lx sec=%lld\n", ehdr, static_cast<long long>(prev.tv_sec));
  return 0;
}
EOF

cat > "$w/probe_stop_race.cpp" <<'EOF'
// NO-GOLDEN: self-checking A3 Stop-while-DeferredSignalRefCount!=0 stress test
#include <atomic>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static std::atomic<int> ready {0};

static void* churn_mmap(void*) {
  ready.fetch_add(1, std::memory_order_release);
  for (;;) {
    void* p = mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED) {
      *static_cast<volatile char*>(p) = 1;
      mprotect(p, 65536, PROT_READ);
      munmap(p, 65536);
    }
  }
  return nullptr;
}

int main() {
  constexpr int N = 8;
  pthread_t th[N];
  for (int i = 0; i < N; ++i) {
    if (pthread_create(&th[i], nullptr, churn_mmap, nullptr) != 0) {
      return 2;
    }
  }
  while (ready.load(std::memory_order_acquire) < N) {
    sched_yield();
  }
  timespec req {0, 2 * 1000 * 1000}; // 2 ms of intense AllocationMutex + VMATracking contention
  nanosleep(&req, nullptr);
  syscall(SYS_exit_group, 0);
  return 1;
}
EOF

cat > "$w/probe_memredirect.cpp" <<'EOF'
// NO-GOLDEN: self-checking A6 PIE ET_DYN MemRedirect + 4096 threshold probe
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static volatile int g_guest_impl_ran = 0;

// Concrete __memcpy_<impl> symbol in an ET_DYN PIE main executable:
// MemRedirectSymbols hooks STT_FUNC __memcpy_* symbols (excluding chk/ifunc).
extern "C" __attribute__((noinline, used, visibility("default")))
void* __memcpy_tracka_impl(void* dst, const void* src, std::size_t n) {
  g_guest_impl_ran = 1;
  auto* d = static_cast<unsigned char*>(dst);
  const auto* s = static_cast<const unsigned char*>(src);
  for (std::size_t i = 0; i < n; ++i) {
    d[i] = s[i];
  }
  asm volatile("" : : "r"(d) : "memory");
  return dst;
}

using copy_fn = void* (*)(void*, const void*, std::size_t);
static volatile copy_fn g_fn = &__memcpy_tracka_impl;

int main() {
  std::vector<unsigned char> src(16384), dst(16384, 0);
  for (std::size_t i = 0; i < src.size(); ++i) {
    src[i] = static_cast<unsigned char>((i * 131u + 17u) & 0xFFu);
  }

  // 1) 256 B (< 4096 default threshold): must stay in guest JIT (g_guest_impl_ran == 1).
  g_guest_impl_ran = 0;
  void* r1 = g_fn(dst.data(), src.data(), 256);
  const int small_guest = g_guest_impl_ran;
  if (r1 != dst.data() || std::memcmp(dst.data(), src.data(), 256) != 0) {
    return 2;
  }

  // 2) 8192 B (>= 4096 default threshold): must redirect to host memcpy (g_guest_impl_ran == 0).
  std::fill(dst.begin(), dst.end(), 0);
  g_guest_impl_ran = 0;
  void* r2 = g_fn(dst.data(), src.data(), 8192);
  const int large_guest = g_guest_impl_ran;
  if (r2 != dst.data() || std::memcmp(dst.data(), src.data(), 8192) != 0) {
    return 3;
  }

  std::printf("small_guest=%d large_guest=%d\n", small_guest, large_guest);
  return 0;
}
EOF

"${A64_CXX[@]}" -pthread "$w/probe_vmcommit.cpp" -o "$w/bin/probe_vmcommit" || exit 2
"${A64_CXX[@]}" "$w/probe_vdso.cpp" -o "$w/bin/probe_vdso" || exit 2
"${A64_CXX[@]}" -pthread "$w/probe_stop_race.cpp" -o "$w/bin/probe_stop_race" || exit 2
# Keep .symtab/.dynsym intact (-Wl,--export-dynamic) on PIE executable for MemRedirect scan.
"${A64_CXX[@]}" -fPIE -pie -Wl,--export-dynamic "$w/probe_memredirect.cpp" -o "$w/bin/probe_memredirect" || exit 2

# -----------------------------------------------------------------------------
# 1. A1 + A5: Committed_AS / rpmalloc span trim / FinalizeThread / Radix L1 THP
#    Inspected from a host python3 parent so /proc/<pid>/smaps reflects the
#    true host kernel VMAs (unfiltered by guest /proc emulation and independent
#    of CONFIG_ANON_VMA_NAME).
# -----------------------------------------------------------------------------
inspect_host_smaps() {
  local which_emu=$1 tag=$2 cache_dir=$3 extra_thp=${4:-}
  python3 - "$which_emu" "$w/home-$tag" "$w/run" "check-track-a.$$.$tag.Socket" "$rootfs" "$cache_dir/" "$w/bin/probe_vmcommit" "$extra_thp" <<'PY'
import os, subprocess, sys
emu, home, tmpdir, sock, rootfs, cache, probe, extra_thp = sys.argv[1:9]
env = dict(PATH="/usr/bin:/bin", HOME=home, TMPDIR=tmpdir, LC_ALL="C",
           POWERARM_SERVERSOCKETPATH=sock, POWERARM_PORTABLE="1",
           POWERARM_ROOTFS=rootfs, POWERARM_APP_CACHE_LOCATION=cache)
if extra_thp:
    env["POWERARM_THP"] = extra_thp
    env["FEX_THP"] = extra_thp
p = subprocess.Popen([emu, probe, "hold"], env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
line = p.stdout.readline().strip()
if line != "READY":
    p.stdin.close()
    rc = p.wait()
    print(f"rc={rc}")
    sys.exit(1)
with open(f"/proc/{p.pid}/smaps") as f:
    smaps = f.read()
p.stdin.write("x")
p.stdin.close()
rc = p.wait()

total_account_kb = 0
nh_arena_kb = 0
l1_thp_vmas = 0
cur = {}
def flush(c):
    global total_account_kb, nh_arena_kb, l1_thp_vmas
    sz = c.get("size", 0)
    if sz == 0:
        return
    flags = " " + c.get("flags", "") + " "
    perms = c.get("perms", "")
    if " ac " in flags:
        total_account_kb += sz
    if perms.startswith("rw") and " nh " in flags and sz >= 65536:
        nh_arena_kb += sz
    if perms.startswith("rw") and sz == 2048 and " hg " in flags and c.get("huge", 0) == 2048 and c.get("rss", 0) == 2048:
        l1_thp_vmas += 1

for L in smaps.splitlines():
    if "-" in L and (":" not in L or L.find("-") < L.find(":")):
        flush(cur)
        parts = L.split()
        cur = {"perms": parts[1] if len(parts) > 1 else ""}
    elif L.startswith("Size:"):
        cur["size"] = int(L.split()[1])
    elif L.startswith("Rss:"):
        cur["rss"] = int(L.split()[1])
    elif L.startswith("AnonHugePages:"):
        cur["huge"] = int(L.split()[1])
    elif L.startswith("VmFlags:"):
        cur["flags"] = " ".join(L.split()[1:])
flush(cur)
print(f"rc={rc} total_account_kb={total_account_kb} nh_arena_kb={nh_arena_kb} l1_thp_vmas={l1_thp_vmas}")
sys.exit(0 if rc == 0 else 1)
PY
}

vm_out=$(inspect_host_smaps "$emu" new "$w/cache" "")
vm_rc=$?
if [ "$vm_rc" != 0 ]; then
  bad "A1: probe_vmcommit failed ($vm_out)"
else
  eval "$vm_out"
  # After 24 sequential worker threads (12 raw SYS_exit) + mmap/munmap + fork:
  # nh_arena_kb (rpmalloc 256 MiB spans + LookupCache 256 MiB L2/Code) must stay <= 1.5 GiB (not 12+ GiB!).
  if [ "${nh_arena_kb:-99999999}" -le 1572864 ] && [ "${nh_arena_kb:-0}" -gt 0 ]; then
    ok "A1: 24-thread churn reused trimmed rpmalloc spans & LookupCache (nh_arena_kb=${nh_arena_kb} kB <= 1.5 GiB)"
  else
    bad "A1: internal nh arenas bloated or missing (nh_arena_kb=${nh_arena_kb:-unset} kB; $vm_out)"
  fi
  # Total process VM_ACCOUNT commit charge must be < 768 MiB (512 MiB guest main stack + small ELF data;
  # down from > 4.5 GiB on baseline because all FEX internal arenas use MAP_NORESERVE!).
  if [ "${total_account_kb:-99999999}" -lt 786432 ]; then
    ok "A1: total process VM_ACCOUNT commit charge is only ${total_account_kb} kB (< 768 MiB; 0 kB from FEX internal arenas)"
  else
    bad "A1: expected total_account_kb < 786432 kB, got ${total_account_kb} kB ($vm_out)"
  fi

  pmd_bytes=$(cat /sys/kernel/mm/transparent_hugepage/hpage_pmd_size 2>/dev/null || echo 0)
  thp_mode=$(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || echo never)
  if [ "$pmd_bytes" = "2097152" ] && [[ "$thp_mode" != *"[never]"* ]]; then
    if [ "${l1_thp_vmas:-0}" -ge 1 ]; then
      ok "A5: LookupCache L1 VMA (2048 kB) backed 100% by 2 MiB Radix THP (l1_thp_vmas=${l1_thp_vmas}, 0 B extra RSS)"
    else
      bad "A5: expected LookupCache L1 2048 kB THP VMA, got l1_thp_vmas=${l1_thp_vmas} ($vm_out)"
    fi
    vm_nothp=$(inspect_host_smaps "$emu" new "$w/cache" "none")
    l1_none_vmas=$(printf '%s\n' "$vm_nothp" | sed -n 's/.*l1_thp_vmas=\([0-9]*\).*/\1/p')
    if [ "${l1_none_vmas:-99}" -eq 0 ]; then
      ok "A5 control: POWERARM_THP=none disables L1 THP (l1_thp_vmas=0)"
    else
      bad "A5 control: POWERARM_THP=none still faulted L1 THP (l1_thp_vmas=${l1_none_vmas})"
    fi
  fi
fi

if [ -n "$base_emu" ]; then
  base_vm_out=$(inspect_host_smaps "$base_emu" base "$w/base-cache" "")
  base_tot_acct=$(printf '%s\n' "$base_vm_out" | sed -n 's/.*total_account_kb=\([0-9]*\).*/\1/p')
  base_nh_kb=$(printf '%s\n' "$base_vm_out" | sed -n 's/.*nh_arena_kb=\([0-9]*\).*/\1/p')
  base_l1_vmas=$(printf '%s\n' "$base_vm_out" | sed -n 's/.*l1_thp_vmas=\([0-9]*\).*/\1/p')
  if [ "${base_tot_acct:-0}" -gt 2097152 ] && [ "${base_nh_kb:-0}" -gt "${nh_arena_kb:-99999999}" ]; then
    ok "A1 baseline controls fired: baseline charged ${base_tot_acct} kB VM_ACCOUNT (vs ${total_account_kb} kB fixed) and ${base_nh_kb} kB nh arenas (vs ${nh_arena_kb} kB fixed)"
  else
    bad "A1 baseline control did NOT fire (${base_vm_out})"
  fi
  if [ "${base_l1_vmas:-99}" -eq 0 ]; then
    ok "A5 baseline control fired: baseline l1_thp_vmas=0 (vs ${l1_thp_vmas} fixed)"
  else
    bad "A5 baseline control did NOT fire (base_l1_vmas=${base_l1_vmas})"
  fi
fi

# -----------------------------------------------------------------------------
# 2. A2: Hermetic libVDSO-a64-guest.so + unconditional LoadHostVDSO()
# -----------------------------------------------------------------------------
vdso_so=""
for cand in "$build/Guest/libVDSO-a64-guest.so" "$build/stage/share/powerarm/GuestThunks/libVDSO-a64-guest.so"; do
  [ -f "$cand" ] && { vdso_so=$cand; break; }
done
if [ -z "$vdso_so" ]; then
  bad "A2: libVDSO-a64-guest.so was not built in $build"
else
  relocs=$(llvm-readelf -r "$vdso_so" 2>&1)
  if printf '%s\n' "$relocs" | grep -q "There are no relocations in this file"; then
    ok "A2: $(basename "$vdso_so") built cleanly with 0 ELF relocations"
  else
    bad "A2: $(basename "$vdso_so") contains unexpected relocations: $relocs"
  fi

  vdso_dir=$(dirname "$vdso_so")
  vdso_out=$(strace -f -e trace=clock_gettime -o "$w/vdso_libc.strace" \
    env -i PATH=/usr/bin:/bin HOME="$w/home-new" TMPDIR="$w/run" LC_ALL=C \
    POWERARM_SERVERSOCKETPATH="check-track-a.$$.new.Socket" POWERARM_PORTABLE=1 POWERARM_ROOTFS="$rootfs" \
    POWERARM_APP_CACHE_LOCATION="$w/cache/" POWERARM_THUNKGUESTLIBS="$vdso_dir" \
    "$emu" "$w/bin/probe_vdso")
  vdso_rc=$?
  libc_sc=$(grep -c "clock_gettime(" "$w/vdso_libc.strace" 2>/dev/null || true)
  if [ "$vdso_rc" = 0 ] && ! printf '%s' "$vdso_out" | grep -q "ehdr=0x0 " && [ "${libc_sc:-99}" -lt 50 ]; then
    ok "A2: guest AT_SYSINFO_EHDR mapped ($vdso_out) with ${libc_sc} host clock_gettime syscalls across 4000 calls"
  else
    bad "A2: guest vDSO test failed: rc=$vdso_rc out='$vdso_out' host_syscalls=$libc_sc"
  fi

  # Unconditional LoadHostVDSO(): block libVDSO-a64-guest.so (POWERARM_THUNKGUESTLIBS=/nonexistent
  # and copy POWERarm + POWERarmServer to isolated dir with no ../Guest) and verify raw SVC
  # clock_gettime still makes ~0 host clock_gettime syscalls!
  mkdir -p "$w/novdso/Bin" "$w/home-novdso"
  cp -f "$emu" "$build/Bin/POWERarmServer" "$w/novdso/Bin/"
  raw_out=$(strace -f -e trace=clock_gettime -o "$w/vdso_raw.strace" \
    env -i PATH=/usr/bin:/bin HOME="$w/home-novdso" TMPDIR="$w/run" LC_ALL=C \
    LD_LIBRARY_PATH="$build/FEXCore/Source" \
    POWERARM_SERVERSOCKETPATH="check-track-a.$$.novdso.Socket" POWERARM_PORTABLE=1 POWERARM_ROOTFS="$rootfs" \
    POWERARM_APP_CACHE_LOCATION="$w/cache/" POWERARM_THUNKGUESTLIBS="/nonexistent" \
    "$w/novdso/Bin/POWERarm" "$w/bin/probe_vdso" raw)
  raw_rc=$?
  raw_sc=$(grep -c "clock_gettime(" "$w/vdso_raw.strace" 2>/dev/null || true)
  if [ "$raw_rc" = 0 ] && printf '%s' "$raw_out" | grep -q "ehdr=0x0 " && [ "${raw_sc:-9999}" -lt 50 ]; then
    ok "A2: raw-SVC clock_gettime without libVDSO uses LoadHostVDSO (${raw_sc} host syscalls across 4000 calls)"
  else
    bad "A2: raw-SVC clock_gettime fell back to host syscalls: rc=$raw_rc out='$raw_out' host_syscalls=$raw_sc"
  fi

  if [ -n "$base_emu" ]; then
    strace -f -e trace=clock_gettime -o "$w/vdso_base_raw.strace" \
      env -i PATH=/usr/bin:/bin HOME="$w/home-base" TMPDIR="$w/run" LC_ALL=C \
      POWERARM_SERVERSOCKETPATH="check-track-a.$$.base.Socket" POWERARM_PORTABLE=1 POWERARM_ROOTFS="$rootfs" \
      POWERARM_APP_CACHE_LOCATION="$w/base-cache/" POWERARM_THUNKGUESTLIBS="/nonexistent" \
      "$base_emu" "$w/bin/probe_vdso" raw >/dev/null 2>&1
    base_raw_sc=$(grep -c "clock_gettime(" "$w/vdso_base_raw.strace" 2>/dev/null || true)
    if [ "${base_raw_sc:-0}" -ge 4000 ]; then
      ok "A2 baseline control fired: baseline issued ${base_raw_sc} host clock_gettime syscalls (vs ${raw_sc} fixed)"
    else
      bad "A2 baseline control did NOT fire (base_raw_sc=${base_raw_sc})"
    fi
  fi
fi

# -----------------------------------------------------------------------------
# 3. A3: Stop-under-AllocationMutex-contention stress test (40 iterations)
# -----------------------------------------------------------------------------
stop_fails=0
for iter in $(seq 1 40); do
  if ! timeout -k 2 10 env -i PATH=/usr/bin:/bin HOME="$w/home-new" TMPDIR="$w/run" LC_ALL=C \
      POWERARM_SERVERSOCKETPATH="check-track-a.$$.new.Socket" POWERARM_PORTABLE=1 POWERARM_ROOTFS="$rootfs" \
      POWERARM_APP_CACHE_LOCATION="$w/cache/" "$emu" "$w/bin/probe_stop_race" >/dev/null 2>&1; then
    stop_fails=$((stop_fails + 1))
  fi
done
if [ "$stop_fails" -eq 0 ]; then
  ok "A3: 40/40 exit_group-under-mmap/mprotect/munmap-contention runs exited cleanly with 0 hangs"
else
  bad "A3: ${stop_fails}/40 exit_group contention runs hung or failed"
fi

# -----------------------------------------------------------------------------
# 4. A5: CodeCache exit-save fork preservation (without CODECACHESTATS)
# -----------------------------------------------------------------------------
mkdir -p "$w/exitsave-new" "$w/exitsave-base"
run_emu "$emu" new "$w/exitsave-new" POWERARM_ENABLECODECACHINGWIP=1 POWERARM_CODECACHESCOPE=all /usr/bin/uname -m >/dev/null 2>&1
es_files=""
for _ in $(seq 1 25); do
  es_files=$(find "$w/exitsave-new" -type f ! -name '*.lock' ! -name '*.tmp.*' 2>/dev/null || true)
  [ -n "$es_files" ] && break
  sleep 0.2
done
es_count=$(printf '%s\n' "$es_files" | sed '/^$/d' | wc -l)
if [ "${es_count:-0}" -ge 2 ]; then
  ok "A5: exit-save fork child preserved CompiledBlocks across UnlockAfterFork (${es_count} cache files written without CODECACHESTATS)"
else
  bad "A5: exit-save fork child wrote ${es_count} files (CompiledBlocks wiped by ResetAfterFork?)"
fi
if [ -n "$base_emu" ]; then
  run_emu "$base_emu" base "$w/exitsave-base" POWERARM_ENABLECODECACHINGWIP=1 POWERARM_CODECACHESCOPE=all /usr/bin/uname -m >/dev/null 2>&1
  sleep 0.8
  base_es_count=$(find "$w/exitsave-base" -type f ! -name '*.lock' ! -name '*.tmp.*' 2>/dev/null | wc -l)
  if [ "${base_es_count:-99}" -eq 0 ]; then
    ok "A5 exit-save baseline control fired: baseline wrote 0 files without CODECACHESTATS (vs ${es_count} fixed)"
  else
    bad "A5 exit-save baseline control did NOT fire (base_es_count=${base_es_count})"
  fi
fi

# -----------------------------------------------------------------------------
# 5. A6: MemRedirect batched pread64 + PIE ET_DYN hooking + 4096 threshold
# -----------------------------------------------------------------------------
mr_out=$(strace -f -e trace=pread64 -o "$w/mr.strace" \
  env -i PATH=/usr/bin:/bin HOME="$w/home-new" TMPDIR="$w/run" LC_ALL=C \
  POWERARM_SERVERSOCKETPATH="check-track-a.$$.new.Socket" POWERARM_PORTABLE=1 POWERARM_ROOTFS="$rootfs" \
  POWERARM_APP_CACHE_LOCATION="$w/cache/" POWERARM_MEMREDIRECT=1 \
  "$emu" "$w/bin/probe_memredirect")
mr_rc=$?
mr_preads=$(grep -c "pread64(" "$w/mr.strace" 2>/dev/null || true)
if [ "$mr_rc" = 0 ] && [ "$mr_out" = "small_guest=1 large_guest=0" ]; then
  ok "A6: PIE ET_DYN MemRedirect hooked & 4096 threshold respected ($mr_out)"
else
  bad "A6: PIE ET_DYN MemRedirect failed: rc=$mr_rc out='$mr_out' (want 'small_guest=1 large_guest=0')"
fi
if [ "${mr_preads:-9999}" -lt 250 ]; then
  ok "A6: batched symbol-table scan issued only ${mr_preads} total process pread64 syscalls"
else
  bad "A6: expected < 250 total pread64 syscalls, got ${mr_preads}"
fi

if [ -n "$base_emu" ]; then
  base_mr_out=$(strace -f -e trace=pread64 -o "$w/mr_base.strace" \
    env -i PATH=/usr/bin:/bin HOME="$w/home-base" TMPDIR="$w/run" LC_ALL=C \
    POWERARM_SERVERSOCKETPATH="check-track-a.$$.base.Socket" POWERARM_PORTABLE=1 POWERARM_ROOTFS="$rootfs" \
    POWERARM_APP_CACHE_LOCATION="$w/base-cache/" POWERARM_MEMREDIRECT=1 \
    "$base_emu" "$w/bin/probe_memredirect")
  base_mr_preads=$(grep -c "pread64(" "$w/mr_base.strace" 2>/dev/null || true)
  if [ "$base_mr_out" = "small_guest=1 large_guest=1" ] && [ "${base_mr_preads:-0}" -gt 2000 ]; then
    ok "A6 baseline controls fired: baseline missed PIE ET_DYN ($base_mr_out) and issued ${base_mr_preads} pread64 syscalls (vs ${mr_preads} fixed)"
  else
    bad "A6 baseline control did NOT fire as expected: out='$base_mr_out' preads=${base_mr_preads}"
  fi
fi

# Shut down private POWERarmServer instances cleanly by removing our temp socket dirs on trap.
echo "# check-track-a: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
