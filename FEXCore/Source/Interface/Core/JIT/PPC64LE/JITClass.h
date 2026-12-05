// SPDX-License-Identifier: MIT
// PPC64LE JIT backend class definition.
// Analogous to FEXCore/Source/Interface/Core/JIT/JITClass.h
#pragma once

#include "Interface/Core/ArchHelpers/PPC64Emitter.h"
#include <FEXCore/Utils/ArchHelpers/PPC64.h>
#include "Interface/Core/CPUBackend.h"
#include "Interface/Core/JIT/PPC64LE/NZCVExitCensus.h"
#include "Interface/Core/JIT/Relocations.h"
#include "Interface/IR/IR.h"
#include "Interface/IR/IntrusiveIRList.h"
#include "Interface/IR/RegisterAllocationData.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/IR/IR.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/fextl/list.h>
#include <FEXCore/fextl/map.h>
#include <FEXCore/fextl/unordered_map.h>
#include <FEXCore/fextl/memory.h>
#include <FEXCore/fextl/string.h>
#include <FEXCore/fextl/vector.h>
#include <FEXCore/Utils/LongJump.h>

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>
#include <variant>

namespace FEXCore::Core  { struct InternalThreadState; }
namespace FEXCore::Context { struct ExitFunctionLinkData; }
namespace FEXCore::IR { class RegisterAllocationPass; }

namespace FEXCore::CPU {

// RDRAND fallback (POWER8 has no `darn`); defined in JIT.cpp.
extern "C" uint64_t PPC64_RDRAND();

// Indices into the ppc64le helper-address table pointed at by
// CpuStateFrame::PPC64_HelperTable. Each entry holds the absolute host
// address of one JIT-callable C helper. The table itself is a static
// namespace-scope array in JIT.cpp; the pointer to it is written to
// CpuStateFrame in PPC64JITCore's constructor. Adding a new helper here
// requires (a) a new PPC64_HELPER_* enumerator, (b) an initializer in the
// same file's PPC64Helpers array, and (c) an emitter site that loads via
// `ld TMP1, PPC64_HelperTable_off(STATE); ld TMP1, IDX*8(TMP1)`.
// Enumerator order defines the offset — do not reorder without rebuilding
// every code cache (P3.2/P3.3 will make this a hard cache invariant; today
// no cache is live). Kept as scoped constants (not `enum class`) so the
// arithmetic reads naturally at emit sites: `IDX * 8`.
enum PPC64HelperIndex : uint32_t {
  PPC64_HELPER_SplitLockEmulate = 0,
  PPC64_HELPER_VAESImc,
  PPC64_HELPER_VAESEnc,
  PPC64_HELPER_VAESEncLast,
  PPC64_HELPER_VAESDec,
  PPC64_HELPER_VAESDecLast,
  PPC64_HELPER_VSha1H,
  PPC64_HELPER_VSha1C,
  PPC64_HELPER_VSha1M,
  PPC64_HELPER_VSha1P,
  PPC64_HELPER_VSha1SU1,
  PPC64_HELPER_VSha256H,
  PPC64_HELPER_VSha256H2,
  PPC64_HELPER_VSha256U0,
  PPC64_HELPER_VSha256U1,
  PPC64_HELPER_PCLMUL,
  PPC64_HELPER_RDRAND,
  PPC64_HELPER_CRC32,
  PPC64_HELPER_MAX,
};

// Returns the process-lifetime helper-address table. Written into
// CpuStateFrame::PPC64_HelperTable at PPC64JITCore construction. Defined in
// VectorOps.cpp because most helpers only have file-scope visibility there.
uint64_t* GetPPC64HelperTable();

// Byte size of one PPC64HelperTable slot (a raw uint64_t function address).
static constexpr int16_t PPC64HelperSlotSize = 8;

// -------------------------------------------------------------------------
// 128-bit constant pool
// -------------------------------------------------------------------------
// Several vector lowerings need a 16-byte constant that vspltis* cannot
// build. Each such site used to materialise it inline: LoadConstant (up to
// five instructions for a full 64-bit immediate), two stds to the red zone,
// an addi, and an lvx reading back what those stds had just written -- a
// store-hit-load on POWER8, per constant, per emission. A pooled load is
// three instructions and touches no store queue.
//
// The pool shares one allocation with the helper-address table so that the
// existing CpuStateFrame::PPC64_HelperTable pointer reaches both and no new
// CpuStateFrame field is needed. Helpers is first (so the published pointer
// is unchanged and still points at helper slot 0) and Constants is forced to
// a 16-byte boundary within a 16-byte-aligned object, which is what lvx
// requires -- it truncates the low four bits of the effective address, so a
// misaligned pool would silently read the wrong 16 bytes.
//
// Entries are stored exactly as the inline sequences wrote them: element
// [2*i] is the doubleword that went to the *low* address (r1-16) and [2*i+1]
// the one that went to r1-8, so a pooled lvx reproduces the old register
// image byte for byte with no endianness reasoning required.
//
// Enumerator order defines the offset, same caveat as the helper table.
enum PPC64VConstIndex : uint32_t {
  PPC64_VCONST_F32_2P31 = 0,   // splat f32(2^31)   -- f32->i32 overflow bound
  PPC64_VCONST_I32_MIN,        // splat i32 INT_MIN -- x86 integer-indefinite
  PPC64_VCONST_F64_2P63,       // splat f64(2^63)   -- f64->i64 overflow bound
  PPC64_VCONST_I64_MIN,        // splat i64 INT64_MIN
  PPC64_VCONST_PACK_DW_LO_I32, // vperm control: pack each dw's low i32 to LE-low
  PPC64_VCONST_LANE0_MASK_F32, // {~0u,0,0,0} in guest byte order: selects LE elem0 for xxsel
  PPC64_VCONST_F64_2P31,       // splat f64(2^31)   -- f64->i32 overflow bound (CVTPD2DQ)
  // CRC-32C via vpmsumd Barrett reduction (DEF_OP(CRC32), ALUOps.cpp). Both
  // live in dw0 with dw1 zero so vpmsumd's unused doubleword product
  // vanishes. Derived and verified symbolically (200k random vectors per
  // SrcSize against a bitwise reference) in unittests/GuestCrypto/crc32_derive.py:
  //   CRC32C_MU = reflect64(floor(x^96 / P) - x^64), P = 0x11EDC6F41
  //   CRC32C_P  = reflect33(P)
  PPC64_VCONST_CRC32C_MU,
  PPC64_VCONST_CRC32C_P,
  // VAddP (phaddw/phaddd/phaddb-class) vperm controls: even/odd element
  // selectors over [VL:VU], per element size, for the 128-bit and MMX (64-bit
  // RegSize) layouts. Values copied verbatim from the old inline builds in
  // DEF_OP(VAddP) — entry [+0] is what went to r1-16, [+1] to r1-8.
  PPC64_VCONST_ADDP_EVEN_B,  PPC64_VCONST_ADDP_ODD_B,
  PPC64_VCONST_ADDP_EVEN_H,  PPC64_VCONST_ADDP_ODD_H,
  PPC64_VCONST_ADDP_EVEN_W,  PPC64_VCONST_ADDP_ODD_W,
  PPC64_VCONST_ADDP_EVEN_B64, PPC64_VCONST_ADDP_ODD_B64,
  PPC64_VCONST_ADDP_EVEN_H64, PPC64_VCONST_ADDP_ODD_H64,
  PPC64_VCONST_ADDP_EVEN_W64, PPC64_VCONST_ADDP_ODD_W64,
  // VUMulH/VSMulH i16: vperm control interleaving the high halfwords of the
  // vmulo/vmule pair back into element order. Shared by both signednesses.
  PPC64_VCONST_MULH_HI_I16,
  // Splat f64(1.0) — numerator for VFRecp/VFRSqrt i64 xvdivdp paths.
  PPC64_VCONST_F64_ONE,
  // CRC-32 (polynomial 0x04C11DB7, A64 CRC32B/H/W/X) Barrett constants, the
  // same derivation as CRC32C_MU/CRC32C_P with P = 0x104C11DB7.
  PPC64_VCONST_CRC32_MU,
  PPC64_VCONST_CRC32_P,
  PPC64_VCONST_MAX,
};

struct alignas(16) PPC64RuntimeTables {
  uint64_t Helpers[PPC64_HELPER_MAX];
  alignas(16) uint64_t Constants[2 * PPC64_VCONST_MAX];
};

// Byte offset of the constant pool from the published helper-table pointer.
static constexpr int16_t PPC64VConstPoolOffset = offsetof(PPC64RuntimeTables, Constants);
static constexpr int16_t PPC64VConstSlotSize = 16;
static_assert(PPC64VConstPoolOffset % 16 == 0, "lvx truncates the low 4 EA bits; pool must be 16-byte aligned");
static_assert(PPC64VConstPoolOffset + PPC64VConstSlotSize * (PPC64_VCONST_MAX - 1) <= INT16_MAX,
              "constant pool displacement must fit li's signed 16-bit immediate");
// ISA 3.0's lxv holds the displacement itself, in a DQ field covering EA bits
// 4:15. Both conditions above together give that for free -- a multiple of 16
// that fits a signed 16-bit field is at most 32752 -- but the DQ arm of
// EmitLoadPPC64VConst depends on it, so say so here rather than inferring it.
static_assert(PPC64VConstSlotSize % 16 == 0 && PPC64VConstPoolOffset + PPC64VConstSlotSize * (PPC64_VCONST_MAX - 1) <= 32752,
              "constant pool displacement must also fit lxv's DQ field");

// -------------------------------------------------------------------------
// Block linking (constant-target JUMP exits only)
// -------------------------------------------------------------------------
// Data record emitted directly after each per-exit jump thunk in the code
// buffer. Layout contract shared by four sites, all in this backend:
//   - CompileCode's thunk emission (JIT.cpp) writes it via dc64,
//   - the thunk's linked-out-of-range leg loads HostCode from it,
//   - ExitFunctionLinkWithRecord (JIT.cpp) reads GuestRIP / writes HostCode
//     and computes the in-block patch site from CallerOffset,
//   - the delinkers (JIT.cpp) restore the stashed original words.
// The first three fields deliberately mirror Context::ExitFunctionLinkData
// (HostCode / GuestRIP / CallerOffset); the pointer registered with
// GuestToHostMap::AddBlockLink is a cast of this record. The two Orig*Word
// fields stash the exact pre-link instruction words so delinking is a
// byte-identical restore rather than a re-computation.
// PPC64BlockLinkRecord and PPC64LinkRecordFromThunkStart are defined in
// Interface/Core/ArchHelpers/PPC64Emitter.h.

class PPC64VSXReexport;

// Not `final`: PPC64VSXReexport derives from it privately so that a VSX-clean
// lowering sees only a re-exported subset of this class. Nothing ever
// constructs a derived object -- see the comment above PPC64VSXReexport.
class PPC64JITCore : public CPUBackend, public PPC64EmitterBase {
  // The view re-exports members of this class by name, including private ones
  // (the FP cold-stub bookkeeping, the host-feature pointers).
  friend class PPC64VSXReexport;

public:
  explicit PPC64JITCore(FEXCore::Context::ContextImpl* ctx,
                        FEXCore::Core::InternalThreadState* Thread);
  ~PPC64JITCore() override;

  [[nodiscard]]
  CPUBackend::CompiledCode CompileCode(uint64_t Entry, uint64_t Size, bool SingleInst,
                                       const FEXCore::IR::IRListView* IR,
                                       FEXCore::Core::DebugData* DebugData,
                                       bool CheckTF) override;

  void ClearCache() override;

  void ClearRelocations() override { Relocations.clear(); }

  static uint64_t ExitFunctionLink(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestRIP);

  // Block-linking variant, reached only from a link thunk's LinkPath leg via
  // the dispatcher's ExitFunctionLinkerWithRecord stub. Looks up or compiles
  // Record->GuestRIP, then — re-validated under the LookupCache WRITE lock —
  // registers the link and backpatches either the in-block patch site
  // (in ±32MiB `b` range) or the thunk (out of range). Returns the host code
  // address to dispatch to (0 if the block cannot be compiled).
  static uint64_t ExitFunctionLinkWithRecord(FEXCore::Core::CpuStateFrame* Frame,
                                             FEXCore::Context::ExitFunctionLinkData* Record);

