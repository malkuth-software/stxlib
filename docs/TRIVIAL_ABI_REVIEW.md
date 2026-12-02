# trivial_abi review: by-value owners and destruction order

`Unique`, `Shared` and `Weak` are `[[clang::trivial_abi]]`, written on each class (`include/stxlib/unique.hpp`, `shared.hpp`; STXlib is clang-only), following item 2 of the std:: weak-spots plan of 2026-12-01. On every clang target a by-value parameter of these types is passed in registers when it fits. It is also destroyed at the end of the **called** function instead of at the end of the caller's full-expression. That moves its destructor relative to the other arguments' destructors and to the caller's temporaries.

The owner asked for this order to be reviewed. This document lists every function in STXlib and GUI.Forms that takes `Unique`, `Shared` or `Weak` by value, and says whether its behaviour can depend on when the parameter is destroyed.

Sources reviewed:
- STXlib at `903d3fd` (local `claude/rollup-2`) plus this branch, `claude/std-relocate`;
- GUI.Forms at `3e01832ce` (local `claude/rollup-2`);
- stx at `c84ab39` (`origin/claude/rollup-2`), checked for completeness.

## What changes, and what does not

- **Before:** the caller builds the argument. The callee uses it, and in every site below moves it out. The caller destroys the moved-from shell at the end of its full-expression, in reverse order of construction with the other temporaries.
- **After:** the callee destroys the parameter when it returns, before the caller's other temporaries and before any other argument whose type is not trivial for calls.
- **Behaviour can change only when the parameter still owns something at the end of the callee,** and its destructor's effect (an object destroyed, a count dropped, a block released) is ordered against something else that observes it.
- **Unchanged:**
  - return values: nothing is destroyed at a return;
  - parameters passed by reference (`Unique<T>&&`, `const Shared<T>&`), which is how almost every STXlib and GUI.Forms interface takes an owner;
  - the destroy step itself: the same destroy function runs on the same block.
- **The ABI changes too:** the parameter goes in registers, and a function returning one returns it in registers. This matters to the 1.0.9 SDK's ABI freeze (see "For S6").

## Method

1. **By-value parameters.** A grep for a parameter declaration whose type is `Unique<…>`, `Shared<…>` or `Weak<…>` (with or without `stxlib::` and `const`) with no `&`, at the start of a line or after `(` or `,`, across `src`, `include` and `tests` of each repository. Parameters split over lines are caught by the start-of-line form. Aliases: none exist (`git grep` for `using X = …Unique|Shared|Weak` finds none).
2. **Generic functions** that take a template parameter by value and are instantiated with an owner (for example `Optional<Unique<T>>::of`), found by a grep for `(Value name)`, `(Element name)` and similar in `include/stxlib`.
3. **Types that hold an owner as a member.** Clang treats a class as trivial for calls when its own copy, move and destructor are defaulted and every member is trivial for calls. So a class whose only non-trivial member is a `Unique` is passed in registers too, and gets the same callee-destroys rule. Every class with an owner member was checked for a user-declared destructor or move constructor, or virtual functions (any of these keeps it non-trivial for calls), and the trivial ones were checked for by-value parameters.

## Findings

### STXlib

- **Non-generic functions:** none take an owner by value.
- **Generic functions instantiated with an owner:**

| Function | File | What happens to the parameter | Order-dependent? |
|---|---|---|---|
| `Optional<Value>::of(Value contained)` | `include/stxlib/optional.hpp` | moved into the result, unconditionally | No: the callee destroys an empty shell |
| `Optional<Value>::set(Value replacement)` | `include/stxlib/optional.hpp` | `reset()` destroys the old value, then the parameter is moved in, unconditionally | No: the old value's destruction is ordered inside `set` either way; the shell destroyed afterwards is empty |
| `OperationResult<Value>::success(Value succeeded_value)` | `include/stxlib/result.hpp` | moved into the result, unconditionally | No |

