# STXlib

STXlib, the Standard Trustworthy eXtended library, is the interfacing library
that stands between GUI.Forms and the outside world: host C and C++
libraries, operating systems, kernels, and the client programs GUI.Forms
serves. It sideloads alongside the host C library (glibc, musl, FreeBSD's
libc, the UCRT) and behaves the same over each. Not a standard library; a
boundary.

[![CI](https://github.com/malkuth-software/stxlib/actions/workflows/ci.yml/badge.svg)](https://github.com/malkuth-software/stxlib/actions/workflows/ci.yml) [![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE) ![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C.svg)

**[Get started](#get-started)** ·
**[Documentation](docs/index.md)** ·
**[Modules](docs/modules.md)** ·
**[Contributing](#contributing)** ·
**[Licence](#licence)**

## Get started

Most programs get STXlib without building it: stx fetches and builds it at
the commit its `stxlib.lock` pins, and GUI.Forms takes it from the stx
install. To build it alone you need CMake 3.24 or later, Ninja and clang (LLVM 22);
STXlib builds with Clang only.
[Building STXlib](docs/building.md) gives CI's configuration and the
Emscripten build.

## Documentation

- [Documentation index](docs/index.md): sideloading, the programme and the
  repository layout.
- [Modules](docs/modules.md): the platform layer and the algorithms, with
  the state of each ported module.
- [Module pages](docs/modules/index.md): what each module is, when to use
  it, its guarantees, an example and its limits.
- [Building STXlib](docs/building.md): native builds and the Emscripten
  family.
- [STX Release Seal v1](docs/index.md#release-signing-specification): the
  release signing specification, its whitepaper and test vectors.
- [Code style appendix](docs/CODE_STYLE_APPENDIX.md): STXlib's rules on top
  of the house style.

Plans and the owner's decisions are on the `stxlib` branch of
[malkuth-software/notes](https://github.com/malkuth-software/notes/tree/stxlib)
(`planning/`, `decisions/`).

## The GUI.Forms family

To build an application, start with the devkit. To read the documentation
or change the toolkit, start with GUI.Forms.

| Repository | What it is |
|---|---|
| [GUI.Forms](https://github.com/malkuth-software/gui_forms) | The toolkit: controls, hosts, the CPU renderer, the C ABI and the SDK. |
| [gui_forms_devkit](https://github.com/malkuth-software/gui_forms_devkit) | Where applications are built: the devkit harness and app template, Pocket Reference, the Gallery and the demonstrators. |
| **STXlib** (this repository) | The boundary library between GUI.Forms and the host: platform services, algorithms and the allocator. |
| [stx](https://github.com/malkuth-software/stx) | Small self-contained C++20 packages: zlib, PNG, the CPU Skia derivative and others. |
| [template_harness](https://github.com/malkuth-software/template_harness) | The shared build harness: the pinned toolchain, caches, checkers and reusable CI. |
| [gui_forms_tests](https://github.com/malkuth-software/gui_forms_tests) | GUI.Forms' tests, built against the test cache its CI publishes. |
| [PyGUIForms](https://github.com/malkuth-software/pyguiforms) | Python over the C ABI. |

## Contributing

C++ follows the
[house style](https://github.com/malkuth-software/notes/blob/main/HOUSE_STYLE.md)
and STXlib's [appendix](docs/CODE_STYLE_APPENDIX.md). [`AGENTS.md`](AGENTS.md)
states the library's boundaries and the checks to run before you push.
`python3 -I tools/check_std_rules.py --list-rules` lists the standard-library
rules, which consumers can also run over their own sources.

## Licence

MIT; see [`LICENSE`](LICENSE). The allocator, stxlib::markdown and other
derived parts carry their own notices: see [Licensing](docs/licensing.md).