  fextl::vector<FEXCore::CPU::Relocation> TakeRelocations(uint64_t GuestBaseAddress) override {
    // S3.7-C4: rebase RELOC_GUEST_RIP_* against the caller-supplied guest
    // base. On-disk format stores GuestRIP.GuestRIP as a delta from that
    // base, and ApplyCodeRelocations reconstructs the absolute value via
    // `GuestEntry + delta` on load. Mirror of ARM64
    // Arm64Relocations.cpp:105-119 including its non-idempotency — call at
    // most once per compile.
    for (auto& Reloc : Relocations) {
      switch (Reloc.Header.Type) {
      case FEXCore::CPU::RelocationTypes::RELOC_GUEST_RIP_MOVE:
      case FEXCore::CPU::RelocationTypes::RELOC_GUEST_RIP_LITERAL:
        Reloc.GuestRIP.GuestRIP -= GuestBaseAddress;
        break;
      default:
        break;
      }
    }
    return std::move(Relocations);
  }

  // HostFeatures.SupportsISA30 / SupportsISA31, for inline emitters and file-local
  // template helpers in MemoryOps.cpp. ContextImpl is incomplete here, so CTX cannot
  // be dereferenced inline; defined beside ProjectXERUsesMcrxrx in JIT.cpp.
  [[nodiscard]] bool HostSupportsISA30() const;
  [[nodiscard]] bool HostSupportsISA31() const;

private:
  FEXCore::Context::ContextImpl*     CTX {};
  const FEXCore::IR::IRListView*     IR {};
  uint64_t                           Entry {};
  CPUBackend::CompiledCode           CodeData {};

  // Per-block jump targets
  fextl::vector<PPC64Emitter::Label> JumpTargets;

  PPC64Emitter::Label* JumpTarget(IR::Ref Node) {
    auto Block = IR->GetOp<IR::IROp_CodeBlock>(Node);
    return &JumpTargets[Block->ID];
  }

  PPC64Emitter::Label* JumpTarget(IR::OrderedNodeWrapper Node) {
    auto Block = IR->GetOp<IR::IROp_CodeBlock>(Node);
    return &JumpTargets[Block->ID];
  }

  // -------------------------------------------------------------------------
  // Spin-loop SMT priority hints (FEX_DISABLESPINLOOPHINT kill switch).
  // AnalyzeSpinLoops (JIT.cpp) fills these per compile; DEF_OP(CondJump)/
  // DEF_OP(Jump) consult them per emitted edge via EmitSpinEdgeHint.
  // Edges are keyed (from CodeBlock ID << 32) | to CodeBlock ID. Plain
  // vectors + linear scan: a compile unit rarely carries more than one spin
  // loop, so these hold a handful of entries at most.
  // -------------------------------------------------------------------------
  bool SpinLoopHintEnabled {};
  fextl::vector<uint64_t> SpinBackedges;     // edges that re-enter a spin loop
  fextl::vector<uint64_t> SpinRestoreEdges;  // edges that leave a spin loop
  uint32_t CurrentBlockID {UINT32_MAX};      // IROp_CodeBlock::ID being emitted

  // Fallthrough elision (FEX_NOFALLTHROUGH kill switch): the CodeBlock ID of
  // the block emitted immediately after the current one, or UINT32_MAX when
  // there is none or falling into it would be unsound. DEF_OP(Jump)/
  // DEF_OP(CondJump) skip their trailing `b` when the edge targets this
  // block. CompileCode's block loop maintains it, and only ever sets it for a
  // non-EntryPoint successor: EntryPoint blocks emit an out-of-band prologue
  // (legacy InlineJITBlockHeader store under FEX_NOBLOCKHEADER=0, suspend
  // poke, spill-frame stdu) BEFORE their
  // intra-unit JumpTarget label binds, and intra-unit edges must land after
  // that prologue — falling into it would run the stdu on an already-live
  // frame. A fallthrough target is by construction forward/unbound, so the
  // backward-edge suspend poke in the jump handlers is never skipped by this.
  uint32_t FallthroughBlockID {UINT32_MAX};

  // P6 conditional-exit shape (DEF_OP(CondJump)): the IDs of the two blocks
  // emitted after the current one (UINT32_MAX when absent or an EntryPoint),
  // and, per CodeBlock ID, whether the block is nothing but a constant-target
  // plain ExitFunction. Filled by CompileCode before the block loop.
  uint32_t NextBlockID {UINT32_MAX};
  uint32_t NextNextBlockID {UINT32_MAX};
  fextl::vector<uint32_t> BlockEmissionIDs;
  fextl::vector<uint8_t> ConstExitOnlyBlock;

  // Short conditional branches to forward blocks of the unit (DEF_OP(CondJump)).
  // A `bc` reaches +-32 KB, so each one goes through a private label that is
  // bound at its target block, or at an island (`b over; b Target`) emitted
  // between IR ops once the branch is kShortCondIslandAge bytes old. Kept in
  // emission order, so the front entry is the oldest.
  struct ShortCondBranch {
    uint32_t BlockID;
    size_t Offset;
    PPC64Emitter::Label Label {};
  };
  fextl::list<ShortCondBranch> ShortCondBranches;
  static constexpr size_t kShortCondIslandAge = 12000;
  PPC64Emitter::Label* ShortCondLabel(uint32_t BlockID) {
    ShortCondBranches.push_back({BlockID, GetOffset()});
    return &ShortCondBranches.back().Label;
  }
  void BindShortCondBranches(uint32_t BlockID);
  void EmitShortCondIsland();

  // -------------------------------------------------------------------------
  // A64 FP cold blocks (DEF_OP(A64FArith), A64FPOps.cpp).
  // See docs/powerarm/COLD-BLOCK-DESIGN.md §4-§6 for the whole mechanism.
  //
  // The hot path of a fused A64 FP op is the plain VSX instruction plus
  // `xvcmpeq{dp,sp}. VTMP1, Dst, Dst; bc 4,24,.cold`, and the ARM-exact NaN
  // fix-up lives out of line. The fix-up cannot be an IR block: no non-fixed
  // SSA value crosses a block edge (ConstrainedRAPass resets Class.Available
  // per block), so both halves must be one IR op and the cold half must be
  // host-level labels only.
  //
  // Placement mirrors ShortCondBranches above, and for the same reason: the
  // site's `bc` reaches ±32 KB. Stubs are flushed under a `b over` island
  // between IR ops once the oldest pending site is kShortCondIslandAge bytes
  // old OR kFPColdStubFlushCount stubs are pending (the count bound is what
  // keeps the LAST stub of a flush in reach of the FIRST site: worst-case
  // distance is the age bound plus the flush's own stub bytes), and whatever
  // is left is flushed at the unit tail, before the ShortCondBranches
  // unbound-check in CompileCode. A stub is always emitted after its site, so
  // the `bc` is forward and the stub's `b` back to Join is backward and bound.
  //
  // Everything lands inside the code buffer, like the shared spill stubs, so
  // the signal delegator's IsAddressInCodeBuffer "SRA may be live" proxy holds
  // for a signal delivered mid-stub. No absolute addresses, so nothing new for
  // RetainRelocations or the code cache.
  struct FPColdStub {
    enum class Kind : uint8_t { Arith, MinMax, MulAdd };
    Kind Kind { Kind::Arith };
    size_t SiteOffset {};              // offset of the site's `bc`, for the reach check
    PPC64Emitter::Label Entry {};      // the `bc` target; bound at the stub
    PPC64Emitter::Label Join {};       // bound at the site, right after the `bc`
    // VSXR, not VR: the sites are VSX-clean lowerings now, so an operand may
    // be a guest V16-V31 in the low bank. The stub's own body was already
    // VSX-form throughout -- it ran on vs3-vs10 -- and converted these by hand
    // with AsVSX at every use.
    PPC64Emitter::VSXR Dst {};
    PPC64Emitter::VSXR A {};           // Vector1 / Addend, or VTMP2 when Dst aliased it
    PPC64Emitter::VSXR B {};           // Vector2 / Vector1, or VTMP2 when Dst aliased it
    PPC64Emitter::VSXR C {};           // Vector2 (MulAdd)
    uint8_t Op {};                     // IROp_A64FArith::Op
    bool IsMax {};                     // IROp_A64FMinMax::IsMax
    bool IsNumber {};                  // IROp_A64FMinMax::IsNumber
    bool Is64 {};                      // ElementSize == i64Bit
  };
  fextl::list<FPColdStub> FPColdStubs;
  static constexpr size_t kFPColdStubFlushCount = 256;

  // -------------------------------------------------------------------------
  // Guest memory table: the page-crossing arms of DEF_OP(GuestTableOffset) and
  // DEF_OP(GuestTableReuse).
  //
  // Whether an access runs past the end of its 4 KiB page is known from the
  // guest address alone, before the table entry has been loaded, and it almost
  // never does. So the hot path is `rldicl ; cmpldi cr7 ; bge- .cold` -- for a
  // new lookup followed by the `rldicr` that clears the entry's flag bit --
  // and the arm that looks at the flag and adds 2^62 lives out of line. Same
  // placement rules as the FP cold stubs above (flushed at the same two
  // points, for the same `bc` reach reason). A stub writes TMP1, TMP2, CR7 and
  // Dst; its one load is from the table, never from guest memory.
  //
  // Reach: a stub is at most 18 instructions (72 bytes; the reuse arm with a
  // five-instruction table address). When an island is emitted the oldest site
  // is at most kShortCondIslandAge old, give or take the op that crossed the
  // line; the FP stubs flushed at the same point come first and are at most
  // 256 * 32 bytes plus their shared bodies; and then come at most
  // kTableCrossStubFlushCount of these. 12000 + ~8700 + 96 * 72 is under 28000
  // of the 32764 a `bc` reaches.
  struct TableCrossStub {
    size_t SiteOffset {};              // offset of the site's `bc`, for the reach check
    PPC64Emitter::Label Entry {};      // the `bc` target; bound at the stub
    PPC64Emitter::Label Join {};       // bound at the end of the site's hot path
    bool Reuse {};
    PPC64Emitter::GPR Dst {};
    PPC64Emitter::GPR Source {};       // the table entry, or for Reuse the value passed through
    // Reuse only: the entry is read again from Table for guest address Addr + Bias.
    PPC64Emitter::GPR Addr {};
    int32_t Bias {};
    uint16_t Extent {};
    uint8_t IndexBits {};
    uint64_t Table {};
  };
  fextl::list<TableCrossStub> TableCrossStubs;
  static constexpr size_t kTableCrossStubFlushCount = 96;
  void EmitTableCrossStubs(bool BranchOver);

  // Checked guest stores (Context::SetGuestStoreTrapRegion, DEF_OP(StoreMem)): the arm taken
  // when the store's host address is in the embedder's store trap region. It hands the store
  // to the shared thunk (PPC64EmitterBase::EmitGuestStoreThunk) and, if the embedder carried
  // it out, joins behind the store; otherwise it goes back and makes the store, which faults.
  //
  // Reach: a stub is at most 19 instructions (76 bytes; a constant value that needs five
  // instructions). They are flushed at the same island point as the stubs above and come
  // after them, at most kGuestStoreStubFlushCount at a time: 28000 + 40 * 76 is still under
  // the 32764 a `bc` reaches.
  struct GuestStoreStub {
    enum class ValueKind : uint8_t { Register, Constant, Vector };
    size_t SiteOffset {};              // offset of the site's `bc`, for the reach check
    PPC64Emitter::Label Entry {};      // the `bc` target; bound at the stub
    PPC64Emitter::Label Retry {};      // bound behind the site's `bc`: the store as it would have been made
    PPC64Emitter::Label Join {};       // bound behind the store
    PPC64Emitter::GPR Host {};
    ValueKind Kind {};
    uint8_t Size {};
    PPC64Emitter::GPR Value {};
    uint64_t Constant {};
    PPC64Emitter::VSXR Vector {vsx(0)};
  };
  fextl::list<GuestStoreStub> GuestStoreStubs;
  static constexpr size_t kGuestStoreStubFlushCount = 40;
  // Emits the test and its branch for a store through Host, and returns the stub to fill in.
  // Writes TMP1 and CR7.
  GuestStoreStub* BeginGuestStoreCheck(PPC64Emitter::GPR Host);
  void EmitGuestStoreStubs(bool BranchOver);
  // Shared cold bodies per element width, emitted on demand at the first flush
  // that needs them ([0] = sp, [1] = dp). Reset per compile alongside
  // ShortCondBranches — a Label carries a pending-fixup chain index into the
  // emitter's per-compile PendingBranches vector.
  PPC64Emitter::Label FPNaNFixBody[2] {};
  bool FPNaNFixBodyUsed[2] {};
  PPC64Emitter::Label FPNMPrepBody[2] {};
  bool FPNMPrepBodyUsed[2] {};
  PPC64Emitter::Label FPFMAFixBody[2] {};
  bool FPFMAFixBodyUsed[2] {};
  PPC64Emitter::Label UnitSpillExitBody {};
  bool UnitSpillExitUsed {};
  void EmitFPColdStubs(bool BranchOver);
  void EmitFPNaNFixBody(bool Is64);
  void EmitFPNMPrepBody(bool Is64);
  void EmitFPFMAFixBody(bool Is64);
  // POWERARM_FPCOLD=0: emit the check but never the branch, so the ARM-exact
  // NaN rows of the goldens must FAIL. That is the positive control proving the
  // cold path is reached at all (COLD-BLOCK-DESIGN.md §9, FP research §12.1).
  static bool FPColdEnabled() {
    static const bool Enabled = []{
      const char* E = getenv("POWERARM_FPCOLD");
      return !(E && E[0] == '0');
    }();
    return Enabled;
  }

