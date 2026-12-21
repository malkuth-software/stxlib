// The two ways the profile's passes (pass.hpp) reach a compiler:
//
// - a plugin clang loads with -fpass-plugin=<this module> (README.md): the
//   profile is on for every unit it compiles. LLVM's symbols come from the
//   compiler that loads it, so it links no LLVM library and must be built
//   against that compiler's own LLVM (23.1.7, the harness's pin);
// - built into the toolchain as LLVM's static extension (llvm/CMakeLists.txt
//   beside this file: add_llvm_pass_plugin with
//   LLVM_STXLIBMANAGEDSAFEPOINTS_LINK_INTO_TOOLS): clang, opt and the LTO
//   backends (lld's included) call getStxlibManagedSafepointsPluginInfo
//   through llvm/Support/Extension.def, and the profile is on in units given
//   -mllvm -managed-safepoints-enable. This is the form for Windows, where
//   clang cannot load pass plugins reliably, and for every toolchain we
//   build ourselves.

#include "pass.hpp"

#include "llvm/Config/llvm-config.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/Compiler.h"

#if __has_include("llvm/Plugins/PassPlugin.h")
#include "llvm/Plugins/PassPlugin.h"
#else
#include "llvm/Passes/PassPlugin.h"
#endif

namespace {

void register_built_in(llvm::PassBuilder& builder) {
    stxlib_managed::register_passes(builder, stxlib_managed::Form::built_in);
}

} // namespace

// The static extension's entry (Extension.def names it get<Name>PluginInfo).
llvm::PassPluginLibraryInfo getStxlibManagedSafepointsPluginInfo() {
    const llvm::PassPluginLibraryInfo result{LLVM_PLUGIN_API_VERSION, "stxlib-managed-safepoints", "1",
                                             &register_built_in};
    return result;
}

#ifndef LLVM_STXLIBMANAGEDSAFEPOINTS_LINK_INTO_TOOLS

namespace {

void register_plugin(llvm::PassBuilder& builder) {
    stxlib_managed::register_passes(builder, stxlib_managed::Form::plugin);
}

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK llvm::PassPluginLibraryInfo llvmGetPassPluginInfo() {
    const llvm::PassPluginLibraryInfo result{LLVM_PLUGIN_API_VERSION, "stxlib-managed-safepoints", "1",
                                             &register_plugin};
    return result;
}

#endif
