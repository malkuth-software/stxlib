# STXlib documentation

STXlib, the Standard Trustworthy eXtended library, is the interfacing
library between GUI.Forms and the outside world. These pages describe what
it holds, how to build it and the rules it keeps.

- [Modules](modules.md): the platform layer and the algorithms, with the
  state of each ported module.
- [Module pages](modules/index.md): a page for every public module, from
  the XML reader, CONV and the FFT to threads, files and the boundary.
- [Building STXlib](building.md): native builds and the Emscripten family.
- [Licensing](licensing.md): STXlib's licence and the notices of the work
  it derives from.
- [Code style appendix](CODE_STYLE_APPENDIX.md): STXlib's own rules on top
  of the house style.
- [Integrity (STXC)](INTEGRITY.md): where the integrity document lives.
- [stxlib::textlayout](TEXTLAYOUT.md), [stxlib::xml in bounded
  memory](XML.md), [the I/O layer](dev/io_layer.md), [the optimisation
  divergence builds](dev/divergence_builds.md) and the
  [trivial_abi review](TRIVIAL_ABI_REVIEW.md).

## Sideloading

STXlib sideloads alongside the host C library (glibc, musl, FreeBSD's
libc, the UCRT); it does not run on it. Whatever the host does, STXlib's
behaviour inside is the same: it owns what it can, and calls the host C
library only for what it does not provide itself, while other code in the
process may use that library too (notes
`decisions/2026-11-15-boundary-sideloading.md`).

## Programme

stxlib::boundary (vocabulary, error record, gates, trampolines, ownership
tags, interface services), the hosted modules and stxlib::algorithms are in
the tree; [Modules](modules.md) lists them. The programme, the owner's decisions, the
verification programme and the trust chain are on the `stxlib` branch of
`malkuth-software/notes` (`planning/`, `decisions/`).

## Repository layout

The layout of the repository. `trust/` is planned and not yet in the tree.

| Path | What |
|---|---|
| `include/stxlib/` | owned vocabulary types, error records, capability declarations; no `std::` or platform type |
| `src/core/` | the foreign-interface discipline: exception shadowing, call gates, callback trampolines, ownership tags, validation |
| `src/state/` | `stxlib_state`, the one module that owns STXlib's per-thread and per-process state; every module's copy of STXlib reaches it through exported accessors |
| `src/hosted/<family>/` | interface modules, one per host family STXlib sideloads alongside: POSIX (macOS, Linux 4.11 or later with glibc or musl, FreeBSD), Windows (UCRT) and Emscripten (browsers and Node, over the POSIX modules that hold there); `c_library/` and `cxx_runtime/` hold the calls every family shares |
| `runtime/` | the own runtime over FreeBSD's system calls, for the appliance supervisor |
| `appliance/` | the FreeBSD appliance: loader changes, kernel configuration, the kernel shim, the supervisor, image tooling |
| `proofs/` | proof harnesses and the proof report |
| `trust/` | planned: the trust-chain checker |
| `tests/` | conformance, equivalence and death tests |
| `tools/` | repository checks (`check_public_headers.py`; `check_std_rules.py`, the governance check over STXlib's sources, which consumers can run over theirs: `python3 -I tools/check_std_rules.py --list-rules`) |

## Release signing specification

The STX Release Seal v1 specification defines a CMS and X.509 file format, circular Ed25519 and ratcheted LMS signing, and protected-provider requirements. The fixtures cover both suites. [Whitepaper](release-seal/stx-release-seal-v1.pdf) · [TeX source](release-seal/stx-release-seal-v1.tex) · [Interoperability vectors](release-seal/stx-release-seal-v1-vectors.json)
