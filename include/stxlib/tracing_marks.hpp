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
