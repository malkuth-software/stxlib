# Owned vocabulary: views, text, containers, owners and results

Headers: `types.hpp`, `view.hpp`, `text_view.hpp`, `text.hpp`,
`buffer.hpp`, `vector.hpp`, `optional.hpp`, `unique.hpp`, `shared.hpp`,
`handle.hpp`, `identity.hpp`, `result.hpp`, `error.hpp`, `require.hpp`,
`fail_fast.hpp`, `casts.hpp`, `inline_vector.hpp` (all under `include/stxlib/`). Namespace:
`stxlib`.

The types every other module speaks. Public headers include no standard
and no platform header, so these replace `std::vector`, `std::optional`,
`std::unique_ptr`, `std::shared_ptr`, `std::string_view` and
`std::variant` at STXlib's surface. Each has a layout defined in its header,
the same on every host.

## The rules they share

- **Allocation is a result.** Every operation that allocates returns an
  `OperationStatus` or `OperationResult`; a refused allocation is the named
  failure `out_of_memory`, with the object unchanged. Nothing throws. The
  one exception is the ordinary copy constructor and copy assignment, which
  have no result to carry a failure and fail fast on exhaustion; the named
  `copy()` reports it instead.
- **Borrows are stated.** A view owns nothing and is valid while the
  storage it was made from is alive and not reallocated.
- **No `operator->`.** Owners are reached through `operator*`
  (`(*owner).member`) and `get()`.
- **Memory we allocate is released only by us.** Owners never adopt a
  pointer from elsewhere, and never hand a block to a foreign release.

## Integers and views

- `types.hpp`: `u8` to `u64`, `i8` to `i64`, `usize`, `uptr`, `Byte`, with
  their widths checked on every target. Clang and GCC only.
- `View<Element>` reads, `MutableView<Element>` reads and writes: a pointer
  and a count. Read-only is the default, so a signature taking a `View`
  says the callee does not write. Indexing checks its bound and fails as a
  requirement.

## Text

- `TextView` is borrowed text that is well-formed UTF-8. It is made from a
  string literal (checked by the compiler: an ill-formed literal does not
  compile), by `validate_utf8` (which fails with a result for foreign bytes
  that are not UTF-8), or by borrowing from STXlib's own text types. No
  terminating NUL is promised.
- `Utf8String` (`text.hpp`) is owned UTF-8 text.

## Containers

- `Buffer<Element>`: an owned, fixed-length array of trivially copyable
  elements; a new buffer's bytes are all zero; there is no reallocation.
- `Vector<Element>`: an owned, growable, contiguous array. A refused
  allocation leaves the vector unchanged: same elements, order and
  capacity, and an rvalue argument not moved from. Elements that relocate
  trivially ([trivial relocation](callables-and-relocation.md)) move by
  `memcpy`. Views, iterators and references borrowed from it stay valid
  until an operation that may reallocate or end an element's life.
- `InlineVector<Element, Capacity>` (`inline_vector.hpp`): at most
  `Capacity` elements held inline, with the count private. The only store
  is `push`, which returns false and changes nothing when full, so a fixed
  array with a count beside it needs no guard of its own. A value: copies,
  moves and compares as its live elements. Nothing allocates.

## Optional and owners

- `Optional<Value>`: a value or nothing, built only through `none()`,
  `of()` and the default constructor, read only through `present()`,
  `value()` (null when absent, never reading inactive storage) and
  `value_or()`. No implicit conversion. Unlike a result it can be assigned,
  because the records it serves are plain data.
- `Unique<Value>`: the unique owner of one object, made only by `make()`.
  A `Unique<Derived>` converts to a `Unique<Base>`, and the object is still
  destroyed as the type `make()` built, so `Base` needs no virtual
  destructor.
- `Shared<Value>`, `Weak<Value>`, `SharedFromThis<Value>`: shared ownership
  in one block per object. Counts are atomic; `Weak::lock` never revives a
  destroyed object. Thread safety as `std::shared_ptr`.
- `UniqueHandle<Traits>`: the owner of a foreign resource named by a value
  (a descriptor, a Windows `HANDLE`), released through the call its foreign
  contract names. Traits opt in explicitly.
- `Identity<Tag>` and `IdentityIssuer<Tag>`: typed 64-bit identities,
  never reused; 0 is never issued, and the issuer refuses with
  `limit_exceeded` at 2^64 - 1 instead of wrapping.

## Results and failures

- `OperationStatus` and `OperationResult<Value>`: success (with its value)
  or failure (with its error record), never both. Built only through
  `success()` and `failure()`, read only through `succeeded()`, `failed()`,
  `value()`, `error()` and `take_value()`. Not reassignable.
- `ErrorRecord` (`error.hpp`): the one format every failure takes. A closed
  set of kinds (`ErrorKind`), an optional code of ours, the foreign code
  (family and value) kept apart from ours, the operation's name, a bounded
  message for people, and in development builds the exception's type. A
  fixed-size value: no allocation, so it can be copied across threads and
  through a C ABI.
- `STXLIB_REQUIRE` (`require.hpp`): internal preconditions. A failed
  requirement is a defect in the caller, reported on standard error, and
  ends the process. Never compiled out. External input is validated with a
  result, never a requirement.
- `fail_fast` (`fail_fast.hpp`): the end of a failure that cannot be
  carried as a value. It writes the record as one report and ends the
  process abnormally, so the host keeps its crash report. A consumer can
  install its own reporter once.

## Casts

`casts.hpp` holds one helper per kind of pointer conversion the house rule
admits: `byte_view`, `address_value`, `storage_as`, `first_member_of`,
`erase_function` and `restore_function`, `function_identity`. Each carries
its proof as constraints, so a wrong use does not compile, and each
compiles to the conversion it replaces. Outside the host surface and the
allocator, a raw `reinterpret_cast` is refused by `tools/check_casts.py`.

## Example

```cpp
#include <stxlib/unique.hpp>
#include <stxlib/vector.hpp>

stxlib::Vector<stxlib::u32> rows;
if (rows.push(42).failed()) return;      // out_of_memory: rows unchanged

stxlib::OperationResult<stxlib::Unique<Canvas>> made = stxlib::Unique<Canvas>::make(640, 480);
if (made.failed()) return;
stxlib::Unique<Canvas> canvas = static_cast<stxlib::OperationResult<stxlib::Unique<Canvas>>&&>(made).take_value();
(*canvas).clear();
```
