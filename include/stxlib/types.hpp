#pragma once

// STXlib's integer and byte vocabulary.
//
// Public headers under include/stxlib/ include no standard and no platform
// header (AGENTS.md, "Hard boundaries"; tools/check_public_headers.py checks
// it). These names are therefore spelled with built-in types and the
// compiler's predefined type macros, and their widths are checked here on
// every target. Clang and GCC define __SIZE_TYPE__, __UINTPTR_TYPE__ and
// __CHAR_BIT__; no other compiler is supported.

// The borrow annotation (roadmap item 12; tools/check_lifetimebound.py): on a
// parameter whose storage a function's result may borrow, so that clang's
// -Wdangling reports a result kept past the statement whose temporary
// argument it borrows. Nothing on a compiler without the attribute.
#if defined(__has_cpp_attribute)
#if __has_cpp_attribute(clang::lifetimebound)
#define STXLIB_LIFETIMEBOUND [[clang::lifetimebound]]
#endif
#endif
#ifndef STXLIB_LIFETIMEBOUND
#define STXLIB_LIFETIMEBOUND
#endif

// STXLIB_VIEW marks a type that borrows and owns nothing (View, MutableView,
// TextView): clang's [[gsl::Pointer]]. Its lifetime analysis then looks
// through a temporary view to what the view borrows, so a view passed by
// value to an STXLIB_LIFETIMEBOUND parameter dangles only when what it was
// made from does (`trim(slice(text, 1, 2))` is sound; a view of a
// temporary owner is not). Nothing on a compiler without the attribute.
#if defined(__has_cpp_attribute)
#if __has_cpp_attribute(gsl::Pointer)
#define STXLIB_VIEW [[gsl::Pointer]]
#endif
#endif
#ifndef STXLIB_VIEW
#define STXLIB_VIEW
#endif

namespace stxlib {

static_assert(__CHAR_BIT__ == 8, "STXlib assumes 8-bit bytes");

// One byte of storage or of a foreign byte stream, with no meaning attached.
using Byte = unsigned char;

using u8 = unsigned char;
using u16 = unsigned short;
using u32 = unsigned int;
using u64 = unsigned long long;
using i8 = signed char;
using i16 = short;
using i32 = int;
using i64 = long long;

// The type of sizeof on this target: object sizes and element counts.
using usize = __SIZE_TYPE__;
// An unsigned integer that holds an address: only at allocation, borrowing
// and foreign-call boundaries (house style, section 1).
using uptr = __UINTPTR_TYPE__;

static_assert(sizeof(u16) == 2 && sizeof(i16) == 2, "16-bit integers");
static_assert(sizeof(u32) == 4 && sizeof(i32) == 4, "32-bit integers");
static_assert(sizeof(u64) == 8 && sizeof(i64) == 8, "64-bit integers");
static_assert(sizeof(usize) == sizeof(void*), "usize holds an object size of this address width");
static_assert(sizeof(uptr) == sizeof(void*), "uptr holds an address");
// Phase I targets are 64-bit (macOS arm64, Linux x86-64 and arm64, Windows
// x86-64, the Raspberry Pi 4 in arm64 mode), plus one 32-bit target:
// WebAssembly's wasm32, the Emscripten family's (owner decision 2026-11-15,
// notes decisions/2026-11-15-web-and-surface.md). The width audit for it is
// in proofs/REPORT.md ("Pointer width"). Code whose limits follow the width
// derives them from sizeof (TrampolineHandle's generation bits, for one);
// a u64 that carries an address or a size only widens it, and a u64 is
// narrowed to usize only after a check against a usize bound or where it
// counts objects already in memory. Other
// 32-bit targets are not audited and stay refused (u64's alignment in
// structures and 64-bit atomics differ between them; wasm32's match the
// 64-bit targets', tests/emscripten_tests.cpp). The bounded proofs' 32-bit
// runs define __wasm32__ for the pure cores (proofs/esbmc/).
#if defined(__wasm32__)
static_assert(sizeof(void*) == 4, "wasm32 has 32-bit pointers");
#else
static_assert(sizeof(void*) == 8, "STXlib's native targets are 64-bit; wasm32 is the one 32-bit target");
#endif

inline constexpr usize usize_max = static_cast<usize>(~static_cast<usize>(0));
inline constexpr u64 u64_max = ~static_cast<u64>(0);
inline constexpr u32 u32_max = ~static_cast<u32>(0);
inline constexpr u16 u16_max = static_cast<u16>(~static_cast<u16>(0));
inline constexpr i64 i64_max = 0x7fffffffffffffffLL;
inline constexpr i64 i64_min = -i64_max - 1;

} // namespace stxlib