  // -------------------------------------------------------------------------
  // 32-bit tail-mask elision (FEX_ZEXTOPT=0 kill switch).
  //
  // Every i32 GPR ALU handler canonicalizes its result with
  // rldicl(Dst,Dst,0,32) so that any observer — SRA writeback via a coalesced
  // StoreRegister, spill slots, signal-frame state reconstruction — sees the
  // guest's zero-extended 32-bit value. The LZMA-loop audit (2026-08-13)
  // measured those masks at 15% of emitted instructions, many provably dead.
  //
  // Elide32MaskSet[def ID] means the def's tail mask may be skipped. The
  // prepass (Compute32MaskElision) sets it only under ALL of:
  //   1. the def has exactly one IR use (OrderedNode::GetUses() == 1),
  //   2. that use is the IMMEDIATELY NEXT op in the same block (so the
  //      unmasked value cannot reach a spill, a block boundary, or an
  //      SRA-coalesced StoreRegister — the value dies at the next op), and
  //   3. the consumer's emitted encoding reads only the low 32 bits of that
  //      operand position, as a static ISA fact (word compares, word shifts,
  //      mullw/mulli-mod-2^32, narrow stores). See the table in
  //      Compute32MaskElision for the per-op verification notes.
  // Rule 2 is what keeps signal observation sound: a synchronous fault in a
  // LATER guest instruction can never observe this def as architectural
  // state, because the def is dead before any later instruction begins.
  // Spill/Fill are IR ops, so an RA-inserted spill between def and use breaks
  // the "immediately next" test and conservatively keeps the mask.
  // -------------------------------------------------------------------------
  fextl::vector<bool> Elide32MaskSet;
  void Compute32MaskElision();

  // The subset of Elide32MaskSet that ComputeHighZeroElision is responsible
  // for. It exists only so FEX_ZEXTTRAP can tell the two passes' claims apart,
  // because they are NOT the same claim:
  //   * producer-side says "the high half is already zero" -- checkable, and a
  //     nonzero high half there is a real defect;
  //   * consumer-side says "nothing observes the high half before this value
  //     dies" -- a nonzero high half there is EXPECTED and correct, and is the
  //     entire point of that pass.
  // A trap that tests "is the high half zero" is therefore meaningful for the
  // first and meaningless for the second. Written only where the producer pass
  // sets a bit the consumer had not already set (both its write sites are
  // guarded by !ConsumerElided).
  fextl::vector<bool> HighZeroElideSet;

  // -------------------------------------------------------------------------
  // Producer-side half of the same elision (same FEX_ZEXTOPT=0 kill switch;
  // deliberately NOT a second knob, so the two mechanisms can only be A/B'd
  // together and FEX_ZEXTOPT's existing CodeCache config hash — CodeCache.cpp,
  // the "Backend env toggles that change emitted block bytes" block — keeps
  // covering both without a new hash entry).
  //
  // Compute32MaskElision proves the mask dead by proving NOBODY LOOKS at the
  // high half. ComputeHighZeroElision proves it dead by proving the high half
  // IS ALREADY ZERO, so the rldicl would write back the bits it read. That is
  // a strictly stronger claim and it is what makes this half compose with
  // everything: the elided op's architectural result is bit-identical, so
  // multi-use values, values that cross a block boundary, values that reach a
  // spill slot, and defs coalesced onto an SRA (guest-architectural) register
  // are all in scope — none of the observability reasoning that constrains the
  // consumer side applies. A synchronous fault in any later guest instruction
  // observing an SRA def sees exactly the value it would have seen with the
  // mask emitted.
  //
  // The two results are OR'd into the same Elide32MaskSet. Compute32MaskElision
  // runs FIRST and is not restructured: its set is this pass's input, never its
  // output, so its soundness argument stays independently reviewable. The one
  // coupling runs the other way and is load-bearing — a def the CONSUMER pass
  // elided is NOT high-zero afterwards (that is the whole point of that pass),
  // so this pass must read Elide32MaskSet before adding to it and must never
  // treat a consumer-elided def as a zero source. See the source table and the
  // per-instruction ISA citations at ComputeHighZeroElision in JIT.cpp.
  //
  // Lattice: one bit per HOST GPR ("bits 63:32 of this register are zero"),
  // not per SSA node. Post-RA the operand wrappers are immediate-encoded
  // PhysicalRegisters and node identity is gone (see GetReg(OrderedNodeWrapper)
  // and the matching note in Compute32MaskElision), so the register file IS the
  // only addressable dataflow space. Host register indices are exact and
  // collision-free here because the SRA and RA pools are disjoint fixed
  // assignments (ArchHelpers/PPC64Emitter.h x64::SRA/RA, x32::SRA/RA) and
  // TMP1-TMP4 / r0 / r1 / STATE belong to neither.
  // -------------------------------------------------------------------------
  void ComputeHighZeroElision();

  // Tail-mask emission for i32 GPR results: rldicl unless provably dead.
  // FEX_ZEXTTRAP=1: never elide the *slot*. Where the mask would have been
  // dropped, emit a check that the high half really is already zero and trap if
  // it is not, instead of emitting nothing. Same instrument as FEX_R0TRAP
  // (BranchOps.cpp) and the same reason for existing: an unsound elision is
  // otherwise silent, and only shows up much later as a guest fault on a
  // pointer whose low 32 bits are correct and whose high 32 are stale.
  //
  // Turns "somewhere in one of two dataflow passes" into a SIGTRAP at the
  // exact emission site, with the guest RIP recoverable from the block's RIP
  // table the same way any other synchronous fault is.
  //
  // Costs two instructions per elided slot and clobbers TMP4, which is dead at
  // every Mask32Tail callsite (the handlers call this after their result is in
  // Dst, and TMP4 is their constant/scratch register). Diagnostic only -- do
  // not ship it on, and do not rely on TMP4 being free here for anything else.
  static bool ZExtTrapEnabled() {
    static const bool Enabled = getenv("FEX_ZEXTTRAP") != nullptr;
    return Enabled;
  }

  void Mask32Tail(PPC64Emitter::GPR Dst, IR::Ref Node) {
    const auto ID = IR->GetID(Node).Value;
    if (ID < Elide32MaskSet.size() && Elide32MaskSet[ID]) {
      // Only the producer-side claim is checkable this way -- see the comment
      // on HighZeroElideSet. Trapping on a consumer-side elision would fire on
      // correct code, constantly, because a dirty high half is exactly what
      // that pass permits.
      if (ZExtTrapEnabled() && ID < HighZeroElideSet.size() && HighZeroElideSet[ID]) {
        srdi(TMP4, Dst, 32);   // TMP4 = Dst[0:31]
        tdi(24, TMP4, 0);      // TO=24 (NE): trap unless the high half is zero
      }
      return;
    }
    rldicl(Dst, Dst, 0, 32);
  }

  // -------------------------------------------------------------------------
  // TSO load->store adjacent-barrier elision (FEX_TSOPAIRELIDE=0 kill switch).
  //
  // DEF_OP(LoadMemTSO) ends with a trailing lwsync (acquire) and
  // DEF_OP(StoreMemTSO) begins with a leading lwsync (release). When the two
  // ops are adjacent up to non-memory register ops, the two barriers are
  // architecturally one: lwsync orders {Load->Load, Load->Store, Store->Store}
  // across itself, which is exactly TSO's requirement set (x86 permits
  // Store->Load reordering, so that direction never needs a barrier). The
  // store's leading lwsync is therefore redundant iff an lwsync has been
  // emitted since the LAST memory-access host instruction of any kind.
  //
  // TSOPairElideSet[store node ID] means DEF_OP(StoreMemTSO) may skip its
  // leading lwsync. The prepass (ComputeTSOPairElision) walks each block in
  // emission order and sets it only when every IR op between the LoadMemTSO
  // and the StoreMemTSO is on an explicit whitelist of ops whose DEF_OP
  // provably emits ZERO memory-access host instructions (see the per-op
  // verification table in ComputeTSOPairElision). A too-small whitelist only
  // costs missed elisions, never soundness. The full soundness argument lives
  // at the elision site in DEF_OP(StoreMemTSO).
  // -------------------------------------------------------------------------
  fextl::vector<bool> TSOPairElideSet;
  void ComputeTSOPairElision();

  bool TSOStoreLeadingBarrierElided(IR::Ref Node) {
    const auto ID = IR->GetID(Node).Value;
    return ID < TSOPairElideSet.size() && TSOPairElideSet[ID];
  }

  static constexpr uint64_t SpinEdgeKey(uint32_t From, uint32_t To) {
    return (static_cast<uint64_t>(From) << 32) | To;
  }

  void AnalyzeSpinLoops();

  // FEX_SPINHINT_ANYLOOP=1: drop the stationary-poll requirement on the SMT
  // priority hint, restoring the pre-fix behaviour where any load-carrying
  // backedge was hinted. Bisect switch only — the default is the gated form.
  bool SpinHintAnyLoop {};

