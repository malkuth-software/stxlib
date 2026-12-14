# Drape: a plate over obstacles

Header: `include/stxlib/drape.hpp`. Namespace: `stxlib::drape`. Tests:
`tests/drape_tests.cpp`; bits: `tests/bit_identity.cpp`, item `drape.relax`.

Drape relaxes a height field on a regular lattice toward the minimum of a
thin plate's energy (bending, tension, and a spring to a load) subject to
`height >= obstacle` at every node. It is the solver behind draped
material: paper, cloth or a membrane pressed over keys, wells, folds and
creases.

## When to use it

- A material that drapes over solids and never folds over itself. The sheet
  is a graph over the lattice, one height per node, so self-contact cannot
  occur and contact is a projection; no collision search exists.
- Not for cloth that folds, hangs or wraps: that needs a full cloth
  simulation with self-collision, a harder problem.

## The solver

| | |
|---|---|
| Iteration | projected gradient with Nesterov's constant momentum for a strongly convex quadratic |
| Step | `1 / L`, `L = spring + tension / 2 + bending / 4` (the Hessian's upper bound) |
| Momentum | `(sqrt(L) - sqrt(spring)) / (sqrt(L) + sqrt(spring))` |
| Rate | `E(z_n) - E* <= (1 - sqrt(spring / L))^n (E(z_0) - E* + spring / 2 ‖z_0 - z*‖²)` in exact arithmetic, from a lookahead equal to the height |
| Cost | two five-point stencils per node of the box per sweep |

About `sqrt(L / spring)` sweeps per factor e of error, against `L / spring`
for Jacobi relaxation. Multigrid is faster asymptotically on large lattices
without contact; with obstacles it is a different, harder algorithm.

## Local solves

`relax` takes a box of nodes. The ring around it is held, so a moved
obstacle re-solves only the box it touched; a press can be captured once
(solve with the pressing body removed, keep the travel) and replayed by
interpolation without solving per frame. The caller keeps the lookahead
with the height between calls: it is the iteration's state.

## Guarantees

- **Determinism.** Binary32, operations in a fixed order, no contraction and
  no fused multiply-add; every SIMD tier gives the scalar tier's bits
  ([code style appendix](../CODE_STYLE_APPENDIX.md), A1). The bound between
  tiers is zero.
- **Region.** A call writes the height and lookahead inside its box and
  nothing else, except flushing subnormal values it read.
- **Subnormals.** None accepted, none produced (A1, rule 4). Non-finite
  inputs are refused.
- **Failure.** `invalid_argument` or `out_of_memory`, with the sheet
  unchanged. No exception leaves the call.
- **Threads.** Reentrant; one `Workspace` per thread, and concurrent boxes
  must not overlap each other's reads (each box grown by two nodes).

## Limits

- The convergence floor in binary32 is the rounding of the heights; it is
  not certified.
- No multigrid, no anisotropic or per-node stiffness, no self-contact.
