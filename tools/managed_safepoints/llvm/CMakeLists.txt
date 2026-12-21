# The built-in form (plugin.cpp): the pass as LLVM's static extension,
# compiled inside an LLVM build as an external project and linked into its
# tools (clang, opt, lld's LTO backend) through llvm/Support/Extension.def:
#
#   -DLLVM_EXTERNAL_PROJECTS=stxlib_managed_safepoints
#   -DLLVM_EXTERNAL_STXLIB_MANAGED_SAFEPOINTS_SOURCE_DIR=<this directory>
#   -DLLVM_STXLIBMANAGEDSAFEPOINTS_LINK_INTO_TOOLS=ON
#
# toolchain-cache's llvm/<release>/recipe does this for the packages the
# harness pins (Windows included, where clang loads no pass plugins). Without
# LINK_INTO_TOOLS add_llvm_pass_plugin builds the same sources as a loadable
# module. The sources are the plugin's (one directory up); STXlib holds the
# master copy.
set(stxlib_managed_sources "${CMAKE_CURRENT_SOURCE_DIR}/..")
add_llvm_pass_plugin(StxlibManagedSafepoints
    "${stxlib_managed_sources}/pass.cpp"
    "${stxlib_managed_sources}/plugin.cpp"
    PARTIAL_SOURCES_INTENDED)
