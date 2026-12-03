# CONV: fields, transfers and surfaces

Header: `include/stxlib/conv.hpp`. Namespace: `stxlib::conv`. Tests:
`tests/conv_tests.cpp`, `tests/conv_surface_tests.cpp`.

CONV is STXlib's one canonical image interpolant. A **field** is compiled
once from an image; **transfers** read it through a map (a resize, an
affine map, a mesh or a projective map) into a destination. The same
arithmetic serves one-dimensional **line fields** and the binary64
**surfaces** behind GUI.Forms' 3D plots.

## When to use it

- Resizing, rotating, warping or mesh-deforming an RGBA8 image: `Field`
  and `transfer`.
- Resampling a one-dimensional signal of up to 64 lanes: `LineField`.
- A smooth surface through a lattice of numbers, with exact first
  derivatives (3D plots, height maps): `Surface`.

## Modes

Every transfer runs in one of two modes:

- **preview**: the field at each destination pixel's pulled-back centre.
  Fast.
- **canon**: the field's average over each destination pixel's pulled-back
  footprint. Exact for the piecewise-polynomial canon field on axis maps
  and meshes; perspective maps by subdivision with a stated density bound.

## Maps

| Map | What it is |
|---|---|
| `AxisMap` | separable resampling to a target width and height |
| `AffineMap` | destination pixel centre `(x, y)` reads source `(ou + a11 x + a12 y, ov + a21 x + a22 y)` |
| `MeshMap` | a regular destination grid whose nodes carry source positions; each square is two affinely mapped triangles; folds and positions outside the source are valid |
| `ProjectiveMap` | a 3 by 3 homography whose denominator must be positive on the region |

Affine maps are composited from two one-dimensional passes (along the
field's rows, then along destination columns, or rows past a 45 degree
turn). A map whose passes would be singular, or would reduce by more than
32, takes the two-dimensional path instead.

## Guarantees

- **Determinism.** Binary64 arithmetic, no contraction and no fused
  multiply-add; every SIMD tier gives the scalar tier's bits
  ([code style appendix](../CODE_STYLE_APPENDIX.md), A1). On axis-aligned
  affine maps, preview is the field's value at the centre, bit for bit.
- **Regions.** Every transfer writes only inside its destination region.
  Update only the part a moved mesh node changed, or split a destination
  into regions and run them on separate threads, one `Workspace` per thread.
  `affected_region` gives the destination pixels a source change can reach
  (conservative).
- **Local recompile.** `Field::recompile` recompiles only the rows an edit
  touches; the field afterwards is byte for byte what a whole compile of the
  edited source gives, and it returns the node box outside which nothing
  changed.
- **Memory.** A field keeps a copy of the source and the sparse corrections
  of its rows, nothing else; `storage_bytes()` reports what it owns.
  A `Surface` allocates everything in `make`; `compile` and evaluation do
  not allocate, and evaluation may run on several threads at once.
- **Failure.** Every call returns an `OperationStatus` or `OperationResult`.
  A failed transfer has written no pixel of its region; a failed compile
  leaves the field not ready with its storage kept; a failed surface compile
  leaves the surface as it was.

## Example: resize an image

```cpp
#include <stxlib/conv.hpp>

stxlib::OperationResult<stxlib::conv::Field> made =
    stxlib::conv::Field::make(source.width, source.height, stxlib::conv::FieldOptions{});
if (made.failed()) return;
stxlib::conv::Field field = static_cast<stxlib::OperationResult<stxlib::conv::Field>&&>(made).take_value();
if (field.compile(source).failed()) return;

stxlib::OperationResult<stxlib::conv::Workspace> space = stxlib::conv::Workspace::make();
if (space.failed()) return;
stxlib::conv::Workspace workspace =
    static_cast<stxlib::OperationResult<stxlib::conv::Workspace>&&>(space).take_value();

const stxlib::conv::AxisMap map{.target_width = destination.width, .target_height = destination.height};
const stxlib::conv::Region whole{.x0 = 0, .y0 = 0, .x1 = destination.width, .y1 = destination.height};
const stxlib::OperationStatus done =
    stxlib::conv::transfer(field, map, stxlib::conv::Mode::canon, destination, whole, workspace);
```

`source` is an `Rgba8Image` and `destination` a `MutableRgba8Image`: four
bytes per pixel, straight alpha, rows `row_stride` bytes apart.

## Surfaces

A `Surface` is a tensor CONV interpolant through binary64 nodes, one to four
channels, open or periodic along u. It passes through every node; its value
in a cell depends on the 6 by 6 nodes around it (8 by 8 beside a seam).
Seams cut the difference stencils along a node row or column while values
stay continuous. The cubic closure reproduces a cubic exactly between
seams. The optional bubble adds detail within a bound: `standard` is
one-sided, `continuous` is symmetric and continuous in the data, so a
surface through moving nodes never cracks. Every value and derivative
matches stx_conv's surface bit for bit.

## Limits

- Sides from 2 to `max_side` (32,768) pixels; line fields up to
  `max_line_nodes` (2^28) nodes and `max_line_lanes` (64) lanes.
- `FieldOptions::bubble` is not implemented for image fields; `make`
  refuses it with `unsupported`.
- Image fields use the ordered form (rows first; a source over 150% taller
  than wide is compiled transposed), which keeps a small directional
  difference where admission acts. The fully two-dimensional form is not
  implemented.
- A subnormal intermediate is not produced on the tested fixtures; the
  proof obligation is open in `proofs/REPORT.md`.
