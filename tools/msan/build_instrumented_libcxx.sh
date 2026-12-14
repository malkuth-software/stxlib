#!/bin/sh
# Builds libc++, libc++abi and libunwind instrumented with MemorySanitizer
# (origins tracked), for cmake/msan-linux.cmake. Linux only.
#
#   tools/msan/build_instrumented_libcxx.sh <llvm-project source> <prefix>
#
# <llvm-project source> is a checkout of the LLVM release the compiler on
# PATH comes from (23.1.7, the pinned toolchain): its runtimes/ directory is
# built with that clang. Nothing is downloaded. <prefix> receives include/
# and lib/; pass it to CMake as STXLIB_MSAN_RUNTIME.
set -eu

if [ "$#" -ne 2 ]; then
    echo "usage: $0 <llvm-project source> <prefix>" >&2
    exit 2
fi
source_tree=$1
prefix=$2
if [ ! -f "$source_tree/runtimes/CMakeLists.txt" ]; then
    echo "$0: $source_tree has no runtimes/CMakeLists.txt" >&2
    exit 2
fi
compiler_version=$(clang --version | sed -n 's/.*clang version \([0-9][0-9.]*\).*/\1/p' | head -n 1)
source_version=$(sed -n 's/^ *set(LLVM_VERSION_MAJOR \([0-9]*\)).*/\1/p' "$source_tree/cmake/Modules/LLVMVersion.cmake" | head -n 1)
case "$compiler_version" in
    "$source_version".*) ;;
    *)
        echo "$0: clang $compiler_version does not match the source's LLVM $source_version" >&2
        exit 2
        ;;
esac
build=$prefix/build
cmake -S "$source_tree/runtimes" -B "$build" -G Ninja \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
    -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DLLVM_ENABLE_RUNTIMES="libcxx;libcxxabi;libunwind" \
    -DLLVM_USE_SANITIZER=MemoryWithOrigins \
    -DLIBCXX_INCLUDE_BENCHMARKS=OFF -DLIBCXX_INCLUDE_TESTS=OFF \
    -DLIBCXXABI_INCLUDE_TESTS=OFF -DLIBUNWIND_INCLUDE_TESTS=OFF \
    -DLIBCXXABI_USE_LLVM_UNWINDER=ON
cmake --build "$build"
cmake --install "$build"
echo "STXLIB_MSAN_RUNTIME=$prefix"
