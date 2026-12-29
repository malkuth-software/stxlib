# Memory: the allocator, fixed regions, growable blocks and sealed pages

Headers: `include/stxlib/memory.hpp` (namespace `stxlib::memory`),
`include/stxlib/fixed_region.hpp`, `include/stxlib/growable_block.hpp`,
`include/stxlib/pages.hpp`. Tests: `tests/memory_tests.cpp`,
`tests/allocator_*_tests.cpp`, `tests/growable_block_tests.cpp`.

## The allocator

`memory::allocate(size, alignment)` and `memory::release(block)` are
STXlib's allocator, called by name by code that wants its storage from
STXlib: the owned vocabulary, arenas, pools. Nothing is redirected to it:
`operator new`, `delete`, `malloc` and `free` stay the toolchain's, in the
program and in every module it loads.

- **Ownership boundary.** Only our code allocates from this allocator and
  only our code releases to it. A block from here is never handed to
  `free`, `operator delete` or a foreign release, and a block from anywhere
  else is never passed to `release`.
- **One allocator for every module.** It lives in `stxlib_state`, so a block
  allocated by STXlib's code in one module (a shared library, a DLL, the
  executable) may be released by STXlib's code in another. On Windows that
  keeps every block in one heap.
- **Backend.** `stx_minmallocpp`, STXlib's own allocator (derived from
  mimalloc v3), by default, Emscripten included; the host C library in
  sanitizer builds or when chosen (`STXLIB_ALLOCATOR`). `backend()` says
  which is linked.
- **Ownership tags.** With tags checked (`STXLIB_ALLOCATION_TAGS`: on by
  default in Debug and sanitizer builds and with the host backend),
  `release` ends the process with a report when given a block that is not
  from `allocate` or was already released, and refuses a foreign address
  without reading the memory around it. `stx_minmallocpp` refuses anything
  that is not one of its live blocks in every build. `tags_checked()` says
  whether this build checks.
- **Never unwinds.** The allocation path never throws, never `longjmp`s and
  never calls code that can. Exhaustion is a null return (a named
  `out_of_memory` in the types above it); no new-handler is called.
- **Contents.** A new block's contents are indeterminate; `Buffer` is the
  owner that zeroes them.
- **Process end on Windows.** Once `ExitProcess` has stopped the other
  threads, the allocator takes none of its locks; allocations it cannot
  serve without them return null, and termination releases nothing.

## Standard containers inside: StdAllocator

`stxlib::StdAllocator<T>` (`std_allocator.hpp`) is the allocator type of a
standard container whose storage stays inside STXlib, an stx library or
GUI.Forms. Because the allocator is part of the container's type, its blocks
come from STXlib's allocator in any link, whatever the program's operator new
is; nothing global is replaced. Standard types at a public surface keep
`std::allocator`, so the program allocates and frees them itself.

- **Exhaustion fails fast** with an `out_of_memory` record: a standard
  container cannot carry the failure back as a value. Use `Vector`, `Buffer`
  or `Utf8String` where the caller should see it as a result.
- **Stateless.** Every instance compares equal, so storage moves between
  containers; rebinding (node containers) keeps the same allocator.
- GUI.Forms' `LibraryAllocator` is its own route over the library seam,
  with counts, a test observer and a teardown reserve, and throws
  `std::bad_alloc` at GUI.Forms' declared edge.

## Fixed regions

A build with `STXLIB_MINMALLOCPP_FIXED_REGION` serves every STXlib
allocation (and so every GUI.Forms allocation) from one block whose size is
fixed at build time, and refuses once the block is full. Where the block
lives is the build's choice: static storage, `main`'s frame, or one host
reservation at start-up. `fixed_region_span_bytes()` and
`give_fixed_region(memory, bytes)` exist only in such a build. The XML
module's bounded forms ([XML](xml.md)) are made for it.

## Growable blocks

A `GrowableBlock` (`growable_block.hpp`) is one allocation that grows and
shrinks in place by a chunk the caller sets: rows of a canvas, a band of a
window raster's rows. `GrowableBlock::reserve(most, chunk, first)` reserves
address space for `most` bytes and commits `first`. After that, `grow_to`
commits whole chunks and `shrink_to` gives whole chunks back. The bytes keep
their address, so no second copy is ever made beside the block, and the block
takes nothing from the heap's regions.

- **Zeroing:** a chunk committed for the first time, or committed again after
  `shrink_to`, reads zero.
- **Refusals:** a refused `grow_to` (`out_of_memory`, or `limit_exceeded`
  past the reservation) leaves the block as it was.
- **Accounting:** the reservations and commits are the allocator's own,
  through its host layer. They count against a fixed region's one budget, and
  `growable_usage()` gives the process's total.
- **Linear memory** (Emscripten, or a fixed block in static storage): a
  reservation there is memory, so a block is reserved for what it needs now.
  It extends its reservation in place where it can. A block made with
  `Moves::when_full` moves once to a reservation twice as large where it
  cannot, and `moved()` reports how many times that has happened. Elsewhere,
  reserve a block for its largest size once.

A fixed region can give growable blocks an area of their own, after the
heap's span (`STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES`), so the heap cannot
fragment it. Its commits still count against `STXLIB_MINMALLOCPP_FIXED_BYTES`.

## Sealed pages

A `PageBlock` (`pages.hpp`, `Capability::page_protection`) is whole pages
from the host, outside the allocator: mapped (`mmap` on POSIX hosts,
`VirtualAlloc` on Windows), zeroed by the host, and unmapped only by its own
destructor. Sealing makes every page read-only, so a stray write to data
that must not change after it is built faults. A `PageBlock` has one owner;
sealing is not synchronization, so publish a sealed block to other threads
as any other data. `page_size()` gives the host's page size.

## Limits

- Foreign code never sees this allocator; a library that frees what it is
  given must be given memory from its own allocator.
- In a fixed-region build, a full region is a refusal everywhere at once.
