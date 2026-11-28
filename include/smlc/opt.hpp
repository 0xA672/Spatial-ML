//===----------------------------------------------------------------------===//
// opt.hpp - SSA optimization pipeline.
//
// Implemented transformations and the literature they follow:
//   * SCCP                Wegman & Zadeck, TOPLAS 13(2), 1991
//   * Mem2Reg / DF        Cytron et al., TOPLAS 13(4), 1991
//   * Dominators          Lengauer & Tarjan, TOPLAS 1(1), 1979
//   * GVN                 Rosen et al. 1988; Click's value numbering, 1995
//   * DCE                 Kennedy, "A Survey of Data Flow Analysis", 1981
//   * LICM / natural loops  Allen & Cocke 1971; Aho, Sethi, Ullman 1986
//   * Strength reduction  Allen, Cocke & Kennedy, 1981; Cooper et al. 2001
//   * Inlining            Davidson & Holler 1988 / LLVM inliner cost model
//   * Spatial specialization  Morton 1966 (Z-order), Guttman 1984 (R-tree),
//                            Tropf & Herzog 1981 (range decomposition),
//                            Bondhugula et al. PLDI 2008 (tiling/locality)
//   * CFG simplification  Muchnick 1997
//===----------------------------------------------------------------------===//

#pragma once

#include "smlc/ir.hpp"

namespace smlc {

enum class OptLevel : uint8_t { O0, O1, O2, O3, Os };

struct PassResult {
  std::string name;
  uint32_t changes = 0;
  uint32_t instructionsAfter = 0;  // O11: per-pass IR-size delta
};

/// Natural loop information derived from dominators and back edges.
struct LoopInfo {
  struct Loop {
    BasicBlock* header = nullptr;
    BasicBlock* latch = nullptr;
    std::vector<BasicBlock*> blocks;
    BasicBlock* preheader = nullptr;
    bool contains(BasicBlock* b) const {
      return std::find(blocks.begin(), blocks.end(), b) != blocks.end();
    }
  };
  explicit LoopInfo(Function& fn);
  std::vector<Loop> loops;
};

// Individual passes. Each returns the number of IR changes it performed and
// leaves the module in a valid (CFG/use-def normalized) state.
uint32_t passSimplifyCFG(Module& m);
uint32_t passSCCP(Module& m);
uint32_t passInstCombine(Module& m);
uint32_t passGVN(Module& m);
uint32_t passDCE(Module& m);
uint32_t passLICM(Module& m);
uint32_t passStrengthReduction(Module& m);
uint32_t passInliner(Module& m, uint32_t threshold);
uint32_t passSpatialSpecialization(Module& m, bool force = false);

struct OptimizationReport {
  OptLevel level = OptLevel::O0;
  uint32_t instructionsBefore = 0;
  uint32_t instructionsAfter = 0;
  uint32_t blocksBefore = 0;
  uint32_t blocksAfter = 0;
  std::vector<PassResult> passes;
  /// Non-empty when verify-after-every-pass found a broken IR. The driver
  /// treats this as a hard compilation failure (O11).
  std::vector<std::string> verifierErrors;
  std::string summary() const;
};

class PassManager {
 public:
  PassManager(Module& m, OptLevel level, CompileStats* stats = nullptr,
              bool forceSpecialization = false, bool verifyEachPass = false)
      : m_(m), level_(level), stats_(stats),
        forceSpecialization_(forceSpecialization),
        verifyEachPass_(verifyEachPass) {}

  OptimizationReport run();

 private:
  Module& m_;
  OptLevel level_;
  CompileStats* stats_;
  /// Bypass the profitability gate on spatial specialization (used by tests
  /// and by `--force-spatial-specialize`).
  bool forceSpecialization_;
  /// Run the SSA verifier after every pass, not just once at the end (O11).
  bool verifyEachPass_;
};

/// Count instructions and blocks across the module (used for the report and
/// the driver's --stats output).
void irSize(Module& m, uint32_t& instructions, uint32_t& blocks);

}  // namespace smlc
