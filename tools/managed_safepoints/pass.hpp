#pragma once

// The ManagedThread profile's safe-point passes (README.md beside this
// file; the runtime ABI they call is src/core/managed_poll.hpp).
//
// BoundariesPass runs at the start of the pipeline: a function declared
// STXLIB_MANAGED_BOUNDARY (an annotate attribute, which clang records in
// llvm.global.annotations) gets the boundary attribute and noinline, so
// inlining cannot dissolve it before SafepointsPass sees it.
//
// SafepointsPass runs last in the module's optimisation pipeline, after
// vectorisation, so the polls it adds change no loop the optimiser shaped.

#include "llvm/IR/PassManager.h"

namespace llvm {
class Module;
class PassBuilder;
} // namespace llvm

namespace stxlib_managed {

class BoundariesPass : public llvm::PassInfoMixin<BoundariesPass> {
public:
    llvm::PreservedAnalyses run(llvm::Module& module, llvm::ModuleAnalysisManager& analyses);
    // Runs at -O0 and on optnone functions too: the profile is not an
    // optimisation.
    static bool isRequired() {
        return true;
    }
};

class SafepointsPass : public llvm::PassInfoMixin<SafepointsPass> {
public:
    llvm::PreservedAnalyses run(llvm::Module& module, llvm::ModuleAnalysisManager& analyses);
    static bool isRequired() {
        return true;
    }
};

// Registers both passes at their extension points, and their names
// (stxlib-managed-boundaries, stxlib-managed-safepoints) for -passes=.
void register_passes(llvm::PassBuilder& builder);

} // namespace stxlib_managed
