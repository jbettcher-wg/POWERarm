#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# check-track-b.sh BUILD_DIR [BASELINE_DIR] [ROOTFS]
#
# Self-checking (NO-GOLDEN) verification gate for Track B:
#   B1. TST/ANDS/BICS immediate & register fusion:
#       - Frontend emits TestNZ directly when Rd == XZR/WZR.
#       - CompareBranchFusion remaps SGE->PL and SLT->MI on TestNZ/AndWithFlags.
#       - AnnotateFlagLiveness sets CVDead & SignDead on AndWithFlags/TestNZ/TestZ.
#       - Backend uses uncracked cmpwi(Result, 0) + uncracked EmitAndMask, eliding
#         addco(r0,r0) when CVDead and EmitTestNZSetCR on i32 andi./andis. when safe.
#   B2. HighZeroStep & Select/NZCVSelect (CSET / CSETM / CSEL):
#       - HighZeroStep preserves lattice across StoreMem, StoreContext, flag-only
#         compares, barriers, and FPR/VSX ops; proves LoadMemRev, LoadContext,
#         VExtractToGPR, AddWithFlags, SubWithFlags, CLZ, CTZ, AndWithFlags,
#         Select, and NZCVSelect (guarding CSETM w = 0xFFFFFFFF!).
#       - Select/NZCVSelect reuse r0 instead of LoadConstant(TMP, 0).
#   B3. VSXClasses=true default + VSXClean VExtractToGPR & VFCopySign across
#       both V0-V15 (vs32-vs47) and V16-V31 (vs16-vs31).
#   B4. xxspltib + VectorConstant64 (MOVI / MVNI / FMOV .8b/.16b/.4h/.8h/.2s/.4s/.2d).
#   B5. DC ZVA (CacheLineZero) 4x stxv on ISA 3.0 with VZERO_VSX dw0-only xxpermdi.
#   B6. REV16 -> VRev16 (xxbrh on ISA 3.0, vspltish+vrlh on ISA 2.07),
#       TryFuseScalarPopcount (fmov+cnt+addv/uaddlv/saddlv+extract -> popcntd),
#       and NZCVExitDead="on" default.
#
# Sealed with POWERARM_PORTABLE=1, private HOME/TMPDIR/server socket/cache dir:
# never touches /usr/bin/POWERarm, binfmt_misc, or ~/.cache/powerarm.

set -u

build=${1:?usage: check-track-b.sh BUILD_DIR [BASELINE_DIR] [ROOTFS]}
baseline=${2:-}
rootfs=${3:-${XDG_DATA_HOME:-$HOME/.local/share}/powerarm/RootFS/ArchLinuxARM-m2}

build=$(cd "$build" && pwd)
emu="$build/Bin/POWERarm"
[ -x "$emu" ] || { echo "check-track-b: no executable $emu" >&2; exit 2; }
if [ -n "$baseline" ] && [ "$baseline" != "-" ]; then
  baseline=$(cd "$baseline" && pwd)
  base_emu="$baseline/Bin/POWERarm"
  [ -x "$base_emu" ] || { echo "check-track-b: no baseline executable $base_emu" >&2; exit 2; }
else
  base_emu=""
fi
[ -d "$rootfs/usr/include" ] || { echo "check-track-b: no headers in rootfs $rootfs" >&2; exit 2; }

w=$(mktemp -d "${TMPDIR:-/tmp}/check-track-b.XXXXXX") || exit 2
trap 'rm -rf "$w"' EXIT INT TERM
mkdir -p "$w/bin" "$w/home-new" "$w/home-base" "$w/run" "$w/cache" "$w/base-cache"
printf '{"Config":{}}\n' > "$w/empty-cfg.json"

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
  local out rc attempt
  for attempt in 1 2 3; do
    out=$(env -i PATH=/usr/bin:/bin HOME="$w/home-$tag" TMPDIR="$w/run" LC_ALL=C \
      POWERARM_APP_CONFIG="$w/empty-cfg.json" \
      POWERARM_SERVERSOCKETPATH="check-track-b.$$.$tag.Socket" \
      POWERARM_PORTABLE=1 \
      POWERARM_ROOTFS="$rootfs" \
      POWERARM_APP_CACHE_LOCATION="$cache_dir/" \
      "${envs[@]}" "$which_emu" "$@" 2>&1)
    rc=$?
    case $out in
    *"connect to POWERarmServer"*)
      sleep 1
      continue
      ;;
    esac
    break
  done
  printf '%s' "$out"
  return $rc
}

# Warm up private POWERarmServer instances once up front.
run_emu "$emu" new "$w/cache" /usr/bin/uname -m >/dev/null 2>&1 || true
if [ -n "$base_emu" ]; then
  run_emu "$base_emu" base "$w/base-cache" /usr/bin/uname -m >/dev/null 2>&1 || true
fi

# -----------------------------------------------------------------------------
# Build self-checking AArch64 guest probes (// NO-GOLDEN) with host clang+lld
# -----------------------------------------------------------------------------
A64_CC=(clang --target=aarch64-linux-gnu --sysroot="$rootfs" -fuse-ld=lld)
A64_CXX=(clang++ -std=c++20 --target=aarch64-linux-gnu --sysroot="$rootfs" -fuse-ld=lld -O2 -Wall -Werror)

# Tiny freestanding nostdlib binary so POWERARM_DUMPIR=stderr dumps ONLY our
# targeted AArch64 blocks in ~5 ms with zero libc/ld.so noise.
cat > "$w/probe_ir.c" <<'EOF'
// NO-GOLDEN: freestanding IR & NZCVExitDead inspection micro-binary
void _start(void) {
  register long x0 __asm__("x0") = 0x123456789ABCDEF0L;
  register long x1 __asm__("x1") = 0;
  __asm__ volatile(
    // Block 1: TST immediate + constant conditional branch to labels 1f / 2f
    // whose targets immediately overwrite NZCV with CMP -> ExitsAssumeNZCVDead=1!
    "tst %w0, #0xff00\n\t"
    "b.ge 1f\n\t"
    "cmp %w0, #1\n\t"
    "b 2f\n"
    "1:\n\t"
    "cmp %w0, #2\n"
    "2:\n\t"
    // REV16 -> VRev16
    "dup v28.16b, %w0\n\t"
    "rev16 v29.16b, v28.16b\n\t"
    // Scalar popcount idiom on v31 -> Popcount
    "fmov d31, %x0\n\t"
    "cnt v31.8b, v31.8b\n\t"
    "addv b31, v31.8b\n\t"
    "fmov %w1, s31\n\t"
    // UDIV + MSUB -> A64URem, SDIV + MSUB -> A64SRem, REV32 -> Rev32
    "mov x2, #7\n\t"
    "udiv x3, %x0, x2\n\t"
    "msub x3, x3, x2, %x0\n\t"
    "sdiv x4, %x0, x2\n\t"
    "msub x4, x2, x4, %x0\n\t"
    "rev32 x5, %x0\n\t"
    // Constant call exit (`bl 3f`) terminates this multiblock unit; callee 3f
    // starts with `cmp` (overwriting NZCV before any read) -> ExitsAssumeNZCVDead=1!
    "adds %w0, %w0, #1\n\t"
    "bl 3f\n\t"
    // Exit(0) via raw SVC (SYS_exit_group = 94)
    "mov x0, #0\n\t"
    "mov x8, #94\n\t"
    "svc #0\n"
    "3:\n\t"
    "cmp %w0, #42\n\t"
    "ret\n\t"
    : "+r"(x0), "+r"(x1)
    :
    : "x2", "x3", "x4", "x5", "x8", "x30", "v28", "v29", "v31", "cc", "memory"
  );
  __builtin_unreachable();
}
EOF

cat > "$w/probe_track_b.cpp" <<'EOF'
// NO-GOLDEN: self-checking Track B correctness & corner-case test suite
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <initializer_list>

static int g_failures = 0;

