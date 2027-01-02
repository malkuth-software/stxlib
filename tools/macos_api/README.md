# tools/macos_api: STXlib's macOS API declarations, the Go method

STXlib builds macOS programs on Linux and Windows the way Go's toolchain
does (CrossCompileOSX provenance/policy.json, amendment 4): a generator of
ours runs on a Mac we own, against the SDK installed there, and observes
facts — constant values, sizes, alignments and offsets, enumerator values,
symbol spellings (x86_64's `$INODE64` and `$UNIX2003` included), Objective-C
classes, selectors and method types, install names. The facts are written as
our own source: our declarations, our order, our comments, under
`src/hosted/macos/api/`. A program links by name: the linker writes each
library's install name from our table, as Go's linker does. No Apple header
text, text stub, module map, library or SDK-built object leaves the Mac.

| File | Role |
| --- | --- |
| `scan.py` | the roots: the system headers our sources include and the identifiers of every macOS-facing file (`roots.txt`) |
| `sources.json` | what scan.py reads, at pinned revisions: STXlib, GUI.Forms and gui_forms_tests, stx, the devkit, the applications that ship a macOS program (Plan Paint, SwiftEdit, PlaySuite, Pocket Library) — GUI.Forms, gui_forms_tests and the applications whole, tests included —, the image codecs Plan Paint builds from source, and LLVM 23.1.7's libc++, libc++abi, libunwind and compiler-rt builtins |
| `PIN.json` | the minimum macOS (14.0), the architectures, the compiler, the frameworks the probes link |
| `generate.py` | the generator: reads the SDK through the probes and writes the tree below |
| `probes.py` | the probes: AST dumps, trial compiles, the values, symbols and Objective-C runtime programs |
| `ast_stream.py`, `model.py`, `emit.py` | the dump reader, the declaration model and selection, the writer and the per-variant merge |
| `fragments.py` | one fragment per SDK header: the include graph from each header's listing, the declarations in each header's order, the repeat and reach guards |
| `link_by_name.py` | the link launcher: the consumer request (one text stub per library, our imports only); `--strict` refuses a link that leaves a symbol in no library |
| `facts_check.sh` | builds `check/` on both sides and compares |
| `test_tools.py` | unit tests of the rules on synthetic data (any host) |

Outputs, `src/hosted/macos/api/`:

- `include/stxmac/sdk/include/<path>`, `include/stxmac/sdk/frameworks/<Name>/<path>`:
  one fragment per SDK header, holding the declarations that header holds,
  in its order, and including the fragments of the headers it includes, at
  the lines it includes them; one text for arm64 and x86_64, Objective-C++,
  C++, C and Objective-C, with `#if` where they differ;
- `include/<header>`: one header per SDK header name our sources include,
  each including the fragment of the SDK file it names, so a unit sees the
  names the SDK's header declares and no others;
- `include/stxmac/system.h`, `include/stxmac/frameworks.h`: umbrellas over
  every public header;
- `include/stxmac/supplement.h`: hand-written compiler glue (nil, YES/NO
  through clang's keywords, the nullability pragmas, CFSTR, Block_copy); no fact;
- `install_names.json`, `frameworks/<Name>.framework/INSTALL_NAME`;
- `check/layout_check.mm`, `check/layout_check.c`, `check/layout_check.m`,
  `check/facts_check.mm`, `facts.json`;
- `GENERATION.json` (SDK version, generator commit, command, triples, minimum
  macOS, input and output hashes), `generated_report.txt` (what was asked for
  and not emitted).

## What is generated, and how

- **Declarations** come from clang's JSON AST of an umbrella of the headers
  our sources include, dumped eight times (arm64 and x86_64, each as
  Objective-C++, C++, C and Objective-C; C and Objective-C read their own
  umbrella of the headers that compile by themselves there). Only what the roots reach is emitted: a root name selects its
  typedef, record, enum, function, variable, class or protocol, and each
  selected declaration brings the types it spells. Objective-C classes keep
  only the methods and properties whose name is a root, and protocols
  declare every method `@optional`; each SDK category of a selected class
  becomes one of ours, in its header. Nullability is not emitted.
- **Where each name stands** follows the SDK: each public header's own
  listing (`-E -dD -dI`, per architecture and language) gives the include
  graph, the line of every include, and every macro definition with a hash
  of its body; the AST gives every declaration's header and line, repeats
  and forward declarations included. A fragment writes what its header
  declares at the header's lines and includes at the header's include lines,
  so declarations before an `#include`, and include cycles, read as the
  SDK's do. A name stands in more than one fragment only where the SDK
  repeats it, and only as a forward declaration, an extern function or
  variable, a typedef that defines no tag, or a macro under an `#ifndef`
  guard (a second listing after our own definition of the macro tells
  guarded from not), and the repeats must agree. Any other repeat, a
  dependency a public header does not declare before its use, or a
  declaration no reached header holds fails the run.
- **Object-like macros** our sources name are classified by trial compiles
  and their values printed by a program run on the Mac: integers, floats and
  strings become our `#define`s of the values; an address (`stdout`,
  `DISPATCH_SOURCE_TYPE_TIMER`) becomes a reference to the symbol dladdr
  names; an lvalue through a call (`errno`) names the called function; a
  member name (`sa_handler`) names the member path with the observed offset.
- **Function-like macros** are ours, each solved from the SDK macro's
  behaviour over every 16-bit input: a field or a predicate on a field
  (`WEXITSTATUS`, `WIFEXITED`, `S_ISDIR`), or a record filler found by
  sentinels (`EV_SET`), an initializer from the bytes it writes
  (`PTHREAD_MUTEX_INITIALIZER`), a field accessor from the word it reads, or
  a call to the library function behind it (`MB_CUR_MAX`), a bit set from the bit
  each index changes (`FD_SET`), or clang's builtin where the macro answers as it
  does (`isnan`, in C; C++ has functions of the name). `generate.py FORMS`
  lists them. A macro our sources name that has no form of ours fails the
  run. `<assert.h>` follows `NDEBUG` at every inclusion.
- **Macros beyond roots.txt**: every other macro the emitted SDK headers
  define is classified the same way. It is written at its sites, under
  their conditions, when it has a form of ours. That form must need no
  declaration the roots do not select, and the SDK must define the macro
  alike at every site. Every other such macro is a report line. `MIN`, `MAX`,
  `nil` and `Nil` have forms of their own: `MIN` and `MAX` by the order they
  keep and how often they evaluate the argument they yield; `nil` and `Nil`
  by the null pointer they are.
- **The expansion form** (`expansion.py`): a macro our sources name that no
  class or form above writes is written as its definition's meaning. That is
  the preprocessor's token list for the definition in force at the end of the
  variant's umbrella, normalized, with every macro we do not write expanded in
  place. A paste with a parameter stays, and the macros it can form are
  written too, in the same form. Every name left must be one we declare, a
  macro we write, or the language's own, or the run fails. An include guard
  our sources test counts as written: the fragment's guard defines it under
  the SDK's name. The scan reads no names from include directives and none
  from another platform's files.
- **Value forms only for proved constants**: an int, enum, float or string
  macro is written as its value only when a C++ `constexpr` initializer of
  it compiles on every architecture. A pointer-typed macro (CFSTR, a call)
  never is. The others take the expression form. A written value form without
  a proof fails the run.
- **The language's words**: the names an expression form needs no
  declaration for are the pinned clang's keywords and builtins per language
  (`language_words.json`, written by `language_words.py --llvm <source>` from
  clang's TokenKinds.def and Builtins.td), the preprocessor's own, and what
  clang declares implicitly. A pointer-typed macro, null or not, always
  takes the expression form.
- **Conditions read as values**: a term that reads a macro whose definition
  differs between orders is written as the SDK writes it. Every definition of
  every macro it reads is written at its SDK line, under its own folded
  condition, as its normalized tokens. A macro one of clang's headers defines
  is held by that header. A macro's form binds at use: what it names must be
  emitted somewhere in the variant. Repeated macro definitions follow F7 by
  the census's own rule code (`census.f7_verdicts`).
- **Never declared**: what clang predefines or declares itself (`__APPLE__`,
  and `id`, `SEL`, `Class` in Objective-C), and libunwind's headers, which the
  runtimes install (`tools/macos_runtimes`).
- **Inline functions** the SDK defines in headers are declared `extern` when
  a library exports them (the link probe shows the bind), else defined by
  our helper table (`generate.py HELPERS`), whose results `facts_check.mm`
  compares with the SDK's.
- **Symbols**: each function's and variable's spelling per architecture from
  the relocations of a table of their addresses; weak imports from the
  object's symbol table (introduced after 14.0); install names and library
  versions from a native link's bind table and load commands. The same link
  also asks for `_<name>` of every root name that libSystem's text stub, or
  a stub of a library it re-exports, lists for the architecture: a name our
  sources declare themselves, which no SDK header holds (compiler-rt's
  `__munmap`, `malloc_zones`, `dyld_shared_cache_iterate_text`), and the
  plain spelling beside a header's decorated one (`realpath` beside
  `realpath$DARWIN_EXTSN`). Only the stubs' symbol names are read, and only
  to choose what the link asks for.

A name the roots ask for and the SDK lacks falls away; one the SDK has and
the generator cannot express is listed in `generated_report.txt`.

## Running it (the M4)

`scan.py` runs on any host that holds the sources, and a bare clone serves as a
source; `generate.py` and the native facts run on a Mac, read `roots.txt`, and
need none of the sources. So the scan's `roots.txt` can come from another host.

The generator runs only on a Mac with the SDK (the newest installed macOS 15, `PIN.json` `sdk`)
and LLVM 23.1.7 (Homebrew `llvm@23`, or `PIN.json` `clang`). From an STXlib
checkout with the other repositories at the `sources.json` paths, each holding its pinned revision
(`STXMAC_SOURCE_<NAME>` overrides one) and LLVM's source unpacked:

    python3 -I tools/macos_api/test_tools.py
    python3 -I tools/macos_api/scan.py
    python3 -I tools/macos_api/generate.py --work /tmp/stxmac-work
    python3 -I tools/macos_api/generate.py --check --work /tmp/stxmac-work
    tools/macos_api/facts_check.sh native arm64 /tmp/facts-native-arm64.txt
    tools/macos_api/facts_check.sh native x86_64 /tmp/facts-native-x86_64.txt

Then, on the Linux side, `tools/macos_runtimes/build_runtimes.sh` and
`facts_check.sh cross <arch> <exe>`; the programs come back to the Mac for
`facts_check.sh run` and `compare`. Commit roots.txt and the whole
`src/hosted/macos/api/` tree together.

## Adding an API

Use it in our sources and regenerate: the scan finds the name. A name the
sources reach only indirectly (a selector the compiler calls for a literal)
goes in `sources.json` `extra_roots`. A function-like macro needs a form in
`FORMS`; an inline function no library exports needs a `HELPERS` entry.
Never write an Apple fact by hand.