  // -------------------------------------------------------------------------
  // FEX_SPINCOLLAPSE=1 (opt-in): batched budget decrement for counted
  // spin-poll loops — the RED4 redDispatcher shape (guest RIP 0x37fff37530a0
  // measured at 43% of process CPU driving / up to 50% of flythrough samples
  // under FEX_HWTSO; see notes/openworld-perf-review + the spin anatomy notes).
  //
  // Shape (post-pass IR, verified against a live dump of `dec ecx; jnz`):
  // CompareBranchFusion has already rewritten the flag-consuming jnz into a
  // VALUE compare, so no flags are consumed anywhere in the pattern:
  //   poll block:     LoadMemTSO work; SubWithFlags(work,0); CondJump(work,#0,
  //                   NEQ) -> found-exit
  //   backedge block: %new = Sub(%old, #1); Copy(%old); StoreRegister(%new);
  //                   CondJump(%old, #1, NEQ) -> backedge (else budget-exit)
  //
  // Two spellings of that backedge block occur, and BOTH must be admitted —
  // the second is CP2077's own worker loop, which the first-generation matcher
  // walked past for two sessions (live reject trace 2026-08-15):
  //   write-back: an explicit StoreRegister(%new), OR — when the budget is
  //               SRA-resident — an in-place update, Sub dest PR == src PR
  //               (`addi r8,r8,-1`), which emits no store at all.
  //   staging:    Copy(%old) for a 64-bit budget, or Bfe(#32,#0, %old) for a
  //               32-bit one (`mov eax,ecx` zero-extends). A Bfe-staged
  //               compare is admitted only against an i32 decrement.
  // Because the staged value may be zero-extended, the batched compare must
  // follow CompareSize (cmpwi/cmplwi at i32) — a 64-bit signed compare would
  // read a negative budget as huge and spin forever. See BranchOps.
  //
  // Rewrite (emission-time, nodes marked by the matcher in AnalyzeSpinLoops):
  //   Sub:      new = (old >u K) ? old - K : 0        (cmpldi cr7 + isel)
  //   CondJump: backedge taken iff old >u K           (cmpldi cr7 + bc GT)
  // Exit state is exact: the loop still leaves the budget register at 0 on
  // the budget-exhausted exit, and the found-exit still leaves via the poll
  // compare. Each iteration retires K budget instead of 1, cutting spin WALL
  // time ~K× so worker threads PARK sooner (park is cheap under ntsync).
  //
  // Legality: coarsened polling is indistinguishable from scheduling delay
  // under TSO. No flags are consumed (fusion shape, see above). KNOWN
  // semantic coarsening, why this ships opt-in/per-app: on the FOUND exit the
  // budget register holds a K-granular value instead of the exact iteration
  // count (engines reload the budget per episode; code that consumed the
  // leftover count would misbehave). Both emissions derive only from their
  // own operands — no state is carried between op handlers (the AES
  // mask-cache rule).
  // -------------------------------------------------------------------------
  // NOW A CONFIG OPTION, not a bare getenv (2026-08-15). SpinCollapse is
  // reachable from AppConfig, which is the only per-title mechanism this port
  // has — without that the largest measured win on the port could not be
  // persisted for the title it was measured on. FEX_SPINCOLLAPSE still works
  // unchanged; the option name generates that exact environment spelling.
  // 0 = off, 1 = on at kSpinCollapseKDefault, 2..1024 = on at that K.
  // -------------------------------------------------------------------------
  // K corrects the EMULATION INFLATION of a spin iteration, it does not
  // minimize spinning: the engine tuned its budget for native iteration
  // cost, and measurement shows the budget is load-bearing (CP2077
  // flythrough, K=32 under HWTSO: threads parked in ~1-2us and paid a wake
  // round trip per task batch — fps fell BELOW plain HWTSO). Emulated
  // iterations run ~6x native with TSO barriers, ~2-3x under FEX_HWTSO, so
  // K in that range restores the intended spin duration. FEX_SPINCOLLAPSE=1
  // uses the default; FEX_SPINCOLLAPSE=<2..1024> overrides K for tuning.
  // 2026-08-15 in-game sweep (CP2077, driving, HWTSO=1, collapse firing on the
  // real worker loop for the first time) — worker-loop share of process
  // samples, and the player's read of frame pacing:
  //   SMT4: K=8 22.8%   K=32 5.2% "good move"   K=64 1.7% "okay-ish"
  //   SMT2: K=16 7-10% "okay"  K=32 4.7-6.5% BEST  K=64 2.0-2.8% pacing WORSE
  // ★ Spin share falls monotonically with K, so it is the WRONG objective:
  // too-large K exhausts the budget early, workers PARK, and the wake
  // round-trip costs frame pacing in a way no block profile shows. K=32 was
  // preferred at BOTH SMT levels, i.e. the optimum did not track available
  // hardware threads — one constant looks defensible so far.
  // ☞ Every verdict above is subjective (no MangoHud CSV was captured); p99
  // frametime legs are owed before this default is trusted beyond opt-in use.
  // The CR bit DEF_OP(ChainCompare) leaves its predicate in, and the only bit
  // DEF_OP(CondJump)'s FromChainCR arm branches on. CR bit 31 is cr7's SO bit:
  // MapCC returns only BI 0/1/2, so it can never collide with either compare's
  // own condition bit, and nothing on the compare path reads SO. Shared so the
  // producer and the consumer cannot drift apart.
  static constexpr uint32_t kChainPredicateBit = 31;

  static constexpr uint16_t kSpinCollapseKDefault = 32;
  uint16_t kSpinCollapseK = kSpinCollapseKDefault;
  bool SpinCollapseEnabled {};
  fextl::vector<bool> SpinCollapseSubs;
  fextl::vector<bool> SpinCollapseBranches;
  // Backedges matched from the SGT-0 idiom (`test old,old; jg`) rather than
  // NEQ-1 (`dec; jne`). Their batched compare must be SIGNED: a negative
  // value must exit the loop as the original SGT would, where the unsigned
  // `old >u K` reads it as huge and would spin forever (the NEQ shape only
  // ever coarsens — its worst case is exiting early).
  fextl::vector<bool> SpinCollapseBranchSigned;

  // AnalyzeSpinLoops' per-compile scratch, hoisted out of the function so the
  // vectors keep their capacity between compiles. As locals they cost two
  // malloc/free pairs on every single compiled block.
  struct SpinBlockInfo {
    uint32_t ID = UINT32_MAX;
    uint32_t Targets[2] = {UINT32_MAX, UINT32_MAX}; // CodeBlock IDs
    uint32_t OpCount = 0;
    bool Clean = false;
    bool HasPollLoad = false;
    IR::Ref Node = nullptr; // for the SpinCollapse pattern re-walk
  };
  fextl::vector<SpinBlockInfo> SpinBlocks;
  fextl::vector<uint32_t> SpinIdxOfID;

  // Per-op live-in mask for the dynamic FPR pool, keyed by SSA node ID (see
  // the DynVRSpillMask contract and the backward scan in CompileCode). A
  // member for the same reason as SpinBlocks above: as a CompileCode local it
  // was a guaranteed malloc/free of 4 * GetSSACount() bytes per compiled
  // block, on the default path.
  fextl::vector<uint32_t> DynVRLiveInStorage;
  // Set by the shared elision walk (ComputeHighZeroElision): some op in the
  // compile unit has an FPR or FPRFixed destination or is a VF*ML*ScalarInsert.
  // Without one, CompileCode's per-block FPR liveness and splat scan has
  // nothing to find. True whenever the walk does not run.
  bool UnitHasFPRWork {true};

  // -------------------------------------------------------------------------
  // FEX_MEMCPYDCBZ=1 (opt-in): cache-line store tier for the forward REP MOVSB
  // fast path in DEF_OP(MemCpy). A copy loop normally moves THREE lines of
  // traffic per line copied — read source, read-for-ownership the destination,
  // write destination back — because a partial-line store must fetch the line
  // it is about to overwrite. `dcbz` establishes the destination line in the
  // cache as zeroes WITHOUT reading it, so a loop that dcbz's a whole line and
  // then writes all of it pays only source-read + destination-write. That is
  // the one non-temporal-store-shaped lever POWER8 has, and it is why glibc's
  // own POWER memset is built on dcbz.
  //
  // TWO REASONS THIS IS OPT-IN RATHER THAN DEFAULT-ON, both structural:
  //
  //  1. CACHE-INHIBITED STORAGE. dcbz on caching-inhibited or write-through
  //     memory raises an alignment interrupt instead of zeroing. DEF_OP(MemSet)
  //     already accepts that exposure for `rep stosb`, but `rep movsb` reaches
  //     strictly more memory: a guest memcpy into a Vulkan/GL mapping that the
  //     host driver made uncached (see the vkMapMemory notes) would take a
  //     SIGBUS it does not take today. Nothing visible in the JIT can tell the
  //     two kinds of guest pointer apart.
  //
  //  2. FAULT GRANULARITY. Every other tier in that op guarantees that a fault
  //     mid-copy leaves the destination holding a byte-exact PREFIX of the
  //     copy. dcbz writes the destination line before the corresponding source
  //     loads run, so a faulting load leaves up to one line of zeroes past the
  //     prefix. FEX writes guest RCX/RSI/RDI back only at op end, so a handler
  //     that fixes the fault and returns re-runs the whole copy and the zeroes
  //     are overwritten; only a handler that *inspects* the partial
  //     destination can tell, and it could already not trust RCX.
  //     A second-order version of the same thing: when BOTH the source and the
  //     destination are unmapped, the dcbz faults on the destination where the
  //     load used to fault on the source, so si_addr changes. Same signal,
  //     same faulting guest instruction.
  //
  // Hashed into the code-cache config id (CodeCache.cpp) — blocks compiled
  // with the tier are not interchangeable with blocks compiled without it.
  // -------------------------------------------------------------------------
  bool MemCpyDcbzEnabled {};

  // FEX_MEMSETDCBZ=0: kill-switch for the LONG-SHIPPING dcbz block-zero path
  // in DEF_OP(MemSet). Default ON (unchanged behaviour) — this exists so the
  // path can be A/B'd under FEX_HWTSO, where PROT_SAO makes dcbz
  // disproportionately expensive (see the gate comment in MemoryOps.cpp).
  bool MemSetDcbzEnabled {true};

  bool IsSpinCollapseSub(IR::Ref Node) {
    const auto ID = IR->GetID(Node).Value;
    return ID < SpinCollapseSubs.size() && SpinCollapseSubs[ID];
  }
  bool IsSpinCollapseBranch(IR::Ref Node) {
    const auto ID = IR->GetID(Node).Value;
    return ID < SpinCollapseBranches.size() && SpinCollapseBranches[ID];
  }
  bool IsSpinCollapseBranchSigned(IR::Ref Node) {
    const auto ID = IR->GetID(Node).Value;
    return ID < SpinCollapseBranchSigned.size() && SpinCollapseBranchSigned[ID];
  }

  // Emit the priority hint (if any) for the edge CurrentBlockID -> Target.
  // Called immediately before the branch instruction so the hint executes
  // exactly when the edge is taken.
  void EmitSpinEdgeHint(IR::OrderedNodeWrapper Target) {
    if (SpinBackedges.empty() && SpinRestoreEdges.empty()) {
      return;
    }
    const auto To = IR->GetOp<IR::IROp_CodeBlock>(Target)->ID;
    const auto Key = SpinEdgeKey(CurrentBlockID, To);
    for (const auto Edge : SpinBackedges) {
      if (Edge == Key) {
        smt_very_low_priority();
        return;
      }
    }
    for (const auto Edge : SpinRestoreEdges) {
      if (Edge == Key) {
        // Back to medium-low (3), where every guest thread runs: Linux puts
        // it there on each syscall and nothing else in POWERarm raises it.
        // This used to be medium (4), which left the thread one level ABOVE
        // the default after every spin exit, until its next syscall.
        smt_medium_low_priority();
        return;
      }
    }
  }

  // Block linking: one pending jump thunk per linkable constant-jump exit,
  // emitted after the block bodies at the tail of CompileCode. fextl::list,
  // NOT vector: the emitter's pending-branch fixups hold Label* into these
  // elements (DEF_OP(ExitFunction)'s miss leg branches to LinkPath before
  // the thunk exists), so element addresses must survive later insertions.
  struct PendingJumpThunk {
    uint64_t CallerAddress; // absolute address of the in-block patch site
    uint64_t GuestRIP;      // constant destination RIP (post 32-bit masking)
    PPC64Emitter::Label LinkPath {};
    uint64_t LinkedEntryAddress {}; // shadow call: linked leg entry (0 otherwise)
    uint64_t FinalAddress {};       // shadow call: the word the linker writes `bl` into
    bool FinalPlainBranch {};       // the linker writes `b` (not `bl`) into FinalAddress: a BR inline-cache slot
    uint64_t LinkBranchAddress {};  // in-block branch site to LinkPath
  };
  fextl::list<PendingJumpThunk> PendingJumpThunks;

  // L4: scratch for the vl64pair RIP table of the unit in flight, used only
  // when the table does not fit the 2 KiB stack buffer beside it (roughly 120
  // guest instructions). A member rather than a local so that a thread
  // compiling a run of large units resizes once instead of allocating and
  // freeing per unit.
  fextl::vector<uint8_t> RIPEntryHeapScratch;

  // G1(a): the miss-leg spill stubs are no longer per unit. Both live once in
  // the context's spill island (PPC64Dispatcher::EmitSpillIsland) and every
  // miss leg reaches its stub through a per-thread Pointers.SpillIsland{Exit,
  // Link} slot via ld/mtctr/bctr — position-independent, so no per-unit bytes
  // and no code-cache relocation. (They used to be a per-compile-unit pair
  // here, the dominant static bloat in DSP-heavy blocks.)

  // Resolved once at construction: BlockLinking knob AND code caching off.
  // See the resolution site in JIT.cpp for the hard-gate rationale.
  bool BlockLinkingEnabled {};
  // Whether constant-target CALL exits may be linked. = BlockLinkingEnabled &&
  // !LazyLinkArmed: call-dense guests flood the relink/recompile path under
  // FEX_SMCLAZYLINK, so calls fall back to the L1 probe there. Resolved next to
  // BlockLinkingEnabled in the constructor.
  bool CallLinkingEnabled {};