// Pure shift-and-add scalar reference oracles (with asm barriers so Clang never
// pattern-matches them into CLZ or CNT+ADDV — keeping the oracle independent of
// the instructions under test!).
static uint32_t RefClz32(uint32_t x) {
  if (x == 0) return 32u;
  uint32_t n = 0;
  for (int b = 31; b >= 0; --b) {
    uint32_t bit = (x >> b) & 1u;
    asm volatile("" : "+r"(bit));
    if (bit) break;
    ++n;
  }
  return n;
}

static uint32_t RefPopcount64(uint64_t x) {
  uint32_t c = 0;
  for (int b = 0; b < 64; ++b) {
    uint32_t bit = static_cast<uint32_t>((x >> b) & 1ULL);
    asm volatile("" : "+r"(bit));
    c += bit;
  }
  return c;
}

#define CHECK_EQ(actual, expected, msg)                                                      \
  do {                                                                                       \
    const uint64_t _a = static_cast<uint64_t>(actual);                                       \
    const uint64_t _e = static_cast<uint64_t>(expected);                                     \
    if (_a != _e) {                                                                          \
      if (g_failures < 20) {                                                                 \
        std::fprintf(stderr, "FAIL line %d (%s): got 0x%llx, expected 0x%llx\n", __LINE__,   \
                     (msg), static_cast<unsigned long long>(_a),                             \
                     static_cast<unsigned long long>(_e));                                   \
      }                                                                                      \
      ++g_failures;                                                                          \
    }                                                                                        \
  } while (0)

__attribute__((noinline)) static uint64_t Launder64(uint64_t x) {
  asm volatile("" : "+r"(x) : : "memory");
  return x;
}

// Reference NZCV for ANDS/TST (C=0, V=0 always on AArch64 logical flag ops).
static uint32_t ExpectedAndFlags32(uint32_t res) {
  uint32_t nzcv = 0;
  if (res & 0x80000000u) nzcv |= (1u << 31); // N
  if (res == 0u)         nzcv |= (1u << 30); // Z
  return nzcv;
}

static uint32_t ExpectedAndFlags64(uint64_t res) {
  uint32_t nzcv = 0;
  if (res >> 63)  nzcv |= (1u << 31); // N
  if (res == 0u)  nzcv |= (1u << 30); // Z
  return nzcv;
}

// Pack all 12 branch outcomes + NZCV readback after pre-seeding NZCV=0xF0000000.
static uint32_t ExpectedCondMask(uint32_t nzcv) {
  const bool N = (nzcv >> 31) & 1;
  const bool Z = (nzcv >> 30) & 1;
  const bool C = (nzcv >> 29) & 1;
  const bool V = (nzcv >> 28) & 1;
  uint32_t m = 0;
  if (Z)              m |= (1u << 0);  // EQ
  if (!Z)             m |= (1u << 1);  // NE
  if (C)              m |= (1u << 2);  // CS
  if (!C)             m |= (1u << 3);  // CC
  if (N)              m |= (1u << 4);  // MI
  if (!N)             m |= (1u << 5);  // PL
  if (V)              m |= (1u << 6);  // VS
  if (!V)             m |= (1u << 7);  // VC
  if (C && !Z)        m |= (1u << 8);  // HI
  if (!C || Z)        m |= (1u << 9);  // LS
  if (N == V)         m |= (1u << 10); // GE
  if (N != V)         m |= (1u << 11); // LT
  if (!Z && (N == V)) m |= (1u << 12); // GT
  if (Z || (N != V))  m |= (1u << 13); // LE
  return m;
}

