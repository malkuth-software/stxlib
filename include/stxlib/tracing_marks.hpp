#pragma once

// Marks for function tracing. A unit built with -fstx-trace lets a program
// trace its functions on demand; the compiler itself leaves out a small
// function without a loop. Each mark goes on the line before the
// declaration, in the header when other files call the function.
//
//   STXLIB_UNTRACED  never traced: code that runs in a signal handler, after
//                    a fork, under the loader's lock or inside the tracer,
//                    and calls too frequent to be worth an event.
//   STXLIB_KERNEL    a computation that calls only kernels, the compiler's
//                    own helpers and failure exits that never return, and
//                    keeps no pointer it is given after it returns. Never
//                    traced: its caller's time is its time.
//
// What the compiler checks of STXLIB_KERNEL (our clang, patch 0012-stx-trace,
// llvm/CodeGen/StxTrace.h, checkKernel), and what it does not. The build
// fails when an optimized x86-64 or arm64 function marked kernel calls, in
// its final machine code, anything but: a function whose declaration is
// marked kernel; a function declared not to return (any, not only failure
// exits); memcpy, memmove, memset, memcmp, bzero, their _chk forms, sqrt,
// sqrtf, fma or fmaf; or a symbol with no declaration in the program (the
// compiler's own helpers, such as __udivti3). A call through a pointer
// fails it. Not checked:
//   - that it keeps no pointer it is given: a promise only;
//   - anything at -O0 or in an optnone function, where calls that
//     optimization removes are still there;
//   - anything on other targets (32-bit Arm, wasm), and anything under a
//     compiler without the attribute (the annotate form below);
//   - code inlined into it: what was a call to an unmarked function in the
//     source passes once it is inlined;
//   - which helper a declaration-less symbol is: any passes.
//
// A compiler without the attributes keeps the marks as annotations, which
// change nothing.

#if defined(__has_cpp_attribute)
#if __has_cpp_attribute(clang::stx_untraced)
#define STXLIB_UNTRACED [[clang::stx_untraced]]
#define STXLIB_KERNEL [[clang::stx_kernel]]
#elif __has_cpp_attribute(clang::annotate)
#define STXLIB_UNTRACED [[clang::annotate("stx.untraced")]]
#define STXLIB_KERNEL [[clang::annotate("stx.kernel")]]
#endif
#endif
#if !defined(STXLIB_UNTRACED)
#define STXLIB_UNTRACED
#define STXLIB_KERNEL
#endif