  // Shadow return stack (FEX_SHADOWRETSTACK). Resolved once at construction,
  // mirroring BlockLinkingEnabled. Default OFF; the SMC interlock at the
  // resolution site forces it off in the one lazy-SMC configuration where the
  // RET fast path would reopen a same-thread stale-code window. When false,
  // DEF_OP(ExitFunction) emits the byte-for-byte legacy Call/Return sequences
  // and the block loop skips the entry-label bind, so the default path is
  // provably unchanged.
  bool ShadowRetStackEnabled {};

  // One shadow-return fast-path entry label per IR block, indexed by
  // IROp_CodeBlock::ID (the same ID space JumpTargets uses). Sized once per
  // CompileCode (before any emission) so element addresses are stable for the
  // pending forward-branch fixups a Call push records. Bound at each block's
  // EntryPoint landing -- BEFORE the spill-frame stdu -- so a shadow RET fast
  // path enters exactly where a dispatcher L1 hit would (full entry prologue,
  // incl. the deferred-signal poke and the stdu). Only populated when
  // ShadowRetStackEnabled; empty (and untouched) otherwise.
  fextl::vector<PPC64Emitter::Label> CallReturnEntryLabels;

  // ---------------------------------------------------------------------
  // NZCV exit-site census (POWERARM_NZCVEXITCENSUS, default off). Stage 0 of
  // docs/powerarm/research/power-isa/NZCV-LIVENESS.md: it weights that
  // document's per-translated-site census by execution.
  //
  // OFF-PATH CLAIM, which is the one that matters: this bool is false unless
  // the option is set, CompileCode then never runs the analysis and
  // NZCVCensusSlots stays empty, and DEF_OP(ExitFunction)'s single
  // `if (NZCVExitCensusEnabled)` guard emits nothing. No codegen *decision*
  // consults the census in either state -- it does not seed flags dead, does
  // not change a link, does not touch DFCE. On it only appends instructions.
  // ---------------------------------------------------------------------
  bool NZCVExitCensusEnabled {};
  // Per-thread traversal counters; also parked in
  // CpuStateFrame::PPC64_NZCVExitCounters, which is what the emitted bump
  // loads. Null when the census is off.
  uint64_t* NZCVCensusCounters {};
  // Filled by CompileCode's census pre-pass: ExitFunction node id -> the slots
  // that site's lowering bumps. Cleared per compile unit.
  fextl::unordered_map<uint32_t, FEXCore::CPU::NZCVExitCensus::ExitSiteSlots> NZCVCensusSlots;
  // One-entry executable-range cache for the census's guest word reads, the
  // same shape Decoder::CheckRangeExecutable keeps, so a scan that walks a
  // basic block costs one QueryGuestExecutableRange rather than one per word.
  uint64_t CensusExecBase {};
  uint64_t CensusExecEnd {};
  bool CensusReadWord(uint64_t Address, uint32_t* Out);
  static bool CensusReadWordTrampoline(void* Opaque, uint64_t Address, uint32_t* Out) {
    return static_cast<PPC64JITCore*>(Opaque)->CensusReadWord(Address, Out);
  }
  static void CensusSlotSink(void* Opaque, uint32_t ExitNodeID, const FEXCore::CPU::NZCVExitCensus::ExitSiteSlots& Slots) {
    static_cast<PPC64JITCore*>(Opaque)->NZCVCensusSlots[ExitNodeID] = Slots;
  }
  // Emit the traversal bump for one exit site. Three instructions per slot on
  // TMP1/TMP2, touching neither r0 nor any CR field nor XER -- so it cannot
  // disturb the guest NZCV it is measuring, and cannot invalidate the
  // r0-dirty tracking DEF_OP(ExitFunction) snapshots.
  void EmitNZCVCensusBump(uint32_t ExitNodeID);

  // ---------------------------------------------------------------------
  // NZCV exit-deadness canary (POWERARM_NZCVEXITDEAD=canary). Stage 2's whole
  // safety argument, and not optional -- see NZCV-LIVENESS.md §9.
  //
  // At every exit the guest-code peek marked dead, write a DELIBERATELY WRONG
  // NZCV into the host state the guest flags live in. If the peek's assumption
  // is ever wrong, the successor, signal handler or cache-loaded unit that
  // reads flags there takes the wrong direction EVERY time instead of the right
  // one by luck. A green suite under `on` proves nothing on its own; this
  // project has twice shipped silently wrong flag handling, once a Firefox
  // miscompile that passed every test then in existence.
  //
  // Only set when the mode is exactly `canary`; `on` and `strict` emit nothing.
  bool NZCVExitDeadCanary {};
  void EmitNZCVDeadCanary();

  // Resolved once at construction: code caching on, i.e. something consumes the
  // relocations this backend records for guest-RIP loads. Off means no
  // relocation is recorded at all. Guest-RIP loads are always the ordinary
  // variable-width LoadConstant; the relocation records the width the loader
  // may re-emit into (RelocGuestRIP::Instructions). See JIT.cpp.
  bool RetainRelocations {};

  // Spill slots management.
  //
  // SpillSlots is sampled from IR->SpillSlots() at the top of CompileCode.
  // EmitEntryPoint allocates `SpillFrameSize` bytes below the dispatcher
  // frame via stdu r1, -SpillFrameSize, r1. SpillRegister/FillRegister then
  // address slots at POSITIVE offsets from the new r1, starting ABOVE the
  // ELFv2 96-byte linkage + parameter save block: slot 0 at [r1+96],
  // slot 1 at [r1+128], slot k at [r1 + 96 + k * 32]. Every block-exit
  // emit site calls ResetStack() to undo the frame extension before
  // transferring control out of the JIT.
  //
  // Mirrors Arm64JITCore::CompileCode + ResetStack (gemini-fex JIT.cpp:804
  // and JIT.cpp:1157). The previous fixed `SpillBase = -768` formula went
  // positive after slot 24 and silently walked off the top of r1; observed
  // as a SIGSEGV in add_sub_carry_2.asm.jit_500 where the RA spilled 200+
  // NZCV temps from 256 unrolled SBBs in a single IR block.
  //
  // The +96 prefix is the ELFv2 reservation: any bctrl issued from inside
  // the JIT block (Op_Unhandled, DEF_OP(Thunk), DEF_OP(Print)) allows the
  // callee to write LR/CR/TOC at [r1+8..31] and to use [r1+32..95] as its
  // parameter save area. Starting spill slots at [r1+0] like the old
  // formula did put slot 0 on top of the back chain, and slots 1-3 inside
  // the callee-scratch parameter area.
  uint32_t SpillSlots {};
  uint32_t SpillFrameSize {};

  static constexpr uint32_t kSpillSlotPrefix = 96;

  int32_t SpillOffset(uint32_t slot) const {
    return static_cast<int32_t>(kSpillSlotPrefix + slot * MaxSpillSlotSize);
  }

  // -----------------------------------------------------------------------
  // Register helpers
  // -----------------------------------------------------------------------

  [[nodiscard]]
  GPR GetReg(IR::PhysicalRegister Reg) const {
    const auto RegClass = Reg.AsRegClass();
    LOGMAN_THROW_A_FMT(RegClass == IR::RegClass::GPRFixed || RegClass == IR::RegClass::GPR,
                       "Unexpected RegClass: {}", Reg.Class);
    if (RegClass == IR::RegClass::GPRFixed)
      return StaticRegisters[Reg.Reg];
    return GeneralRegisters[Reg.Reg];
  }

  [[nodiscard]] GPR GetReg(IR::Ref Node)              const { return GetReg(IR::PhysicalRegister(Node)); }
  // OrderedNodeWrapper carries either an immediate-encoded PhysicalRegister
  // (post-RA, IsImmediate=true) or an SSA pointer (pre-RA, points to an
  // OrderedNode whose Reg byte holds the PhysicalRegister). Build the right
  // PhysicalRegister depending on which form it's in — calling GetImmediate()
  // on a non-immediate wrapper produces a garbage Reg/Class byte and OOBs
  // the SRA/RA span.
  [[nodiscard]] GPR GetReg(IR::OrderedNodeWrapper W)  const {
    if (W.IsImmediate()) {
      return GetReg(IR::PhysicalRegister(W));
    }
    return GetReg(IR::PhysicalRegister(IR->GetNode(W)));
  }

  [[nodiscard]]
  VR GetVReg(IR::PhysicalRegister Reg) const {
    const auto RegClass = Reg.AsRegClass();
    LOGMAN_THROW_A_FMT(RegClass == IR::RegClass::FPRFixed || RegClass == IR::RegClass::FPR,
                       "Unexpected RegClass: {}", Reg.Class);
    if (RegClass == IR::RegClass::FPRFixed) {
      // ERROR_AND_DIE, not LOGMAN_THROW_A: assertions are compiled out in Release
      // (ENABLE_ASSERTIONS=OFF is the default and what this tree builds with), and
      // StaticFPRegisters has 16 entries. A low-bank FPRFixed arriving here would
      // therefore be a SILENT out-of-bounds read in every shipped build, handing a
      // VMX-form lowering whatever follows the array -- a wrong-register miscompile
      // with no crash and no diagnostic. The allocator refuses to produce one today
      // (RegisterAllocationPass::DecodeSRANode returns nullptr for FPRFixed >= 16),
      // so this cannot fire; it is the guard that has to survive Release for the
      // VSX register-class work, which relaxes exactly that refusal.
      // See docs/powerarm/research/power-isa/VSX-REGISTER-CLASSES.md.
      if (Reg.Reg >= 16) {
        ERROR_AND_DIE_FMT("GetVReg called on low-bank FPRFixed {}", Reg.Reg);
      }
      return StaticFPRegisters[Reg.Reg];
    }
    return GeneralFPRegisters[Reg.Reg];
  }

  [[nodiscard]] VR GetVReg(IR::Ref Node)              const { return GetVReg(IR::PhysicalRegister(Node)); }
  [[nodiscard]] VR GetVReg(IR::OrderedNodeWrapper W)  const {
    if (W.IsImmediate()) {
      return GetVReg(IR::PhysicalRegister(W));
    }
    return GetVReg(IR::PhysicalRegister(IR->GetNode(W)));
  }

  static constexpr PPC64Emitter::VSXR GetSRAVSXReg(uint32_t Reg) {
    if (Reg < 16) {
      return PPC64Emitter::vsx(32u + Reg);
    }
    return PPC64Emitter::vsx(Reg);
  }

  [[nodiscard]]
  PPC64Emitter::VSXR GetVSXReg(IR::PhysicalRegister Reg) const {
    const auto RegClass = Reg.AsRegClass();
    LOGMAN_THROW_A_FMT(RegClass == IR::RegClass::FPRFixed || RegClass == IR::RegClass::FPR,
                       "Unexpected RegClass: {}", Reg.Class);
    if (RegClass == IR::RegClass::FPRFixed)
      return GetSRAVSXReg(Reg.Reg);
    return PPC64Emitter::toVSX(GeneralFPRegisters[Reg.Reg]);
  }

  [[nodiscard]] PPC64Emitter::VSXR GetVSXReg(IR::Ref Node) const {
    return GetVSXReg(IR::PhysicalRegister(Node));
  }

  [[nodiscard]] PPC64Emitter::VSXR GetVSXReg(IR::OrderedNodeWrapper W) const {
    if (W.IsImmediate()) {
      return GetVSXReg(IR::PhysicalRegister(W));
    }
    return GetVSXReg(IR::PhysicalRegister(IR->GetNode(W)));
  }

  [[nodiscard]]
  static IR::RegClass GetRegClass(IR::Ref Node) {
    return IR::PhysicalRegister(Node).AsRegClass();
  }

  [[nodiscard]]
  static bool IsFPR(IR::RegClass C) {
    return C == IR::RegClass::FPR || C == IR::RegClass::FPRFixed;
  }
  [[nodiscard]] static bool IsFPR(IR::Ref N) { return IsFPR(GetRegClass(N)); }
  [[nodiscard]] static bool IsFPR(IR::OrderedNodeWrapper W) {
    return IsFPR(IR::PhysicalRegister(W).AsRegClass());
  }
  [[nodiscard]]
  static bool IsGPR(IR::RegClass C) {
    return C == IR::RegClass::GPR || C == IR::RegClass::GPRFixed;
  }
  [[nodiscard]] static bool IsGPR(IR::Ref N) { return IsGPR(GetRegClass(N)); }
  [[nodiscard]] static bool IsGPR(IR::OrderedNodeWrapper W) {
    return IsGPR(IR::PhysicalRegister(W).AsRegClass());
  }