// -----------------------------------------------------------------------------
// Section 1 (B1): TST / ANDS / BICS with dirty upper 32 bits, CVDead, SignDead,
//                 CompareBranchFusion SGE->PL / SLT->MI, and full NZCV readback
// -----------------------------------------------------------------------------
#define TEST_TST32_IMM(IMM, VAL32)                                                           \
  do {                                                                                       \
    const uint64_t dirty = Launder64(0xDEADBEEF00000000ULL | static_cast<uint32_t>(VAL32));  \
    const uint32_t res32 = static_cast<uint32_t>(VAL32) & static_cast<uint32_t>(IMM);        \
    const uint32_t exp_nzcv = ExpectedAndFlags32(res32);                                     \
    /* (a) CVDead=1, SignDead=1: EQ-only branch */                                           \
    uint64_t eq_br = 99;                                                                     \
    asm volatile(                                                                            \
      "msr nzcv, %[seed]\n\t"                                                                \
      "tst %w[in], #" #IMM "\n\t"                                                            \
      "mov %x[r], #0\n\t"                                                                    \
      "b.ne 1f\n\t"                                                                          \
      "mov %x[r], #1\n"                                                                      \
      "1:\n\t"                                                                               \
      : [r] "=&r"(eq_br)                                                                     \
      : [in] "r"(dirty), [seed] "r"(0xF0000000ULL)                                           \
      : "cc");                                                                               \
    CHECK_EQ(eq_br, res32 == 0 ? 1u : 0u, "TST32 EQ branch " #IMM);                          \
    /* (b) CompareBranchFusion SGE->PL and SLT->MI on real CondJump */                       \
    uint64_t ge_br = 99, lt_br = 99;                                                         \
    asm volatile(                                                                            \
      "msr nzcv, %[seed]\n\t"                                                                \
      "tst %w[in], #" #IMM "\n\t"                                                            \
      "mov %x[r], #0\n\t"                                                                    \
      "b.lt 1f\n\t"                                                                          \
      "mov %x[r], #1\n"                                                                      \
      "1:\n\t"                                                                               \
      : [r] "=&r"(ge_br)                                                                     \
      : [in] "r"(dirty), [seed] "r"(0xF0000000ULL)                                           \
      : "cc");                                                                               \
    asm volatile(                                                                            \
      "msr nzcv, %[seed]\n\t"                                                                \
      "tst %w[in], #" #IMM "\n\t"                                                            \
      "mov %x[r], #0\n\t"                                                                    \
      "b.ge 1f\n\t"                                                                          \
      "mov %x[r], #1\n"                                                                      \
      "1:\n\t"                                                                               \
      : [r] "=&r"(lt_br)                                                                     \
      : [in] "r"(dirty), [seed] "r"(0xF0000000ULL)                                           \
      : "cc");                                                                               \
    CHECK_EQ(ge_br, (res32 & 0x80000000u) == 0 ? 1u : 0u, "TST32 B.GE->PL " #IMM);           \
    CHECK_EQ(lt_br, (res32 & 0x80000000u) != 0 ? 1u : 0u, "TST32 B.LT->MI " #IMM);           \
    /* (c) Full NZCV + all 14 conditions + ANDS w upper-32 zeroing */                        \
    uint64_t out_ands = 0, got_nzcv = 0, got_mask = 0, tmp = 0;                              \
    asm volatile(                                                                            \
      "msr nzcv, %[seed]\n\t"                                                                \
      "ands %w[out], %w[in], #" #IMM "\n\t"                                                  \
      "mrs %[nzcv], nzcv\n\t"                                                                \
      "mov %w[m], wzr\n\t"                                                                   \
      "cset %w[t], eq\n\t" "orr %w[m], %w[m], %w[t]\n\t"                                     \
      "cset %w[t], ne\n\t" "orr %w[m], %w[m], %w[t], lsl #1\n\t"                             \
      "cset %w[t], cs\n\t" "orr %w[m], %w[m], %w[t], lsl #2\n\t"                             \
      "cset %w[t], cc\n\t" "orr %w[m], %w[m], %w[t], lsl #3\n\t"                             \
      "cset %w[t], mi\n\t" "orr %w[m], %w[m], %w[t], lsl #4\n\t"                             \
      "cset %w[t], pl\n\t" "orr %w[m], %w[m], %w[t], lsl #5\n\t"                             \
      "cset %w[t], vs\n\t" "orr %w[m], %w[m], %w[t], lsl #6\n\t"                             \
      "cset %w[t], vc\n\t" "orr %w[m], %w[m], %w[t], lsl #7\n\t"                             \
      "cset %w[t], hi\n\t" "orr %w[m], %w[m], %w[t], lsl #8\n\t"                             \
      "cset %w[t], ls\n\t" "orr %w[m], %w[m], %w[t], lsl #9\n\t"                             \
      "cset %w[t], ge\n\t" "orr %w[m], %w[m], %w[t], lsl #10\n\t"                            \
      "cset %w[t], lt\n\t" "orr %w[m], %w[m], %w[t], lsl #11\n\t"                            \
      "cset %w[t], gt\n\t" "orr %w[m], %w[m], %w[t], lsl #12\n\t"                            \
      "cset %w[t], le\n\t" "orr %w[m], %w[m], %w[t], lsl #13\n\t"                            \
      : [out] "=&r"(out_ands), [nzcv] "=&r"(got_nzcv), [m] "=&r"(got_mask), [t] "=&r"(tmp)   \
      : [in] "r"(dirty), [seed] "r"(0xF0000000ULL)                                           \
      : "cc");                                                                               \
    CHECK_EQ(out_ands, static_cast<uint64_t>(res32), "ANDS32 zext " #IMM);                   \
    CHECK_EQ(got_nzcv, static_cast<uint64_t>(exp_nzcv), "ANDS32 NZCV " #IMM);                \
    CHECK_EQ(got_mask, ExpectedCondMask(exp_nzcv), "ANDS32 conds " #IMM);                    \
  } while (0)

static void TestB1_FlagsAndMasks() {
  const uint32_t vals32[] = {
    0x00000000u, 0x00000001u, 0x000000FFu, 0x00008000u,
    0x00050000u, 0x40000000u, 0x7FFFFFFFu, 0x80000000u,
    0x80000001u, 0xDEADBEEFu, 0xFFFF00FFu, 0xFFFFFFFFu,
  };
  for (uint32_t v : vals32) {
    TEST_TST32_IMM(0x000000FF, v); // andi.
    TEST_TST32_IMM(0x00FF0000, v); // andis. (bit 31 clear)
    TEST_TST32_IMM(0x80000000, v); // andis. (bit 31 SET -> SignDead test!)
    TEST_TST32_IMM(0xFFF00000, v); // andis. (bit 31 SET + lower bits)
    TEST_TST32_IMM(0x000FF000, v); // EmitAndMask Word (rlwinm)
    TEST_TST32_IMM(0xFFFF00FF, v); // EmitAndMask InsertZeroField at i32 (must zero high 32!)
    TEST_TST32_IMM(0x55555555, v); // Non-single-run constant (LoadConstant + and_)
  }

  // 64-bit TST / ANDS masks (ClearLeft, ClearRight, InsertZeroField, ClearBoth) + reg TST/BICS
  const uint64_t vals64[] = {
    0ULL, 1ULL, 0xFFULL, 0x80000000ULL, 0x000000FF00000000ULL,
    0x7FFFFFFFFFFFFFFFULL, 0x8000000000000000ULL, 0xFEDCBA9876543210ULL, ~0ULL,
  };
  for (uint64_t v : vals64) {
    const uint64_t x = Launder64(v);
    // ClearRight: 0xFFFFFFFFFFFFFF00, InsertZeroField: 0xFFFFFF00FFFFFFFF
    uint64_t r_cr = 0, nz_cr = 0, r_iz = 0, nz_iz = 0, ge64 = 0;
    asm volatile(
      "msr nzcv, %[seed]\n\t"
      "ands %x[r1], %x[in], #0xffffffffffffff00\n\t"
      "mrs %[nz1], nzcv\n\t"
      "msr nzcv, %[seed]\n\t"
      "ands %x[r2], %x[in], #0xffffff00ffffffff\n\t"
      "mrs %[nz2], nzcv\n\t"
      "tst %x[in], #0xffffff00ffffffff\n\t"
      "mov %x[ge], #0\n\t"
      "b.lt 1f\n\t"
      "mov %x[ge], #1\n"
      "1:\n\t"
      : [r1] "=&r"(r_cr), [nz1] "=&r"(nz_cr), [r2] "=&r"(r_iz), [nz2] "=&r"(nz_iz), [ge] "=&r"(ge64)
      : [in] "r"(x), [seed] "r"(0xF0000000ULL)
      : "cc");
    CHECK_EQ(r_cr, v & 0xFFFFFFFFFFFFFF00ULL, "ANDS64 ClearRight");
    CHECK_EQ(nz_cr, ExpectedAndFlags64(v & 0xFFFFFFFFFFFFFF00ULL), "ANDS64 ClearRight NZCV");
    CHECK_EQ(r_iz, v & 0xFFFFFF00FFFFFFFFULL, "ANDS64 InsertZeroField");
    CHECK_EQ(nz_iz, ExpectedAndFlags64(v & 0xFFFFFF00FFFFFFFFULL), "ANDS64 InsertZeroField NZCV");
    CHECK_EQ(ge64, ((v & 0xFFFFFF00FFFFFFFFULL) >> 63) == 0 ? 1u : 0u, "TST64 B.GE->PL");

    // 32-bit register TST and BICS (Rd == WZR) with dirty upper 32 bits in both inputs!
    for (uint64_t m : vals64) {
      const uint64_t da = Launder64(0xCAFEBABE00000000ULL | static_cast<uint32_t>(v));
      const uint64_t db = Launder64(0xFEEDFACE00000000ULL | static_cast<uint32_t>(m));
      uint64_t nz_tst = 0, nz_bics = 0;
      asm volatile(
        "msr nzcv, %[seed]\n\t"
        "tst %w[a], %w[b]\n\t"
        "mrs %[nzt], nzcv\n\t"
        "msr nzcv, %[seed]\n\t"
        "bics wzr, %w[a], %w[b]\n\t"
        "mrs %[nzb], nzcv\n\t"
        : [nzt] "=&r"(nz_tst), [nzb] "=&r"(nz_bics)
        : [a] "r"(da), [b] "r"(db), [seed] "r"(0xF0000000ULL)
        : "cc");
      const uint32_t rt = static_cast<uint32_t>(v) & static_cast<uint32_t>(m);
      const uint32_t rb = static_cast<uint32_t>(v) & ~static_cast<uint32_t>(m);
      CHECK_EQ(nz_tst, ExpectedAndFlags32(rt), "TST32 reg dirty upper");
      CHECK_EQ(nz_bics, ExpectedAndFlags32(rb), "BICS32 wzr dirty upper");
    }
  }
}

// -----------------------------------------------------------------------------
// Section 2 (B2): HighZeroStep across stores/compares/FP/context + CSET / CSETM
// -----------------------------------------------------------------------------
static void TestB2_HighZeroAndSelect() {
  uint32_t sink = 0;
  const uint32_t inputs[] = {0u, 1u, 42u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu};
  for (uint32_t in32 : inputs) {
    const uint64_t dirty = Launder64(0x9988776600000000ULL | in32);
    uint64_t r_add = 0, r_clz = 0, r_cset = 0, r_csetm = 0, r_csel0 = 0, r_ctx = 0;
    asm volatile(
      // Seed x12 with high garbage first, then write w12 and cross StoreMem,
      // CMP, FCMP, NEON add, CLZ, CSET, CSETM, and CSEL with wzr!
      "mov x12, %[dirty]\n\t"
      "add w12, %w[dirty], #3\n\t"       // Add -> Mask32Tail seeds HighZero on x12
      "str w12, [%[mem]]\n\t"            // StoreMem (Transparent)
      "cmp w12, #3\n\t"                  // SubWithFlags flag-only (Transparent)
      "fmov s2, w12\n\t"                 // FPR/VSX dest (Transparent)
      "fadd v2.4s, v2.4s, v2.4s\n\t"     // Vector dest (Transparent)
      "fcmp s2, #0.0\n\t"                // FP compare
      "subs %w[radd], w12, #3\n\t"       // SubWithFlags i32 -> in32
      "clz %w[rclz], %w[radd]\n\t"       // CountLeadingZeroes i32 (HighZero Write)
      "cmp %w[radd], #0\n\t"
      "cset %w[rcset], ne\n\t"           // Select/NZCVSelect 1:0 (r0 reuse + Mask32Tail elided)
      "csetm %w[rcsetm], ne\n\t"         // Select/NZCVSelect 0xFFFFFFFF:0 (MUST zero bits 63:32!)
      "csel %w[rcsel0], w12, wzr, ne\n\t"// Select reg:0 (r0 reuse + HighZero propagated!)
      "mov %x[rctx], x12\n\t"
      : [radd] "=&r"(r_add), [rclz] "=&r"(r_clz), [rcset] "=&r"(r_cset),
        [rcsetm] "=&r"(r_csetm), [rcsel0] "=&r"(r_csel0), [rctx] "=&r"(r_ctx)
      : [dirty] "r"(dirty), [mem] "r"(&sink)
      : "x12", "v2", "cc", "memory");

    const uint32_t w12_exp = in32 + 3u;
    const uint32_t clz_exp = RefClz32(in32);
    CHECK_EQ(r_add, static_cast<uint64_t>(in32), "HighZero SUBS w upper-32");
    CHECK_EQ(r_clz, static_cast<uint64_t>(clz_exp), "HighZero CLZ w upper-32");
    CHECK_EQ(r_cset, in32 != 0 ? 1ULL : 0ULL, "CSET w upper-32");
    CHECK_EQ(r_csetm, in32 != 0 ? 0x00000000FFFFFFFFULL : 0ULL, "CSETM w MUST zero bits 63:32");
    CHECK_EQ(r_csel0, in32 != 0 ? static_cast<uint64_t>(w12_exp) : 0ULL, "CSEL w, wzr upper-32");
    CHECK_EQ(r_ctx, static_cast<uint64_t>(w12_exp), "HighZero across Store/CMP/NEON");
  }
}

// -----------------------------------------------------------------------------
// Section 3 (B3): VSXClasses VExtractToGPR & VFCopySign across V0-V15 & V16-V31
// -----------------------------------------------------------------------------
static void TestB3_VSXExtractAndCopySign() {
  alignas(16) const uint8_t pat[16] = {
    0x80, 0x7F, 0xFE, 0x01, 0x81, 0x42, 0x99, 0x10,
    0xA5, 0x5A, 0xC3, 0x3C, 0xF0, 0x0F, 0xDE, 0x7E
  };
  alignas(16) const uint64_t poison[2] = {0xDEADDEADDEADDEADULL, 0xBEEFBEEFBEEFBEEFULL};

  uint16_t h_exp[8];
  uint32_t s_exp[4];
  uint64_t d_exp[2];
  std::memcpy(h_exp, pat, 16);
  std::memcpy(s_exp, pat, 16);
  std::memcpy(d_exp, pat, 16);

  // Test extraction from v23 (low VSX bank vs23 under VSXClasses=1) while v7 (twin
  // mod-16 register in VMX bank) holds poison, AND vice versa from v2 while v18 holds poison!
  uint64_t ub[16], sb64[16], sb32[16];
  uint64_t uh[8], sh64[8];
  uint64_t us[4], ss64[4], ud[2];
  uint64_t fmov_w = 0, fmov_x = 0;

  #define EXTRACT_ALL(VREG, POISON_REG)                                                      \
    do {                                                                                     \
      asm volatile(                                                                          \
        "ldr q" #POISON_REG ", [%[p]]\n\t"                                                   \
        "ldr q" #VREG ", [%[v]]\n\t"                                                         \
        "umov %w[u0], v" #VREG ".b[0]\n\t"   "umov %w[u1], v" #VREG ".b[1]\n\t"              \
        "umov %w[u5], v" #VREG ".b[5]\n\t"   "umov %w[u8], v" #VREG ".b[8]\n\t"              \
        "umov %w[u14], v" #VREG ".b[14]\n\t" "umov %w[u15], v" #VREG ".b[15]\n\t"            \
        : [u0] "=&r"(ub[0]), [u1] "=&r"(ub[1]), [u5] "=&r"(ub[5]),                           \
          [u8] "=&r"(ub[8]), [u14] "=&r"(ub[14]), [u15] "=&r"(ub[15])                        \
        : [v] "r"(pat), [p] "r"(poison)                                                      \
        : "v" #VREG, "v" #POISON_REG, "memory");                                             \
      for (int idx : {0, 1, 5, 8, 14, 15}) {                                                 \
        CHECK_EQ(ub[idx], pat[idx], "UMOV.B v" #VREG);                                       \
      }                                                                                      \
      asm volatile(                                                                          \
        "ldr q" #POISON_REG ", [%[p]]\n\t"                                                   \
        "ldr q" #VREG ", [%[v]]\n\t"                                                         \
        "smov %x[x0], v" #VREG ".b[0]\n\t"   "smov %x[x1], v" #VREG ".b[1]\n\t"              \
        "smov %x[x8], v" #VREG ".b[8]\n\t"   "smov %x[x15], v" #VREG ".b[15]\n\t"            \
        "smov %w[w0], v" #VREG ".b[0]\n\t"   "smov %w[w8], v" #VREG ".b[8]\n\t"              \
        : [x0] "=&r"(sb64[0]), [x1] "=&r"(sb64[1]), [x8] "=&r"(sb64[8]),                     \
          [x15] "=&r"(sb64[15]), [w0] "=&r"(sb32[0]), [w8] "=&r"(sb32[8])                    \
        : [v] "r"(pat), [p] "r"(poison)                                                      \
        : "v" #VREG, "v" #POISON_REG, "memory");                                             \
      for (int idx : {0, 1, 8, 15}) {                                                        \
        const int64_t s = static_cast<int8_t>(pat[idx]);                                     \
        CHECK_EQ(sb64[idx], static_cast<uint64_t>(s), "SMOV.B x v" #VREG);                   \
      }                                                                                      \
      CHECK_EQ(sb32[0], static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(pat[0]))), "SMOV.B w[0] zext"); \
      CHECK_EQ(sb32[8], static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(pat[8]))), "SMOV.B w[8] zext"); \
      asm volatile(                                                                          \
        "ldr q" #POISON_REG ", [%[p]]\n\t"                                                   \
        "ldr q" #VREG ", [%[v]]\n\t"                                                         \
        "umov %w[uh0], v" #VREG ".h[0]\n\t"  "umov %w[uh3], v" #VREG ".h[3]\n\t"             \
        "umov %w[uh4], v" #VREG ".h[4]\n\t"  "umov %w[uh7], v" #VREG ".h[7]\n\t"             \
        "smov %x[sh0], v" #VREG ".h[0]\n\t"  "smov %x[sh4], v" #VREG ".h[4]\n\t"             \
        "smov %x[sh7], v" #VREG ".h[7]\n\t"                                                  \
        : [uh0] "=&r"(uh[0]), [uh3] "=&r"(uh[3]), [uh4] "=&r"(uh[4]), [uh7] "=&r"(uh[7]),    \
          [sh0] "=&r"(sh64[0]), [sh4] "=&r"(sh64[4]), [sh7] "=&r"(sh64[7])                   \
        : [v] "r"(pat), [p] "r"(poison)                                                      \
        : "v" #VREG, "v" #POISON_REG, "memory");                                             \
      for (int idx : {0, 3, 4, 7}) CHECK_EQ(uh[idx], h_exp[idx], "UMOV.H v" #VREG);          \
      for (int idx : {0, 4, 7}) {                                                            \
        CHECK_EQ(sh64[idx], static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(h_exp[idx]))), "SMOV.H v" #VREG); \
      }                                                                                      \
      asm volatile(                                                                          \
        "ldr q" #POISON_REG ", [%[p]]\n\t"                                                   \
        "ldr q" #VREG ", [%[v]]\n\t"                                                         \
        "umov %w[us0], v" #VREG ".s[0]\n\t"  "umov %w[us1], v" #VREG ".s[1]\n\t"             \
        "umov %w[us2], v" #VREG ".s[2]\n\t"  "umov %w[us3], v" #VREG ".s[3]\n\t"             \
        "smov %x[ss0], v" #VREG ".s[0]\n\t"  "smov %x[ss1], v" #VREG ".s[1]\n\t"             \
        "smov %x[ss2], v" #VREG ".s[2]\n\t"  "smov %x[ss3], v" #VREG ".s[3]\n\t"             \
        : [us0] "=&r"(us[0]), [us1] "=&r"(us[1]), [us2] "=&r"(us[2]), [us3] "=&r"(us[3]),    \
          [ss0] "=&r"(ss64[0]), [ss1] "=&r"(ss64[1]), [ss2] "=&r"(ss64[2]), [ss3] "=&r"(ss64[3]) \
        : [v] "r"(pat), [p] "r"(poison)                                                      \
        : "v" #VREG, "v" #POISON_REG, "memory");                                             \
      for (int idx = 0; idx < 4; ++idx) {                                                    \
        CHECK_EQ(us[idx], static_cast<uint64_t>(s_exp[idx]), "UMOV.S v" #VREG);              \
        CHECK_EQ(ss64[idx], static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(s_exp[idx]))), "SMOV.S v" #VREG); \
      }                                                                                      \
      asm volatile(                                                                          \
        "ldr q" #POISON_REG ", [%[p]]\n\t"                                                   \
        "ldr q" #VREG ", [%[v]]\n\t"                                                         \
        "umov %x[ud0], v" #VREG ".d[0]\n\t"  "umov %x[ud1], v" #VREG ".d[1]\n\t"             \
        "fmov %w[fw], s" #VREG "\n\t"        "fmov %x[fx], d" #VREG "\n\t"                   \
        : [ud0] "=&r"(ud[0]), [ud1] "=&r"(ud[1]), [fw] "=&r"(fmov_w), [fx] "=&r"(fmov_x)     \
        : [v] "r"(pat), [p] "r"(poison)                                                      \
        : "v" #VREG, "v" #POISON_REG, "memory");                                             \
      CHECK_EQ(ud[0], d_exp[0], "UMOV.D[0] v" #VREG);                                        \
      CHECK_EQ(ud[1], d_exp[1], "UMOV.D[1] v" #VREG);                                        \
      CHECK_EQ(fmov_w, static_cast<uint64_t>(s_exp[0]), "FMOV w, s" #VREG);                  \
      CHECK_EQ(fmov_x, d_exp[0], "FMOV x, d" #VREG);                                         \
    } while (0)

  EXTRACT_ALL(23, 7);
  EXTRACT_ALL(31, 15);
  EXTRACT_ALL(2, 18);

  // VFCopySign (BSL with sign-bit mask on high VSX regs v24..v26, incl. +-0.0 and +-qNaN)
  alignas(16) const uint32_t mag_f32[4]  = {0x00000000u, 0xBF800000u, 0x7FC01234u, 0x40490FDBu};
  alignas(16) const uint32_t sign_f32[4] = {0x80000000u, 0x00000000u, 0xFFC00001u, 0x80000000u};
  alignas(16) uint32_t out_f32[4] = {};
  asm volatile(
    "ldr q25, [%[sgn]]\n\t"
    "ldr q26, [%[mag]]\n\t"
    "movi v24.4s, #0x80, lsl #24\n\t"
    "bsl v24.16b, v25.16b, v26.16b\n\t"
    "str q24, [%[out]]\n\t"
    :
    : [sgn] "r"(sign_f32), [mag] "r"(mag_f32), [out] "r"(out_f32)
    : "v24", "v25", "v26", "memory");
  for (int i = 0; i < 4; ++i) {
    const uint32_t exp = (mag_f32[i] & 0x7FFFFFFFu) | (sign_f32[i] & 0x80000000u);
    CHECK_EQ(out_f32[i], exp, "VFCopySign 4s high VSX");
  }
}

// -----------------------------------------------------------------------------
// Section 4 (B4): xxspltib + VectorConstant64 (MOVI / MVNI / FMOV .8b..2d)
// -----------------------------------------------------------------------------
static void TestB4_VectorImmediates() {
  alignas(16) const uint64_t ones[2] = {~0ULL, ~0ULL};
  alignas(16) uint64_t out[2] = {};

  // Q=0 (.8b, .4h, .2s) MUST zero upper 64 bits [127:64] even when destination had ~0ULL!
  asm volatile("ldr q27, [%[ones]]\n\t" "movi v27.8b, #0x80\n\t" "str q27, [%[out]]\n\t"
               : : [ones] "r"(ones), [out] "r"(out) : "v27", "memory");
  CHECK_EQ(out[0], 0x8080808080808080ULL, "MOVI v27.8b #0x80 lo");
  CHECK_EQ(out[1], 0ULL, "MOVI v27.8b #0x80 hi zero");

  asm volatile("movi v27.16b, #0xa5\n\t" "str q27, [%[out]]\n\t"
               : : [out] "r"(out) : "v27", "memory");
  CHECK_EQ(out[0], 0xA5A5A5A5A5A5A5A5ULL, "MOVI v27.16b #0xa5 lo");
  CHECK_EQ(out[1], 0xA5A5A5A5A5A5A5A5ULL, "MOVI v27.16b #0xa5 hi");

  asm volatile("ldr q3, [%[ones]]\n\t" "movi v3.4h, #0x12, lsl #8\n\t" "str q3, [%[out]]\n\t"
               : : [ones] "r"(ones), [out] "r"(out) : "v3", "memory");
  CHECK_EQ(out[0], 0x1200120012001200ULL, "MOVI v3.4h #0x1200 lo");
  CHECK_EQ(out[1], 0ULL, "MOVI v3.4h #0x1200 hi zero");

  asm volatile("mvni v28.8h, #4\n\t" "str q28, [%[out]]\n\t"
               : : [out] "r"(out) : "v28", "memory");
  CHECK_EQ(out[0], 0xFFFBFFFBFFFBFFFBULL, "MVNI v28.8h #4 lo");
  CHECK_EQ(out[1], 0xFFFBFFFBFFFBFFFBULL, "MVNI v28.8h #4 hi");

  asm volatile("mvni v28.4s, #4\n\t" "str q28, [%[out]]\n\t"
               : : [out] "r"(out) : "v28", "memory");
  CHECK_EQ(out[0], 0xFFFFFFFBFFFFFFFBULL, "MVNI v28.4s #4 lo");
  CHECK_EQ(out[1], 0xFFFFFFFBFFFFFFFBULL, "MVNI v28.4s #4 hi");

  // Negative 32-bit float/int splat (tests sign-extended Constant + DupFromGPR(i32))
  asm volatile("fmov v29.4s, #-1.0\n\t" "str q29, [%[out]]\n\t"
               : : [out] "r"(out) : "v29", "memory");
  CHECK_EQ(out[0], 0xBF800000BF800000ULL, "FMOV v29.4s #-1.0 lo");
  CHECK_EQ(out[1], 0xBF800000BF800000ULL, "FMOV v29.4s #-1.0 hi");

  asm volatile("ldr q4, [%[ones]]\n\t" "fmov v4.2s, #1.5\n\t" "str q4, [%[out]]\n\t"
               : : [ones] "r"(ones), [out] "r"(out) : "v4", "memory");
  CHECK_EQ(out[0], 0x3FC000003FC00000ULL, "FMOV v4.2s #1.5 lo");
  CHECK_EQ(out[1], 0ULL, "FMOV v4.2s #1.5 hi zero");

  asm volatile("movi v30.4s, #0x12, msl #8\n\t" "str q30, [%[out]]\n\t"
               : : [out] "r"(out) : "v30", "memory");
  CHECK_EQ(out[0], 0x000012FF000012FFULL, "MOVI v30.4s msl #8 lo");
  CHECK_EQ(out[1], 0x000012FF000012FFULL, "MOVI v30.4s msl #8 hi");

  asm volatile("movi v31.2d, #0xff00ff0000ff00ff\n\t" "str q31, [%[out]]\n\t"
               : : [out] "r"(out) : "v31", "memory");
  CHECK_EQ(out[0], 0xFF00FF0000FF00FFULL, "MOVI v31.2d lo");
  CHECK_EQ(out[1], 0xFF00FF0000FF00FFULL, "MOVI v31.2d hi");
}

// -----------------------------------------------------------------------------
// Section 5 (B5): DC ZVA (CacheLineZero) alignment, bounds, and VZERO_VSX dw0
// -----------------------------------------------------------------------------
static void TestB5_CacheLineZero() {
  uint64_t dczid = 0;
  asm volatile("mrs %[d], dczid_el0" : [d] "=r"(dczid));
  CHECK_EQ((dczid >> 4) & 1u, 0u, "DCZID_EL0.DZP == 0");
  const size_t line_bytes = 4u << (dczid & 0xFu);
  CHECK_EQ(line_bytes, 64u, "DCZID_EL0 line size == 64B");

  alignas(256) uint8_t buf[256];
  const size_t offsets[] = {0, 1, 7, 31, 37, 63};
  for (size_t off : offsets) {
    for (size_t i = 0; i < sizeof(buf); ++i) {
      buf[i] = static_cast<uint8_t>(((i * 73u + 0xA5u) & 0xFFu) | 1u);
    }
    // Make a libc call right before DC ZVA so any host helper call path is
    // exercised alongside VZERO_VSX dw0-only xxpermdi.
    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint8_t* target = buf + 64 + off;
    asm volatile("dc zva, %[p]" : : [p] "r"(target) : "memory");
    for (size_t i = 0; i < 256; ++i) {
      const uint8_t want = (i >= 64 && i < 128)
                             ? 0u
                             : static_cast<uint8_t>(((i * 73u + 0xA5u) & 0xFFu) | 1u);
      if (buf[i] != want) {
        CHECK_EQ(buf[i], want, "DC ZVA byte check");
        break;
      }
    }
  }
}

// -----------------------------------------------------------------------------
// Section 6 (B6): REV16 (VRev16) + TryFuseScalarPopcount + NZCVExitDead stress
// -----------------------------------------------------------------------------
static void TestB6_Rev16AndPopcount() {
  alignas(16) const uint8_t in16[16] = {
    0x00, 0x00, 0x00, 0xFF, 0xFF, 0x00, 0x34, 0x12,
    0x01, 0x80, 0xFE, 0xCA, 0xEF, 0xBE, 0xFF, 0xFF
  };
  alignas(16) const uint64_t ones[2] = {~0ULL, ~0ULL};
  alignas(16) uint8_t out16[16] = {};

  // 128-bit REV16 on v30/v31 (high VSX bank)
  asm volatile("ldr q30, [%[in]]\n\t" "rev16 v31.16b, v30.16b\n\t" "str q31, [%[out]]\n\t"
               : : [in] "r"(in16), [out] "r"(out16) : "v30", "v31", "memory");
  for (int i = 0; i < 16; i += 2) {
    CHECK_EQ(out16[i], in16[i + 1], "REV16.16b even byte");
    CHECK_EQ(out16[i + 1], in16[i], "REV16.16b odd byte");
  }

  // 64-bit REV16 on v4/v5 (must zero upper 64 bits!)
  asm volatile("ldr q5, [%[ones]]\n\t" "ldr q4, [%[in]]\n\t"
               "rev16 v5.8b, v4.8b\n\t" "str q5, [%[out]]\n\t"
               : : [ones] "r"(ones), [in] "r"(in16), [out] "r"(out16) : "v4", "v5", "memory");
  for (int i = 0; i < 8; i += 2) {
    CHECK_EQ(out16[i], in16[i + 1], "REV16.8b even byte");
    CHECK_EQ(out16[i + 1], in16[i], "REV16.8b odd byte");
  }
  for (int i = 8; i < 16; ++i) {
    CHECK_EQ(out16[i], 0u, "REV16.8b upper 64 zero");
  }

  // Scalar popcount fusion: test 64-bit, 32-bit with dirty high 32 bits,
  // Rd == Rn aliasing, uaddlv/saddlv variants, vT live readback, and negative unfused case!
  const uint64_t pop_inputs[] = {
    0ULL, 1ULL, 0x80ULL, 0xFFFFFFFFULL, 0x8000000000000000ULL,
    0x5555555555555555ULL, 0xAAAAAAAAAAAAAAAAULL, 0xDEADBEEFCAFEBABEULL, ~0ULL,
  };
  for (uint64_t v : pop_inputs) {
    const uint64_t x = Launder64(v);
    const uint64_t dirty32 = Launder64(0xFFFFFFFF00000000ULL | static_cast<uint32_t>(v));
    const uint32_t exp64 = RefPopcount64(v);
    const uint32_t exp32 = RefPopcount64(static_cast<uint32_t>(v));

    // (1) GCC/Clang 64-bit idiom on v31 + full 16B v31 readback
    uint64_t out64 = 0;
    alignas(16) uint8_t vread[16];
    std::memset(vread, 0xCC, sizeof(vread));
    asm volatile(
      "fmov d31, %x[in]\n\t"
      "cnt v31.8b, v31.8b\n\t"
      "addv b31, v31.8b\n\t"
      "fmov %w[out], s31\n\t"
      "str q31, [%[vr]]\n\t"
      : [out] "=&r"(out64)
      : [in] "r"(x), [vr] "r"(vread)
      : "v31", "memory");
    CHECK_EQ(out64, exp64, "Popcount64 fused Rd");
    CHECK_EQ(vread[0], exp64, "Popcount64 fused v31[0]");
    for (int i = 1; i < 16; ++i) CHECK_EQ(vread[i], 0u, "Popcount64 fused v31[1..15]==0");

    // (2) 32-bit idiom with dirty upper 32 bits + Rd == Rn aliasing on x5!
    uint64_t alias32 = dirty32;
    asm volatile(
      "fmov s31, %w[io]\n\t"
      "cnt v31.8b, v31.8b\n\t"
      "addv b31, v31.8b\n\t"
      "fmov %w[io], s31\n\t"
      : [io] "+r"(alias32)
      :
      : "v31");
    CHECK_EQ(alias32, exp32, "Popcount32 dirty upper + Rd==Rn alias");

    // (3) uaddlv + umov h[0] on v0, and saddlv + smov x, b[0] on v19
    uint64_t out_uaddlv = 0, out_saddlv = 0;
    asm volatile(
      "fmov d0, %x[in64]\n\t"
      "cnt v0.16b, v0.16b\n\t"
      "uaddlv h0, v0.8b\n\t"
      "umov %w[o1], v0.h[0]\n\t"
      "fmov s19, %w[in32]\n\t"
      "cnt v19.8b, v19.8b\n\t"
      "saddlv h19, v19.8b\n\t"
      "smov %x[o2], v19.b[0]\n\t"
      : [o1] "=&r"(out_uaddlv), [o2] "=&r"(out_saddlv)
      : [in64] "r"(x), [in32] "r"(dirty32)
      : "v0", "v19");
    CHECK_EQ(out_uaddlv, exp64, "Popcount64 uaddlv+umov");
    CHECK_EQ(out_saddlv, exp32, "Popcount32 saddlv+smov");

    // (4) Negative control: intervening vector op must NOT fuse!
    uint64_t out_unfused = 0;
    asm volatile(
      "fmov d31, %x[in]\n\t"
      "cnt v31.8b, v31.8b\n\t"
      "add v31.8b, v31.8b, v31.8b\n\t"
      "addv b31, v31.8b\n\t"
      "fmov %w[out], s31\n\t"
      : [out] "=&r"(out_unfused)
      : [in] "r"(x)
      : "v31");
    CHECK_EQ(out_unfused, exp64 * 2u, "Unfused cnt+add+addv");
  }

  // NZCVExitDead live-across-exit check: carry live NZCV across a taken/not-taken
  // constant branch whose target READS NZCV (ADC / CSEL) before overwriting it!
  for (uint64_t carry_in : {0ULL, 1ULL}) {
    uint64_t r = 0;
    const uint64_t ten = Launder64(10ULL);
    asm volatile(
      "subs xzr, %x[c], #1\n\t" // C=1 when c>=1, C=0 when c==0
      "cbz %x[c], 1f\n\t"       // CBZ does NOT read or write NZCV; target 1f/fallthrough READS C!
      "adc %x[r], xzr, xzr\n\t"
      "b 2f\n"
      "1:\n\t"
      "adc %x[r], xzr, %x[ten]\n"
      "2:\n\t"
      : [r] "=&r"(r)
      : [c] "r"(Launder64(carry_in)), [ten] "r"(ten)
      : "cc");
    CHECK_EQ(r, carry_in ? 1ULL : 10ULL, "NZCV live across CBZ into ADC");
  }
}

static void TestB7_DivRemRev32AndAddp() {
  // 1. 64-bit & 32-bit UDIV, SDIV, UDIV+MSUB, SDIV+MSUB (including 0, -1, INT_MIN)
  const uint64_t u64_vals[] = {0ULL, 1ULL, 2ULL, 7ULL, 42ULL, 0x7fffffffULL, 0x80000000ULL,
                               0xffffffffULL, 0x8000000000000000ULL, 0xffffffffffffffffULL,
                               0x123456789abcdef0ULL};
  for (uint64_t a : u64_vals) {
    for (uint64_t b : u64_vals) {
      uint64_t la = Launder64(a), lb = Launder64(b);
      uint64_t uq, ur, ur_comm, sq, sr, sr_comm;
      asm volatile("udiv %0, %1, %2" : "=r"(uq) : "r"(la), "r"(lb));
      asm volatile("udiv %0, %1, %2\n\tmsub %0, %0, %2, %1" : "=&r"(ur) : "r"(la), "r"(lb));
      asm volatile("udiv %0, %1, %2\n\tmsub %0, %2, %0, %1" : "=&r"(ur_comm) : "r"(la), "r"(lb));
      asm volatile("sdiv %0, %1, %2" : "=r"(sq) : "r"(la), "r"(lb));
      asm volatile("sdiv %0, %1, %2\n\tmsub %0, %0, %2, %1" : "=&r"(sr) : "r"(la), "r"(lb));
      asm volatile("sdiv %0, %1, %2\n\tmsub %0, %2, %0, %1" : "=&r"(sr_comm) : "r"(la), "r"(lb));

      uint64_t exp_uq = (b == 0) ? 0ULL : (a / b);
      uint64_t exp_ur = (b == 0) ? a : (a % b);
      int64_t sa = static_cast<int64_t>(a), sb = static_cast<int64_t>(b);
      uint64_t exp_sq = (sb == 0) ? 0ULL : (sb == -1 ? (0ULL - a) : static_cast<uint64_t>(sa / sb));
      uint64_t exp_sr = (sb == 0) ? a : (sb == -1 ? 0ULL : static_cast<uint64_t>(sa % sb));

      CHECK_EQ(uq, exp_uq, "udiv64");
      CHECK_EQ(ur, exp_ur, "urem64 fused");
      CHECK_EQ(ur_comm, exp_ur, "urem64 commuted fused");
      CHECK_EQ(sq, exp_sq, "sdiv64");
      CHECK_EQ(sr, exp_sr, "srem64 fused");
      CHECK_EQ(sr_comm, exp_sr, "srem64 commuted fused");
    }
  }

  const uint32_t u32_vals[] = {0u, 1u, 2u, 7u, 42u, 0x7fffffffu, 0x80000000u, 0xffffffffu, 0xdeadbeefu};
  for (uint32_t a : u32_vals) {
    for (uint32_t b : u32_vals) {
      // Pollute upper 32 bits of inputs to stress 32-bit zero/sign-extension invariants!
      uint64_t dirty_a = Launder64(0xfeedface00000000ULL | a);
      uint64_t dirty_b = Launder64(0xcafebabe00000000ULL | b);
      uint64_t uq, ur, sq, sr;
      asm volatile("udiv %w0, %w1, %w2" : "=r"(uq) : "r"(dirty_a), "r"(dirty_b));
      asm volatile("udiv %w0, %w1, %w2\n\tmsub %w0, %w0, %w2, %w1" : "=&r"(ur) : "r"(dirty_a), "r"(dirty_b));
      asm volatile("sdiv %w0, %w1, %w2" : "=r"(sq) : "r"(dirty_a), "r"(dirty_b));
      asm volatile("sdiv %w0, %w1, %w2\n\tmsub %w0, %w0, %w2, %w1" : "=&r"(sr) : "r"(dirty_a), "r"(dirty_b));

      uint64_t exp_uq = (b == 0) ? 0u : (a / b);
      uint64_t exp_ur = (b == 0) ? a : (a % b);
      int32_t sa = static_cast<int32_t>(a), sb = static_cast<int32_t>(b);
      uint64_t exp_sq = (sb == 0) ? 0u : (sb == -1 ? static_cast<uint32_t>(0u - a) : static_cast<uint32_t>(sa / sb));
      uint64_t exp_sr = (sb == 0) ? a : (sb == -1 ? 0u : static_cast<uint32_t>(sa % sb));

      CHECK_EQ(uq, exp_uq, "udiv32 + high-zero");
      CHECK_EQ(ur, exp_ur, "urem32 fused + high-zero");
      CHECK_EQ(sq, exp_sq, "sdiv32 + high-zero");
      CHECK_EQ(sr, exp_sr, "srem32 fused + high-zero");
    }
  }

  // Aliasing trap: `udiv xT, xT, xB ; msub xT, xT, xB, xT` MUST NOT fuse as urem(xT, xB)!
  // Sequential semantics: q = 20 / 3 = 6; r = q - q * 3 = 6 - 18 = -12.
  {
    uint64_t xt = Launder64(20), xb = Launder64(3);
    asm volatile("udiv %0, %0, %1\n\tmsub %0, %0, %1, %0" : "+&r"(xt) : "r"(xb));
    CHECK_EQ(xt, static_cast<uint64_t>(-12LL), "udiv+msub Rd==Rn aliasing must NOT fuse");
  }

  // 2. REV32 Xd, Xn
  {
    uint64_t in = Launder64(0x0102030405060708ULL), out = 0;
    asm volatile("rev32 %0, %1" : "=r"(out) : "r"(in));
    CHECK_EQ(out, 0x0403020108070605ULL, "rev32 x");
  }

  // 3. Scalar ADDP Dd, Vn.2D (on both V2 and V26 to test both VSX halves)
  {
    uint64_t lo = Launder64(0x1111222233334444ULL);
    uint64_t hi = Launder64(0x0102030405060708ULL);
    uint64_t r0 = 0, r1 = 0, hi_after = 1;
    asm volatile(
      "ins v26.d[0], %[lo]\n\t"
      "ins v26.d[1], %[hi]\n\t"
      "addp d27, v26.2d\n\t"
      "umov %[r0], v27.d[0]\n\t"
      "umov %[hi_after], v27.d[1]\n\t"
      "ins v2.d[0], %[lo]\n\t"
      "ins v2.d[1], %[hi]\n\t"
      "addp d2, v2.2d\n\t"
      "umov %[r1], v2.d[0]\n\t"
      : [r0] "=&r"(r0), [r1] "=&r"(r1), [hi_after] "=&r"(hi_after)
      : [lo] "r"(lo), [hi] "r"(hi)
      : "v2", "v26", "v27");
    CHECK_EQ(r0, lo + hi, "addp d27, v26.2d");
    CHECK_EQ(hi_after, 0ULL, "addp d27 upper 64 bits zeroed");
    CHECK_EQ(r1, lo + hi, "addp d2, v2.2d aliasing");
  }
}

int main(int argc, char** argv) {
  if (argc > 1 && std::strcmp(argv[1], "fail-control") == 0) {
    CHECK_EQ(1, 2, "deliberate positive-control failure");
    return g_failures == 0 ? 0 : 1;
  }
  TestB1_FlagsAndMasks();
  TestB2_HighZeroAndSelect();
  TestB3_VSXExtractAndCopySign();
  TestB4_VectorImmediates();
  TestB5_CacheLineZero();
  TestB6_Rev16AndPopcount();
  TestB7_DivRemRev32AndAddp();
  if (g_failures == 0) {
    std::printf("ALL_TRACK_B_OK\n");
    return 0;
  }
  return 1;
}
EOF

"${A64_CC[@]}" -nostdlib -static -O2 "$w/probe_ir.c" -o "$w/bin/probe_ir" || exit 2
"${A64_CXX[@]}" "$w/probe_track_b.cpp" -o "$w/bin/probe_track_b" || exit 2

# -----------------------------------------------------------------------------
# 0. Positive control: probe_track_b fail-control MUST fail
# -----------------------------------------------------------------------------
ctrl_out=$(run_emu "$emu" new "$w/cache" "$w/bin/probe_track_b" fail-control)
ctrl_rc=$?
if [ "$ctrl_rc" != 0 ] && printf '%s\n' "$ctrl_out" | grep -q "deliberate positive-control failure"; then
  ok "positive control: deliberate mismatch is caught (rc=$ctrl_rc)"
else
  bad "positive control did NOT fail as expected: rc=$ctrl_rc out='$ctrl_out'"
fi

# -----------------------------------------------------------------------------
# 1. Run probe_track_b across all 6 runtime modes!
# -----------------------------------------------------------------------------
run_mode_check() {
  local label=$1 cdir="$w/cache-$1"
  shift
  mkdir -p "$cdir"
  local out rc
  out=$(run_emu "$emu" new "$cdir" "$@" "$w/bin/probe_track_b")
  rc=$?
  if [ "$rc" = 0 ] && printf '%s\n' "$out" | grep -qx "ALL_TRACK_B_OK"; then
    ok "probe_track_b ($label): ALL_TRACK_B_OK"
  else
    bad "probe_track_b ($label) failed: rc=$rc out='$out'"
  fi
}

run_mode_check "default"
run_mode_check "maxinst1"        POWERARM_MAXINST=1
run_mode_check "disableisa30"    POWERARM_HOSTFEATURES=disableisa30
run_mode_check "vsxclasses0"     POWERARM_VSXCLASSES=0
run_mode_check "zexttrap"        POWERARM_ZEXTTRAP=1
run_mode_check "nzcv_canary"     POWERARM_NZCVEXITDEAD=canary

# -----------------------------------------------------------------------------
# 2. IR & Config-Default Verification (TestNZ, VRev16, Popcount, ExitsAssumeNZCVDead, VSXClasses)
# -----------------------------------------------------------------------------
mkdir -p "$w/cache-ir1" "$w/cache-ir2"
ir_out=$(run_emu "$emu" new "$w/cache-ir1" POWERARM_DUMPIR=stderr POWERARM_PASSMANAGERDUMPIR=afteropt "$w/bin/probe_ir")
ir_rc=$?
if [ "$ir_rc" != 0 ]; then
  bad "probe_ir failed under DUMPIR: rc=$ir_rc"
else
  if printf '%s\n' "$ir_out" | grep -q "TestNZ" && ! printf '%s\n' "$ir_out" | grep -q "AndWithFlags"; then
    ok "B1 IR: TST #imm emitted TestNZ directly with 0 AndWithFlags nodes"
  else
    bad "B1 IR: expected TestNZ without AndWithFlags in probe_ir"
  fi
  if printf '%s\n' "$ir_out" | grep -q "VRev16"; then
    ok "B6 IR: REV16 emitted VRev16 IR op"
  else
    bad "B6 IR: expected VRev16 in probe_ir"
  fi
  if printf '%s\n' "$ir_out" | grep -qw "Popcount"; then
    ok "B6 IR: fmov+cnt+addv+fmov fused to scalar Popcount IR op"
  else
    bad "B6 IR: expected fused Popcount in probe_ir"
  fi
  if printf '%s\n' "$ir_out" | grep -q "ExitsAssumeNZCVDead=1"; then
    ok "B6 default: NZCVExitDead is ON by default (ExitsAssumeNZCVDead=1 without env override)"
  else
    bad "B6 default: expected ExitsAssumeNZCVDead=1 by default"
  fi
  if printf '%s\n' "$ir_out" | grep -qw "A64URem" && printf '%s\n' "$ir_out" | grep -qw "A64SRem" && printf '%s\n' "$ir_out" | grep -qw "Rev32"; then
    ok "B7 IR: UDIV+MSUB -> A64URem, SDIV+MSUB -> A64SRem, REV32 -> Rev32"
  else
    bad "B7 IR: expected A64URem, A64SRem, and Rev32 in probe_ir"
  fi
fi

# Positive control for POWERARM_NOPOPCNTFUSION=1 kill switch
ir_nofuse=$(run_emu "$emu" new "$w/cache-ir2" POWERARM_NOPOPCNTFUSION=1 POWERARM_DUMPIR=stderr POWERARM_PASSMANAGERDUMPIR=afteropt "$w/bin/probe_ir")
if ! printf '%s\n' "$ir_nofuse" | grep -qw "Popcount" && printf '%s\n' "$ir_nofuse" | grep -qw "VPopcount"; then
  ok "B6 control: POWERARM_NOPOPCNTFUSION=1 disables fusion and emits VPopcount"
else
  bad "B6 control: POWERARM_NOPOPCNTFUSION=1 did NOT disable Popcount fusion"
fi

# Verify VSXClasses=true default via CodeCacheConfigId filename parity with POWERARM_VSXCLASSES=1
cache_id_of() {
  local which_emu=$1 tag=$2 sub=$3
  shift 3
  local d="$w/cid-$tag-$sub"
  mkdir -p "$d"
  run_emu "$which_emu" "$tag" "$d" POWERARM_ENABLECODECACHINGWIP=1 POWERARM_CODECACHESCOPE=all "$@" "$w/bin/probe_ir" >/dev/null
  local f=""
  for _ in $(seq 1 25); do
    f=$(find "$d" -type f ! -name '*.lock' ! -name '*.tmp.*' -printf '%f\n' 2>/dev/null | sort | head -n 1)
    [ -n "$f" ] && break
    sleep 0.1
  done
  # Namespace/segment name encodes ConfigId; strip trailing segment suffix after last '.'
  printf '%s' "${f%.*}"
}

cid_def=$(cache_id_of "$emu" new def)
cid_vsx1=$(cache_id_of "$emu" new vsx1 POWERARM_VSXCLASSES=1)
cid_vsx0=$(cache_id_of "$emu" new vsx0 POWERARM_VSXCLASSES=0)
if [ -n "$cid_def" ] && [ "$cid_def" = "$cid_vsx1" ] && [ "$cid_def" != "$cid_vsx0" ]; then
  ok "B3 default: VSXClasses=true by default (default ConfigId matches VSXCLASSES=1 and differs from VSXCLASSES=0)"
else
  bad "B3 default: ConfigId mismatch (def='$cid_def' vsx1='$cid_vsx1' vsx0='$cid_vsx0')"
fi

if [ -n "$base_emu" ]; then
  mkdir -p "$w/base-ir"
  base_ir=$(run_emu "$base_emu" base "$w/base-ir" POWERARM_DUMPIR=stderr POWERARM_PASSMANAGERDUMPIR=afteropt "$w/bin/probe_ir")
  if ! printf '%s\n' "$base_ir" | grep -q "ExitsAssumeNZCVDead=1" && ! printf '%s\n' "$base_ir" | grep -qw "VRev16" && ! printf '%s\n' "$base_ir" | grep -qw "Popcount"; then
    ok "baseline controls fired: baseline lacks VRev16, Popcount fusion, and default ExitsAssumeNZCVDead=1"
  else
    bad "baseline IR control did NOT fire as expected"
  fi
  base_cid_def=$(cache_id_of "$base_emu" base def)
  base_cid_vsx0=$(cache_id_of "$base_emu" base vsx0 POWERARM_VSXCLASSES=0)
  if [ -n "$base_cid_def" ] && [ "$base_cid_def" = "$base_cid_vsx0" ]; then
    ok "baseline VSXClasses control fired: baseline defaulted to VSXClasses=false"
  else
    bad "baseline VSXClasses control did NOT fire (def='$base_cid_def' vsx0='$base_cid_vsx0')"
  fi
fi

echo "# check-track-b: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