- **Classes with an owner member:**
  - `Typeface`, `Face`, `Hinter` and `Shaper` in `glyph_*.hpp` have user-declared destructors and moves, so nothing changes for them.
  - The remaining matches are structs local to `src/` (glyph and MCP state) or local variables. None is passed by value.

### GUI.Forms

| Function | File:line | What happens to the parameter | Order-dependent? |
|---|---|---|---|
| `FormDocumentCheck::FormDocumentCheck(Unique<detail::FormDocumentCheckState> state)` (private, friend-built) | `include/gui_forms/forms/form_documents/form_documents.hpp:135`, `src/controls/form_documents/form_documents.cpp:137` | `state_(std::move(state))` | No |
| `FormDocumentWindow::FormDocumentWindow(Unique<detail::FormDocumentWindowState> state, FormDocumentCheck check)` (private) | `form_documents.hpp:171`, `form_documents.cpp:193` | both moved into members | No (see below) |
| `FormDocumentAccess::make_check(Unique<FormDocumentCheckState> state)` | `src/controls/form_documents/form_documents_detail.hpp:62` | forwarded by `std::move` to the constructor above | No |
| `FormDocumentAccess::make_window(Unique<FormDocumentWindowState> state, FormDocumentCheck check)` | `form_documents_detail.hpp:66` | both forwarded by `std::move` | No |
| `ProgramTypeface::ProgramTypeface(std::shared_ptr<const void> owner, Shared<glyphs::Typeface> typeface)` | `src/core/resources/fonts/program_typefaces.hpp:87`, `.cpp:126` | both moved into members | No (see below) |

**Mixed argument lists.**
- In `FormDocumentWindow` and `make_window`, the `FormDocumentCheck` argument is not trivial for calls (it has a user-declared destructor and move), so the caller still destroys it. The `Unique` is now destroyed first, by the callee. Both are moved from before either is destroyed, so both destructors do nothing.
- `ProgramTypeface`'s `std::shared_ptr` is not trivial_abi on libc++ by default. The `Shared` is now destroyed before it, in the callee. Both are moved from.

**Classes with an owner member.**
- Every public class holding a `stxlib::Unique` either has a user-declared destructor or is a polymorphic control, so none becomes trivial for calls:
  - with a user-declared destructor: ToastNotification, HostedClient, ButtonTextBox, CheckedComboBox, PopupContainerBox, Ribbon, TaskDialog, FormDocumentCheck, FormDocumentWindow, FormMockup, SurfaceRoot;
  - polymorphic controls with no destructor of their own: ColorPicker and PieChart.
- `ProgramTypeface` declares its destructor.

### stx

No function takes an owner by value.

## Conclusion

No function in STXlib or GUI.Forms takes an owner by value and still owns something when it returns. Every by-value owner parameter is moved from on every path, so the destructor whose timing changes runs on an empty owner and has no effect. Under `trivial_abi`, no behaviour depends on destruction order today.

**Rule for new code:** a function that takes an owner by value moves it out on every path, or a comment at the parameter says why its destruction at the callee's return is wanted. The review is repeated when the owning callable (item 1) adopts by-value passing in S3.

## For S6 (the 1.0.9 SDK)

- **Record in the SDK's toolchain identity** that `stxlib::Unique`, `Shared` and `Weak` are `trivial_abi` on clang (Itanium and Microsoft ABIs). So is any class that holds one with defaulted special members; none is public today.
- **Exported functions that take or return them by value** have a different calling convention from builds before this change:
  - the two private constructors above (exported through `GUI_FORMS_API`);
  - the generic `Optional::of`, `Optional::set` and `OperationResult::success`, instantiated in the consumer's code.
  A consumer must therefore be built against the same headers. That is already the 1.0.9 rule.
- **STXlib is clang-only** (owner, 2026-12-01): CMake refuses any other compiler, and `Unique`, `Shared` and `Weak` carry `[[clang::trivial_abi]]` directly, with no macro.