  [[nodiscard]]
  bool IsInlineConstant(const IR::OrderedNodeWrapper& Node, uint64_t* Value = nullptr) const;

  [[nodiscard]]
  bool IsInlineEntrypointOffset(const IR::OrderedNodeWrapper& WNode, uint64_t* Value) const;

  // Does this operand hold element 0's bits replicated across every element, so
  // that a consumer needing only element 0 may read any element and skip its
  // own splat? True for a VF*ScalarInsert the ScalarSplatChain IR pass granted
  // SplatResult, and for a LoadRegister it stamped with SplatElementSize -- the
  // latter matters because the frontend's per-instruction register-cache flush
  // routes almost every chain edge through the guest XMM's static register.
  //
  // Answering from the defining op is what makes this safe in both directions:
  // the producer's DEF_OP tests the exact same bit when it decides to leave the
  // result splatted, and anything that stands between def and use -- an
  // RA-inserted fill or copy -- changes the defining op to one that is not a
  // marked ScalarInsert, so the test degrades to "assume architectural" and the
  // splat gets emitted. (A fill is a full-width lvx of a full-width stvx, so
  // the value really is still splatted there; re-splatting it is merely
  // redundant, never wrong.)
  [[nodiscard]]
  bool IsSplatFormValue(const IR::OrderedNodeWrapper& WNode, IR::OpSize ElementSize) const;

  // Get a register that may be zero-register if the node is constant 0
  [[nodiscard]]
  GPR GetZeroableReg(IR::OrderedNodeWrapper Src) const {
    uint64_t Const;
    if (IsInlineConstant(Src, &Const) && Const == 0) {
      return r0;  // r0 reads as 0 in many PPC instructions (addi RA=r0 means imm only)
    }
    return GetReg(Src);
  }

  // -----------------------------------------------------------------------
  // Size helpers
  // -----------------------------------------------------------------------

  [[nodiscard]]
  static bool Is32Bit(const IR::IROp_Header* Op) {
    return Op->Size < IR::OpSize::i64Bit;
  }

  // Mask a value to N-bit width in-place, needed for sub-32-bit ops
  void MaskForSize(GPR dst, GPR src, IR::OpSize sz) {
    switch (sz) {
    case IR::OpSize::i8Bit:
      rlwinm(dst, src, 0, 24, 31);  // AND with 0xFF
      break;
    case IR::OpSize::i16Bit:
      rlwinm(dst, src, 0, 16, 31);  // AND with 0xFFFF
      break;
    case IR::OpSize::i32Bit:
      rlwinm(dst, src, 0, 0, 31);   // clear upper 32 bits
      break;
    default:
      if (dst != src) mr(dst, src);
      break;
    }
  }

  void SignExtendForSize(GPR dst, GPR src, IR::OpSize sz) {
    switch (sz) {
    case IR::OpSize::i8Bit:  extsb(dst, src); break;
    case IR::OpSize::i16Bit: extsh(dst, src); break;
    case IR::OpSize::i32Bit: extsw(dst, src); break;
    default: if (dst != src) mr(dst, src); break;
    }
  }

  // -----------------------------------------------------------------------
  // Condition mapping (from IR CondClass to PPC64 branch condition)
  // We use CR0 for all comparisons.
  // -----------------------------------------------------------------------
  [[nodiscard]]
  static PPC64Emitter::Cond MapCC(IR::CondClass Cond);

  // Emit compare for a CondJump that evaluates Src1 op Src2.
  // After this, CR0 reflects the comparison result for MapCC(Cond).
  void EmitCompare(IR::CondClass Cond, IR::OpSize Sz,
                   IR::OrderedNodeWrapper Src1, IR::OrderedNodeWrapper Src2,
                   uint8_t CRField = 0);

  // True when ProjectXERToCR1() emits the ISA 3.0 single-instruction `mcrxrx`
  // form (POWER9+) rather than the POWER8 mfxer/rotlwi/mtocrf fallback. The
  // two produce DIFFERENT CR1 layouts, so this one predicate must drive both
  // the emitted sequence and every bit index read back out of CR1 — otherwise
  // the sequence and the index can drift apart silently.
  [[nodiscard]] bool ProjectXERUsesMcrxrx() const;

  // PPC CR-bit index holding XER.OV after ProjectXERToCR1(): 4 (CR1.LT) on the
  // mcrxrx layout, 5 (CR1.GT) on the pre-3.0 layout. XER.CA is CR1.EQ (bit 6)
  // in both, so C-consuming conditions need no equivalent accessor.
  [[nodiscard]] uint32_t XEROVBitIndex() const;

  // Project XER's carry/overflow state into CR1 non-destructively (XER itself
  // is unchanged). Used to make C/V flags branch-testable after an x86
  // *WithFlags op. Read the OV bit index from XEROVBitIndex(), never a
  // literal. Clobbers TMP1/TMP2 on the pre-3.0 path; the ISA 3.0 path clobbers
  // no GPRs, but callers may assume the larger clobber set unconditionally.
  void ProjectXERToCR1();

  // Write a 4-bit NZCV literal (bit3=N, bit2=Z, bit1=C, bit0=V) into our
  // flag domain (CR0.LT/EQ + XER.CA/OV). Other CR0 / XER bits preserved.
  // Used by CondAddNZCV / CondSubNZCV "false" paths.
  void SetNZCVConstant(uint8_t NZCV);
  // Bracket the 128/64 Div/UDiv lowerings, which clobber CR0 and XER.CA (ALUOps.cpp).
  void SaveCR0AndCA();
  void RestoreCR0AndCA();

  // After a sub-64-bit AND result has been computed in `Result`, mask/extend
  // it to the IR operand size and set CR0 from the resized value, so that
  // CR0.LT/EQ encode SF/ZF for the operand width (TestNZ/TestZ helper).
  void EmitTestNZSetCR(GPR Result, IR::OpSize Size);

  // Float_ToGPR_ZS / Float_ToGPR_S body: scalar float -> signed GPR with the
  // x86 INT_MIN sentinel on +overflow/NaN; RoundFirst = host rounding mode.
  void EmitFloatToGPRSigned(PPC64Emitter::GPR Dst, PPC64Emitter::VR Vec, IR::OpSize SrcES, IR::OpSize DstES, bool RoundFirst);

  // Build a 16-byte vperm control vector at r1-16 then `lvx` into Dst.
  // hi packs phys[8..15] (byte 7 = phys[8], byte 0 = phys[15]).
  // lo packs phys[0..7]  (byte 7 = phys[0], byte 0 = phys[7]).
  void LoadPermCtrl(VR Dst, uint64_t hi, uint64_t lo);

  // Map an IR CondClass to a PPC bc cond using NZCV semantics — i.e., the
  // condition is decoded against the packed PSTATE NZCV flags rather than a
  // direct compare. May emit ProjectXERToCR1() and CR-bit ops (crand/crxor/...)
  // to synthesize composite conditions; returns the {BO, BI} for the final bc.
  PPC64Emitter::Cond MapNZCVCC(IR::CondClass Cond);

  // Emit a misaligned-LOCK-RMW helper call (split-lock path).
  // Sets up a 64-byte mini-frame, stages Val and Addr into stack slots,
  // spills dynamic regs, marshals (op, addr, value_ptr, result_ptr, size)
  // into r3..r7, calls PPC64_SplitLockEmulate, restores dyn regs, then
  // loads the helper's result into Dst. The mini-frame is sized to keep
  // the original [r1-8] CR0 stash untouched, so callers can leave their
  // existing mfcr/std/ld/mtcrf bracket in place.
  void EmitSplitLockHelperCall(FEXCore::ArchHelpers::PPC64::SplitLockOp Op,
                               PPC64Emitter::GPR Addr, PPC64Emitter::GPR Val,
                               PPC64Emitter::GPR Dst, IR::OpSize Sz);

  // CAS variant: same frame, but Expected is also staged into the result
  // slot so the helper can compare-and-swap. Returns the loaded value in
  // Dst (caller computes ZF by cmp'ing Dst against Expected).
  void EmitSplitLockCASCall(PPC64Emitter::GPR Addr, PPC64Emitter::GPR Expected,
                            PPC64Emitter::GPR Desired, PPC64Emitter::GPR Dst,
                            IR::OpSize Sz);

  // C6: JIT-inline ldarx/stdcx. container loop for the doubleword-contained
  // subset of misaligned Fetch*/Swap ops (2-/4-byte fields with
  // (EA & 7) + size <= 8). Emitted in the misaligned branch before the
  // helper call; branches to *Done when it handled the op, falls through
  // (emitting nothing on the reject path beyond the containment test) when
  // the case is crossing/quadword-contained — or emits nothing at all when
  // the SplitLockInlineContained knob is off or the size is not 2/4 — so
  // the caller's EmitSplitLockHelperCall still covers those. See the
  // definition for the register accounting and the CR0/r0 contracts.
  void EmitInlineContainedRMW(FEXCore::ArchHelpers::PPC64::SplitLockOp Op,
                              PPC64Emitter::GPR Addr, PPC64Emitter::GPR Val,
                              PPC64Emitter::GPR Dst, IR::OpSize Sz,
                              PPC64Emitter::Label* Done);

  // C7: CAS variant of EmitInlineContainedRMW, same gating and fall-through
  // behaviour. On the taken path it leaves Dst = observed old field
  // (zero-extended) and CR0 = the CAS ZF contract (EQ on success, NE on
  // compare-mismatch), matching the aligned LL/SC exit exactly.
  void EmitInlineContainedCAS(PPC64Emitter::GPR Addr, PPC64Emitter::GPR Expected,
                              PPC64Emitter::GPR Desired, PPC64Emitter::GPR Dst,
                              IR::OpSize Sz, PPC64Emitter::Label* Done);

  // -----------------------------------------------------------------------
  // Stack management
  // -----------------------------------------------------------------------
  void ResetStack();

  // -----------------------------------------------------------------------
  // Relocation support
  // -----------------------------------------------------------------------
  fextl::vector<FEXCore::CPU::Relocation> Relocations;

  // S3.7-C0: byte offset of this block's BlockBegin within the whole
  // CodeBuffer. Relocation Header.Offset must be WHOLE-BUFFER relative
  // because ApplyCodeRelocations indexes from the buffer base, while
  // GetOffset() is relative to the per-block SetBuffer window.
  //
  // STAGED EMISSION: emission no longer knows where the block will land (it
  // writes into the per-thread staging buffer below), so this is 0 for the
  // whole emission window and is set to the real placement offset in
  // PublishStagedBlock, which also rebases every relocation this block
  // recorded while staging. ARM64 does the same post-loop `offset +=
  // LatestOffset` walk.
  uint64_t BlockBufferOffset {};

  // -----------------------------------------------------------------------
  // Per-thread staging buffer (Cold G2 prerequisite)
  // -----------------------------------------------------------------------
  // PPC64 used to emit straight into the shared CodeBuffer with
  // CodeBufferWriteMutex held for the whole emission window, so two threads
  // could never translate at the same time. Emission now goes into this
  // private, non-executable buffer with no lock held, and the finished block
  // is copied into the shared buffer under a short lock (PublishStagedBlock).
  // Same model as the arm64 backend's TempCodeBuffer.
  //
  // The last host page of the mapping is PROT_NONE, so an emission overrun
  // faults exactly as it did when the target was the shared buffer's tail
  // guard page — except that it no longer strands CodeBufferWriteMutex.
  uint8_t* StagingBuffer {};
  size_t StagingMapped {};   // whole mapping, guard page included
  size_t StagingCapacity {}; // writable bytes = StagingMapped - one host page

  // Grows the staging buffer to hold at least Bytes and returns its base.
  uint8_t* EnsureStagingBuffer(size_t Bytes);

