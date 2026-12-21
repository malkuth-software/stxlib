// The pass plugin clang loads with -fpass-plugin=<this module> (README.md):
// registers the ManagedThread profile's passes (pass.hpp) at their
// extension points. LLVM resolves the plugin's LLVM symbols from the
// compiler that loads it, so the plugin links no LLVM library and must be
// built against that compiler's own LLVM (23.1.7, the harness's pin).

#include "pass.hpp"

#include "llvm/Config/llvm-config.h"
#include "llvm/Support/Compiler.h"

#if __has_include("llvm/Plugins/PassPlugin.h")
#include "llvm/Plugins/PassPlugin.h"
#else
#include "llvm/Passes/PassPlugin.h"
#endif

extern "C" LLVM_ATTRIBUTE_WEAK llvm::PassPluginLibraryInfo llvmGetPassPluginInfo() {
    const llvm::PassPluginLibraryInfo result{LLVM_PLUGIN_API_VERSION, "stxlib-managed-safepoints", "1",
                                             &stxlib_managed::register_passes};
    return result;
}