  // Cold G2: note a compile-time-constant exit destination of this unit, for
  // the translate-ahead helper. Deduplicated (a unit's two exit arms often
  // share a target, and a loop's backedge repeats) and capped, so the cost is
  // a handful of compares on the exit path of a compile and nothing at all at
  // run time.
  void RecordConstExitTarget(uint64_t GuestRIP) {
    if (!GuestRIP || CodeData.NumConstExitTargets >= CompiledCode::kMaxConstExitTargets) {
      return;
    }
    for (uint8_t i = 0; i < CodeData.NumConstExitTargets; ++i) {
      if (CodeData.ConstExitTargets[i] == GuestRIP) {
        return;
      }
    }
    CodeData.ConstExitTargets[CodeData.NumConstExitTargets++] = GuestRIP;
  }

  // Index into Relocations of the first relocation this compile unit recorded
  // while staging; PublishStagedBlock rebases [this, size()) by the placement
  // offset. Relocations recorded *after* publication already carry final
  // offsets.
  size_t RelocationsAtBlockStart {};

  // Load a named thunk's function pointer into Reg via LoadConstant, recording
  // a RELOC_NAMED_THUNK_MOVE relocation for code-cache patching.
  void InsertNamedThunkRelocation(GPR Reg, const IR::SHA256Sum& Sum);

  // S3.7-C2: Load a guest-RIP-derived Constant into Reg and record a
  // RELOC_GUEST_RIP_MOVE. Every site that used to emit a bare
  // `LoadConstant(reg, Entry + Op->Offset)` must use this instead, or cached
  // code loaded in a different ASLR session will jump to a stale address.
  // TakeRelocations() rebases these against the caller-supplied guest base
  // before serialization; the patcher adds the new base back on load.
  void InsertGuestRIPMove(GPR Reg, uint64_t Constant);

  // The guest RIPs DEF_OP(ExitFunction)'s constant destination and
  // DEF_OP(EntrypointOffset) materialise -- the latter being the return address
  // a guest `call` pushes, so one of the hottest constants the JIT emits. The
  // RELOC_GUEST_RIP_MOVE exists solely so the code cache can re-emit a rebased
  // address, so with RetainRelocations false this drops to a plain LoadConstant
  // and records no relocation.
  void InsertRelocatableRIPMove(GPR Reg, uint64_t Constant);

  // Emit the JIT block entry sequence (SRA fill, TF check)
  void EmitEntryPoint(PPC64Emitter::Label& HeaderLabel, bool CheckTF);

  // Load a PPC64 helper's absolute host address into `dst` via the two
  // ld-through-STATE dance:
  //   ld dst, PPC64_HelperTable_off(STATE)   ; dst = HelperTable pointer
  //   ld dst, IDX*8(dst)                     ; dst = helper address
  // Two d-form loads instead of LoadConstant's 1-5 instructions per call
  // site, and PIE-safe (no absolute address baked into JIT). Caller is
  // responsible for the ELFv2 `mr r12, dst; mtctr dst; bctrl` postlude.
  // Placed inline in the header so all JIT source files see the same body
  // without cross-TU linkage games. See P2.1 C1/C2 in build-agent-notes.md.
  void EmitLoadPPC64Helper(PPC64Emitter::GPR dst, FEXCore::CPU::PPC64HelperIndex idx) {
    static_assert(offsetof(FEXCore::Core::CpuStateFrame, PPC64_HelperTable) <= INT16_MAX,
                  "PPC64_HelperTable offset must fit int16_t for d-form ld");
    ld(dst,
       static_cast<int16_t>(offsetof(FEXCore::Core::CpuStateFrame, PPC64_HelperTable)),
       STATE);
    ld(dst, static_cast<int16_t>(idx * PPC64HelperSlotSize), dst);
  }

  // Load 128-bit constant `idx` from the pool into `dst`:
  //   ld  base, PPC64_HelperTable_off(STATE)   ; base = table/pool allocation
  //   li  off,  PoolOffset + idx*16            ; POWER8 only
  //   lvx dst,  base, off                      ; POWER8
  //   lxv dst,  PoolOffset + idx*16(base)      ; ISA 3.0 — the displacement
  //                                            ; rides in the instruction
  // Versus LoadConstant + two stds + addi + lvx per constant, and no store
  // queue traffic either way. `base` and `off` are caller-supplied scratch
  // GPRs; base must not be r0 (every form here reads RA=0 as literal zero).
  // `off` is unused on the ISA 3.0 arm, but callers must keep assuming it is
  // clobbered: which arm is emitted is a run-time property of the host.
  //
  // ISA 3.0's DQ field holds EA bits 4:15, and every pool displacement is a
  // multiple of 16 within a signed 16-bit field (asserted beside
  // PPC64VConstPoolOffset), so it always fits. Alignment is not a difference
  // here: PPC64RuntimeTables is alignas(16) and Constants is 16-byte aligned
  // inside it, so lvx's EA masking was already a no-op and lxv reads the same
  // bytes. Nothing about the pool's layout changes.
  void EmitLoadPPC64VConst(PPC64Emitter::VR dst, FEXCore::CPU::PPC64VConstIndex idx, PPC64Emitter::GPR base,
                           PPC64Emitter::GPR off) {
    static_assert(offsetof(FEXCore::Core::CpuStateFrame, PPC64_HelperTable) <= INT16_MAX,
                  "PPC64_HelperTable offset must fit int16_t for d-form ld");
    const int16_t Disp = static_cast<int16_t>(FEXCore::CPU::PPC64VConstPoolOffset + idx * FEXCore::CPU::PPC64VConstSlotSize);
    ld(base, static_cast<int16_t>(offsetof(FEXCore::Core::CpuStateFrame, PPC64_HelperTable)), STATE);
    if (HostSupportsISA30()) {
      lxv(dst, Disp, base);
      return;
    }
    li(off, Disp);
    lvx(dst, base, off);
  }

  // LEGACY (audit P1): store the address of the JITCodeHeader (bound at
  // HeaderLabel) into CpuStateFrame::State.InlineJITBlockHeader. The signal
  // path no longer reads it -- host PC -> block goes through the per-buffer
  // block index (CPUBackend.h CodeBuffer::FindBlockHeader) -- so this is only
  // emitted under FEX_NOBLOCKHEADER=0, for the FEX_RIPRECONLOG cross-check and
  // for same-binary A/B of the prologue cost.
  // Uses `bcl 20,31,$+4; mflr` (LK=1 form the CPU does not push to the link
  // stack) to load PC then subtracts the emit-time delta to recover BlockBegin.
  // Clobbers TMP1 and TMP2 — safe: only called during entry-point prologue
  // before any IR op writes to SRA/spill state.
  void EmitStoreBlockBeginToInlineHeader(PPC64Emitter::Label& HeaderLabel);

  // Emit a two-instruction poke of the thread's interrupt fault page (load the
  // page pointer out of the frame, byte-store through it). PPC64LE
  // treats the whole JIT code buffer as an async-signal deferral region
  // (SignalDelegator's InJIT_ForDefer): a deferred signal mprotects the page
  // PROT_NONE and relies on this store faulting at the next guaranteed-
  // coherent guest boundary to drain the queue. Emitted at every dispatcher-
  // reachable EntryPoint and before every backward intra-unit branch so a
  // hot guest loop of fully-linked blocks cannot spin forever with the
  // signal queued (and the host mask left at the handler's sa_mask).
  void EmitSuspendInterruptCheck();

  // The same poke on a branch edge whose target is TargetBlock, preceded by a
  // RIP-table entry naming the target's first guest instruction, so that a
  // signal drained here is reported at the target rather than at the branch.
  void EmitEdgeSuspendInterruptCheck(IR::OrderedNodeWrapper TargetBlock);

  // Emit (or elide, or replace with a trap) the P5.0.2 `li r0, 0` at a block
  // exit. UnitR0Dirty must be the emitter's R0Dirty() sampled BEFORE the
  // enclosing exit handler emitted anything, or the handler's own re-zero
  // will feed back into the decision. Policy comment: BranchOps.cpp.
  void EmitExitR0Zero(bool UnitR0Dirty);

  // A64 guest call/return pairing (FEX_SHADOWRETSTACK; BranchOps.cpp).
  // ConstantCallReturnAddress: the compile-time value of an ExitFunction's
  // CallReturnAddress, when it has one. EmitA64PairedCall lowers a BL/BLR exit
  // whose return continuation lives in another compile unit.
  bool ConstantCallReturnAddress(const IR::OrderedNodeWrapper& WNode, uint64_t* Value) const;
  void EmitA64PairedCall(const IR::IROp_ExitFunction* Op, bool ConstRIP, uint64_t NewRIP, uint64_t ReturnAddress, bool UnitR0Dirty);
  // A constant exit to Target that goes to the record linker until it is
  // linked, then is one `b` (the link-first form). Clobbers TMP1.
  void EmitLinkFirstConstExit(uint64_t Target);

  // -----------------------------------------------------------------------
  // Memory operation helpers (defined in MemoryOps.cpp)
  // -----------------------------------------------------------------------

  // Compute effective address: Base + Offset (scaled by OffsetScale)
  GPR ComputeAddress(GPR Base, IR::OrderedNodeWrapper Offset,
                     IR::MemOffsetType OffsetType, uint8_t OffsetScale);

  // SVE predicate mem ops — thin wrappers reusing load/store logic

  // -----------------------------------------------------------------------
  // Op dispatch helpers
  // -----------------------------------------------------------------------
  IR::RegisterAllocationPass* RAPass {};
  FEXCore::Core::DebugData*   DebugData {};

  // -----------------------------------------------------------------------
  // AES lowering helpers (VectorOps.cpp)
  //
  // The POWER8 cipher instructions read the AES state big-endian while a guest
  // XMM is held with guest byte 0 at BE byte element 15, so every AES round is
  // bracketed by a byte reversal. EmitAESLoadMask materializes the {15..0}
  // vperm mask into VTMP1 - statelessly on a cold call (4 instructions, no
  // memory, no cross-host-call register trust; see the vs14-vs31 dw1 hazard
  // note in PPC64Emitter.h), or with a single xxlor from the VTMP3_VSX (vs12)
  // park when AESMaskCached says a preceding AES-family op in this block
  // already built it.
  //
  // AESMaskCached is EMISSION-TIME bookkeeping only. The invariant that makes
  // a hit sound: between the op that parked the mask and the op that reuses
  // it, no other host instruction was emitted at all. CompileCode enforces
  // this by invalidating on every non-AES-family op and at every block bind;
  // the AES handlers' Op_Unhandled bail paths invalidate explicitly since
  // the loop-level check can't see them.
  //
  // ALL OF THE ABOVE IS THE POWER8 (ISA 2.07) ARM. When
  // HostFeatures.SupportsISA30 is set the handlers take an xxbrq arm instead:
  // one instruction per reversal, no mask, no vs12 park. EmitAESLoadMask is
  // the only writer of AESMaskCached and only the POWER8 arm calls it, so on
  // an ISA 3.0 host the flag stays false forever and the (still-running)
  // CompileCode invalidation is a harmless no-op. Nothing needs to change
  // there if a new AES-family op is added to the ISA 3.0 arm only.
  // -----------------------------------------------------------------------
  void EmitAESLoadMask();
  bool AESMaskCached = false;
  void InvalidateAESCache() { AESMaskCached = false; }

  // Emit-time "CR1 currently mirrors XER" flag for the ProjectXERToCR1 cache.
  // Lifecycle owned by CompileCode: reset at block entry, cleared after every
  // op not on the verified no-XER/CR1-write allowlist (see the post-handler
  // switch in CompileCode and the rationale in ProjectXERToCR1).
  bool XERProjectionValid = false;

  // The open half of a native reservation pair: DEF_OP(LoadReserved) binds
  // ReservationLoop and sets the flag, DEF_OP(StoreConditional) branches back
  // to the label and clears it. The label is only ever a *backward* target, so
  // it is bound before its single use and carries no pending fixups -- which is
  // why holding it as a member does not trip the Label copy hazard. Lifecycle
  // owned by CompileCode: cleared at every block entry, so a pair that somehow
  // straddled a block boundary dies in StoreConditional instead of branching
  // into the previous block.
  PPC64Emitter::Label ReservationLoop {};
  bool ReservationOpen = false;

  // Emit-time flag indicating condition codes in CR0 were set by DEF_OP(FCmp).
  // When true, MapNZCVCC evaluates ARM condition codes directly against CR0/CR3,
  // bypassing ProjectXERToCR1 and XER projection entirely (F5).
  bool FlagsFromFCmp = false;

  // Emit-time last-constant cache for DEF_OP(Constant): when the previous
  // materialized constant is still live in its (dynamic, callee-saved) RA
  // register and the new value is within ±32K, emit one addi off it instead
  // of a 2-5 insn LoadConstant. Targets clustered guest addresses (rip-
  // relative coefficient loads in polynomial code: one lis+ori then addi per
  // subsequent constant). Lifecycle owned by CompileCode's post-handler
  // switch: set by OP_CONSTANT with a dynamic-GPR dest, survives ONLY across
  // the verified no-dynamic-GPR-write allowlist (FPR-class LoadMem, the
  // scalar-FP insert family), reset at block entry.
  //
  // OP_ENTRYPOINTOFFSET is a producer AND a consumer too: the return address of
  // every guest `call` is one of these, and consecutive calls in a basic block
  // sit a handful of bytes apart, so the delta form applies constantly.
  //
  // With RetainRelocations and variable-width RIP loads (the code cache), a
  // guest RIP is rebased on load and a plain constant is not, so a delta is
  // taken only between two values of the same kind: GuestRIP marks an entry
  // produced by OP_ENTRYPOINTOFFSET. The difference of two guest RIPs of one
  // block is invariant under the load base, so the addi needs no relocation.
  struct {
    uint64_t Value;
    uint8_t Reg;      // GeneralRegisters[] index
    bool Valid;
    bool GuestRIP;
  } LastConstantCache {};

  // The value DEF_OP(EntrypointOffset) materialises: `(Entry + Op->Offset)`
  // narrowed by the op's size. Shared by the emit site and CompileCode's
  // LastConstantCache lifecycle so the cached value is byte-for-byte what was
  // emitted -- computing that mask twice is exactly how the two would drift.
  // Defined in ALUOps.cpp next to its emit site.
  uint64_t EntrypointOffsetValue(const IR::IROp_Header* IROp) const;

  // FEX_NOCONSTCACHE kill switch (hashed into the code-cache config id),
  // parsed once. Both the LastConstantCache producers (CompileCode's
  // post-handler lifecycle) and the consumers (DEF_OP(Constant),
  // DEF_OP(EntrypointOffset)) read it through here, so one env var turns the
  // mechanism off in both directions and cannot leave a stale entry readable.
  // Defined in ALUOps.cpp.
  static bool ConstCacheDisabled();

  // Load-and-splat fusion for FMA memory operands (both per-block, cleared at
  // block entry). CompileCode's pre-pass fills SplatCandidateLoads with node
  // IDs of single-use f64 FPR LoadMems whose lone consumer is an FMA-family
  // scalar insert (Vector1/Vector2/Addend position — never Upper).
  // DEF_OP(LoadMem) emits those via lxvdsx (value in BOTH doublewords) and
  // records the node in SplatFormLoadNodes; the FMA handlers consult that to
  // skip their own splat. Single-use SSA temps only, so splat form never
  // reaches guest-architectural state (the hazard that convicted the
  // ScalarSplatChain pass does not apply).
  fextl::vector<uint32_t> SplatCandidateLoads;
  fextl::vector<uint32_t> SplatFormLoadNodes;
  static bool IdInVec(const fextl::vector<uint32_t>& V, uint32_t Id) {
    return std::find(V.begin(), V.end(), Id) != V.end();
  }

  // The two halves of that protocol as functions, because DEF_OP_VSX(LoadMem)
  // is where they are used and a view cannot reach a private data member of
  // the core (that is what the private base is for). The generator's signature
  // rule re-exports these -- they take an IR::Ref and hand back a bool or
  // nothing -- without the raw `IR` pointer or either vector joining the view's
  // surface, which is the narrower thing to expose.
  bool IsSplatCandidateLoad(IR::Ref Node) const {
    return IdInVec(SplatCandidateLoads, IR->GetID(Node).Value);
  }
  void MarkSplatFormLoad(IR::Ref Node) {
    SplatFormLoadNodes.push_back(IR->GetID(Node).Value);
  }

  // Shared SHA-256 four-round emitter for VSha256H (returns ABCD half) and
  // VSha256H2 (returns EFGH half). Fully inline: vshasigmaw ST=1 for both
  // big-Sigma functions, vsel-form Ch/Maj, vsldoi lane rotations. Borrows two
  // dynamic VRs (excluded from Dst/sources) for compute space; see the
  // borrow-protocol comment at the definition (VectorOps.cpp).
  void EmitSha256Rounds4(PPC64Emitter::VR Dst, PPC64Emitter::VR ABCD, PPC64Emitter::VR EFGH,
                         PPC64Emitter::VR WK, bool ReturnABCD);

  // Shared SHA-1 four-round emitter for VSha1C/M/P (Choose/Majority/Parity).
  // Same structure and borrow protocol as EmitSha256Rounds4.
  // Round to integral, ties to even, whatever the guest's FPCR.RMode is
  // (A64FPOps.cpp). Emitted by every FCVTN*/FRINTN lowering that cannot use a
  // fixed-mode host instruction: the scalar A64FloatToGPR, the f64 half of
  // A64VecFloatToInt and Vector_FToI's RoundMode::Nearest. Wide=false emits
  // xsrdpic, Wide=true xvrdpic. Reads TMP1 and CR1; never CR0 or XER, which
  // carry the guest NZCV.
  void EmitRoundNearestEven(PPC64Emitter::VSXR Dst, PPC64Emitter::VSXR Src, bool Wide);

  enum class Sha1Fn { Choose, Majority, Parity };
  void EmitSha1Rounds4(PPC64Emitter::VR Dst, PPC64Emitter::VR ABCD, PPC64Emitter::VR E,
                       PPC64Emitter::VR WK, Sha1Fn Fn);

  // -----------------------------------------------------------------------
  // Op handler declarations (filled in by the separate *.cpp files)
  //
  // Every op has exactly one handler named Op_<name> here, whatever its
  // lowering is written against: an op flagged VSXClean in IR.json has a
  // one-line Op_<name> that forwards to the view (DEF_OP_VSX below), so the
  // dispatch table is unchanged and no op can have two handlers.
  // -----------------------------------------------------------------------
#define DEF_OP(x) void Op_##x(IR::IROp_Header const* IROp, IR::Ref Node)

  DEF_OP(Unhandled);
  DEF_OP(NoOp);

#define IROP_DISPATCH_DEFS
#include <FEXCore/IR/IRDefines_Dispatch.inc>

  // -----------------------------------------------------------------------
  // PPC64LE-only vector ops (VectorOps.cpp).
  // IR.json marks these JITDispatch:false so that adding them does not force
  // every other backend to grow a lowering — the OpcodeDispatcher only emits
  // them under ARCHITECTURE_ppc64le. That also keeps them out of the
  // auto-generated dispatch table, so declare and register them by hand
  // (same mechanism the x87 stack ops below use).
  // -----------------------------------------------------------------------
  DEF_OP(VMaddPairwise16);
  DEF_OP(VExtractSignBits);
  DEF_OP(VAnyNonZero);
  DEF_OP(VLaneTestCR);

  // PPC64LE-only fused byte-reversed memory ops (MemoryOps.cpp) — the MOVBE
  // lowering. Same JITDispatch:false / hand-registered mechanism as above.
  DEF_OP(LoadMemRev);
  DEF_OP(GuestTableOffset);
  DEF_OP(GuestTableReuse);
  DEF_OP(StoreMemRev);
  DEF_OP(A64UDiv);
  DEF_OP(A64SDiv);
  DEF_OP(A64URem);
  DEF_OP(A64SRem);
  DEF_OP(Rev32);
  DEF_OP(MemRedirect);

#undef DEF_OP
};

// ===========================================================================
// The VSX-clean lowering view (VSX-REGISTER-CLASSES.md §7.2)
// ===========================================================================
//
// Guest V16-V31 live in the FPR-aliased low bank vs16-vs31. Only VSX-form
// instructions can name that half of the register file; 67 of the 116 vector
// ops the A64 frontend emits are VMX-form by semantics and physically cannot.
// So the register allocator may hand a low-bank register to an op only if that
// op's lowering is VSX-form throughout, and a lowering that breaks the rule
// later is a SILENT wrong-register miscompile -- no crash, workload-dependent.
//
// The rule is therefore not written down for a future contributor to remember.
// It is three interlocking compile-time facts plus one runtime one:
//
//  1. VSX-form emitter methods take VSXR, VMX-form ones take VR, and VR
//     converts to VSXR but never back (CodeEmitter Registers.h). So a VMX
//     mnemonic cannot be handed a low-bank register at all -- there is no
//     overload.
//  2. A VSX-clean lowering is defined with DEF_OP_VSX, which makes it a member
//     of PPC64VSXView. PPC64JITCore is a PRIVATE base of PPC64VSXReexport,
//     which re-exports only the VSX-safe surface (PPC64VSXView.inc), and the
//     handlers live one level further down in PPC64VSXView -- where the
//     private base is no longer accessible. `GetVReg`, `SRAFPR`, every `v*`
//     mnemonic, `lvx`/`stvx`, every FPR-form instruction and every helper that
//     carries a VR through are simply not names in that scope. Two levels are
//     needed, not one: private inheritance restricts access by USERS of the
//     derived class, not by the derived class's own members, so handlers
//     defined directly in PPC64VSXReexport could still call GetVReg.
//  3. Both macros static_assert against IR::VSXClean, so the IR.json flag the
//     allocator reads and the class the handler is written in cannot disagree.
//     An op is flagged clean iff its handler is in the view, and vice versa.
//  4. What none of that can cover is an allocator bug -- a future change to
//     coalescing or eviction that hands a low-bank register to a VMX-form
//     consumer. RegisterAllocationPass's post-RA validator dies on that, at
//     translation of the first block that makes the decision, in Release.
//
// The view adds no data members and is never constructed: PPC64JITCore's
// forwarding handler downcasts `this`, which is address-identical because the
// chain is single, non-virtual inheritance with nothing added. The
// static_assert below pins that.
class PPC64VSXReexport : private PPC64JITCore {
  // Only PPC64JITCore may see the private base, because its DEF_OP_VSX
  // forwarding handlers are what downcast to the view.
  friend class PPC64JITCore;

public:
#include "Interface/Core/JIT/PPC64LE/PPC64VSXView.inc"
};

class PPC64VSXView final : public PPC64VSXReexport {
public:
  // The VSX-clean handlers, declared from the same IR.json flag that the
  // allocator reads, so this list cannot drift from the table.
#define DEF_OP_VSX_DECL(x) void VSXOp_##x(IR::IROp_Header const* IROp, IR::Ref Node)
#define IROP_VSXCLEAN_DISPATCH_DEFS
#include <FEXCore/IR/IRDefines_Dispatch.inc>
#undef DEF_OP_VSX_DECL
};

static_assert(sizeof(PPC64VSXView) == sizeof(PPC64JITCore),
              "PPC64VSXView must add nothing to PPC64JITCore: the DEF_OP_VSX thunk downcasts to it");

#define DEF_OP(x)                                                                                  \
  static_assert(!IR::VSXClean(IR::IROp_##x::OPCODE),                                               \
                #x " is flagged VSXClean in IR.json but its lowering is written against the full " \
                   "JIT core; define it with DEF_OP_VSX or clear the flag");                       \
  void PPC64JITCore::Op_##x(IR::IROp_Header const* IROp, IR::Ref Node)

// A VSX-clean lowering. Defines the dispatch-table handler as a one-line
// forward and then opens the real body as a member of the view, where no
// VMX-form name is in scope.
#define DEF_OP_VSX(x)                                                                           \
  static_assert(IR::VSXClean(IR::IROp_##x::OPCODE),                                             \
                #x " is defined with DEF_OP_VSX but is not flagged VSXClean in IR.json; the "   \
                   "allocator would never give it a low-bank operand");                         \
  void PPC64JITCore::Op_##x(IR::IROp_Header const* IROp, IR::Ref Node) {                         \
    static_cast<PPC64VSXView*>(this)->VSXOp_##x(IROp, Node);                                     \
  }                                                                                              \
  void PPC64VSXView::VSXOp_##x(IR::IROp_Header const* IROp, IR::Ref Node)

[[nodiscard]]
fextl::unique_ptr<CPUBackend> CreatePPC64JITCore(FEXCore::Context::ContextImpl* ctx,
                                                  FEXCore::Core::InternalThreadState* Thread);

} // namespace FEXCore::CPU
