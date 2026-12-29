#pragma once

// stxlib::conv: the canonical CONV field and its transfers (owner, 2026-11-22: one canonical
// CONV for every program, a tight standard function in STXlib). Design and evidence:
// work/conv/API_DESIGN.md, FFT_MATH.md (the separation, the exact kernel, the canon),
// SIMD_DESIGN.md (lanes and tiers).
//
// A Field is compiled once from an RGBA8 image (straight alpha). It keeps a copy of the
// source and the sparse admission corrections of its rows, nothing else: the separated form
// of the paper's ordered CONV surface (rows first, then columns; paper closure; no bubble).
// Transfers read a field through a map, in one of two modes:
//
//   preview  the field at each destination pixel's pulled-back centre (fast);
//   canon    the field's average over each destination pixel's pulled-back footprint
//            (exact for the piecewise-polynomial canon field on axis maps and meshes;
//            perspective by subdivision with a stated density bound).
//
// Affine maps (rotation) are composited from two 1D passes (owner, 2026-11-22): a pass along
// the field's rows, then one along destination columns (rows when the map turns by more than
// 45 degrees), each the 1D field. Preview reads each pass at the pixel's centre, canon averages
// each pass over the pixel's extent along it (the pixel sheared along the line, exact for the
// quintic cells). On axis-aligned affine maps preview is the field's value at the centre, bit
// for bit; on rotations it equals the 2D field's bytes on most pixels and differs by one code on
// most of the rest. Outside the source each pass clamps along its own axis. A map whose passes
// would be singular or reduce by more than 32 takes the 2D field's path instead.
//
// The field is the 1D form along the longer axis first (owner, 2026-11-23: three forms, of which
// preview and canon are the default and Plan Paint's): rows are admitted first, and a source over
// 150% taller than wide is compiled transposed, so a tall source gives the transpose of its
// transpose's results, bit for bit. The ordered form keeps a small directional difference where
// admission acts (a few codes, under 1% of pixels on photographs). The third form, CONV high
// quality (the truly 2D, order-free joint admission, C2), is documented and not implemented:
// work/conv HIGH_QUALITY.md.
//
// Every transfer writes only inside its destination region, so a caller updates the part of
// a destination that a moved mesh node changed, and splits a destination into regions to run
// them on separate threads (one workspace per thread).
//
// Floating point (docs/CODE_STYLE_APPENDIX.md, A1): binary64, no contraction, no fused
// multiply-add; every SIMD tier (stxlib/simd.hpp) gives the scalar tier's bits. Inputs are
// bytes, so no subnormal is read; a subnormal intermediate is not produced on the tested
// fixtures, and the proof obligation is recorded in proofs/REPORT.md (open).

#include "stxlib/result.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace stxlib::conv {

inline constexpr usize channels = 4;
// The largest side a field or destination takes.
inline constexpr usize max_side = usize{1} << 15;

enum class Mode : u8 {
    preview = 0,
    canon = 1,
};

// An RGBA8 image: four bytes per pixel, straight alpha, rows row_stride bytes apart.
struct Rgba8Image final {
    View<u8> pixels;
    usize width{0};
    usize height{0};
    usize row_stride{0};
};
struct MutableRgba8Image final {
    MutableView<u8> pixels;
    usize width{0};
    usize height{0};
    usize row_stride{0};
};

// Destination pixels [x0, x1) x [y0, y1).
struct Region final {
    usize x0{0};
    usize y0{0};
    usize x1{0};
    usize y1{0};
};

// Separable resampling to target_width x target_height. Both modes use one lattice: target pixel
// x covers the source footprint (x + [0, 1)) w / W - 1/2 (source node coordinates; node k is the
// centre of source pixel k). Preview reads the footprint's centre, (x + 1/2) w / W - 1/2; canon
// averages over it. Coordinates outside the source clamp to its border.
struct AxisMap final {
    usize target_width{0};
    usize target_height{0};
};

// Destination pixel centre (x, y) reads source node coordinates
// (ou + a11 x + a12 y, ov + a21 x + a22 y).
struct AffineMap final {
    double a11{1.0};
    double a12{0.0};
    double a21{0.0};
    double a22{1.0};
    double ou{0.0};
    double ov{0.0};
};

// A regular destination grid of nodes_x by nodes_y nodes, spacing pixels apart, each node
// carrying its source position: source_uv[2 (row nodes_x + column)] = u, [+ 1] = v. Each grid
// square is two triangles, mapped affinely. Any finite positions are valid (folds, collapsed
// triangles, positions outside the source).
struct MeshMap final {
    usize nodes_x{0};
    usize nodes_y{0};
    double spacing{1.0};
    View<double> source_uv;
};

// u = (h0 x + h1 y + h2) / w, v = (h3 x + h4 y + h5) / w, w = h6 x + h7 y + h8, required
// positive on the destination region's pixel squares (to half a pixel beyond its corner pixel
// centres, where canon integrates). Canon also refuses a map whose w there varies by more than
// 32 times (its least below 1/32 of its largest): the horizon may come no closer than that.
struct ProjectiveMap final {
    double h[9]{1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0};
};

namespace detail {
struct FieldState;
struct WorkspaceState;
struct FieldAccess;
} // namespace detail

// Options fixed at construction.
struct FieldOptions final {
    // The bounded odd bubble (owner, 2026-11-22: off by default, behind a flag). Not yet
    // implemented in the separated form: make refuses true with ErrorKind::unsupported.
    bool bubble{false};
};

// A box of source node coordinates, closed: u0 <= u <= u1 and v0 <= v <= v1. Empty when `empty`.
struct NodeBox final {
    usize u0{0};
    usize v0{0};
    usize u1{0};
    usize v1{0};
    bool empty{true};
};

// A compiled field. Move-only; the default field is empty and every operation refuses it.
class Field final {
public:
    Field() noexcept = default;
    ~Field();
    Field(const Field&) = delete;
    Field& operator=(const Field&) = delete;
    Field(Field&& other) noexcept;
    Field& operator=(Field&& other) noexcept;

    // A field for a width x height source (2 <= width, 2 <= height, both <= max_side).
    [[nodiscard]] static OperationResult<Field> make(usize width, usize height, const FieldOptions& options) noexcept;

    // Copies the source and settles every row's admission. The image must have the field's
    // size. On failure the field is left empty-of-content (not ready) and its storage is kept.
    [[nodiscard]] OperationStatus compile(const Rgba8Image& source) noexcept;

    // Local recompile (owner, 2026-11-23, for edited canvases): copies the pixels of `changed`
    // (source pixels [x0, x1) x [y0, y1)) from `source` into the field and recompiles the rows
    // they lie in. Rows compile independently, so the field afterwards is, byte for byte, the
    // field a whole compile of the edited source gives, provided the source's pixels outside
    // `changed` are the ones the field already holds (they are not read). The result is the
    // node box outside which every field value is unchanged (the edit grown by the closure's
    // reach, four nodes each way, clamped; conservative). Requires a compiled field and an image
    // of its size. On failure the field is not ready (compile it whole again).
    [[nodiscard]] OperationResult<NodeBox> recompile(const Rgba8Image& source, const Region& changed) noexcept;

    [[nodiscard]] bool ready() const noexcept;
    [[nodiscard]] usize width() const noexcept;
    [[nodiscard]] usize height() const noexcept;
    // The bytes this field owns (source copy, corrections, tables).
    [[nodiscard]] usize storage_bytes() const noexcept;

    // The premultiplied field value at source node coordinates (u, v), clamped to the source:
    // values[0..3] = premultiplied red, green, blue, alpha (unclamped). The Surface's value,
    // bit for bit (bubble off).
    [[nodiscard]] OperationStatus evaluate(double u, double v, MutableView<double> values) const noexcept;

private:
    explicit Field(detail::FieldState* state) noexcept : state_(state) {}
    void release() noexcept;
    detail::FieldState* state_{nullptr};
    friend struct detail::FieldAccess;
};

// Per-thread scratch for transfers (tile local fields, contest batches, canon cell pools).
// Move-only; one workspace serves one call at a time.
class Workspace final {
public:
    Workspace() noexcept = default;
    ~Workspace();
    Workspace(const Workspace&) = delete;
    Workspace& operator=(const Workspace&) = delete;
    Workspace(Workspace&& other) noexcept;
    Workspace& operator=(Workspace&& other) noexcept;

    [[nodiscard]] static OperationResult<Workspace> make() noexcept;
    [[nodiscard]] usize storage_bytes() const noexcept;

private:
    explicit Workspace(detail::WorkspaceState* state) noexcept : state_(state) {}
    void release() noexcept;
    detail::WorkspaceState* state_{nullptr};
    friend struct detail::FieldAccess;
};

// The destination pixels whose preview or canon may change when the field of a source_width x
// source_height source changes only inside `box` (conservative): for an axis map onto a
// destination of the map's target size, and for an affine map onto a destination_width x
// destination_height destination. A box touching a source border reaches without limit beyond
// it (coordinates outside the source clamp to the border). Affine regions are whole 16-pixel
// canon tiles, grown for the composited passes' slanted reads. A singular affine map gives the whole destination; an empty box an empty region.
struct affected_region_t final {
    [[nodiscard]] Region operator()(const NodeBox& box, const AxisMap& map, usize source_width, usize source_height) const noexcept;
    [[nodiscard]] Region operator()(const NodeBox& box, const AffineMap& map, usize source_width, usize source_height,
                                         usize destination_width, usize destination_height) const noexcept;
};
inline constexpr affected_region_t affected_region{};

// ---------------------------------------------------------------- lines (1D)
//
// A line field: `nodes` samples of `lanes` doubles each (node k, lane l at
// values[k node_stride + l]), compiled with the same arithmetic as a 2D field's rows (paper
// closure, no bubble). The owner, 2026-11-23: one API for 1D and 2D, the line as its own field.

inline constexpr usize max_line_lanes = 64;
// The largest line a field takes.
inline constexpr usize max_line_nodes = usize{1} << 28;

struct LineSamples final {
    View<double> values;
    usize nodes{0};
    usize lanes{0};
    usize node_stride{0};
};
struct MutableLineSamples final {
    MutableView<double> values;
    usize nodes{0};
    usize lanes{0};
    usize node_stride{0};
};

namespace detail {
struct LineFieldState;
} // namespace detail

class LineField final {
public:
    LineField() noexcept = default;
    ~LineField();
    LineField(const LineField&) = delete;
    LineField& operator=(const LineField&) = delete;
    LineField(LineField&& other) noexcept;
    LineField& operator=(LineField&& other) noexcept;

    // A field for 2 <= nodes <= max_line_nodes samples of 1 <= lanes <= max_line_lanes.
    [[nodiscard]] static OperationResult<LineField> make(usize nodes, usize lanes, const FieldOptions& options) noexcept;
    // Settles every cell. Samples must be finite and have the field's nodes and lanes. On
    // failure the field is not ready and keeps its storage.
    [[nodiscard]] OperationStatus compile(const LineSamples& samples) noexcept;
    [[nodiscard]] bool ready() const noexcept;
    [[nodiscard]] usize nodes() const noexcept;
    [[nodiscard]] usize lanes() const noexcept;
    [[nodiscard]] usize storage_bytes() const noexcept;
    // The field at node coordinate x (clamped to [0, nodes - 1]), every lane.
    [[nodiscard]] OperationStatus evaluate(double x, MutableView<double> values) const noexcept;

private:
    explicit LineField(detail::LineFieldState* state) noexcept : state_(state) {}
    void release() noexcept;
    detail::LineFieldState* state_{nullptr};
    friend struct detail::FieldAccess;
};

// target sample k = the field at positions[k] (finite; clamped). On failure nothing has been
// written.
struct transfer_points_t final {
    [[nodiscard]] OperationStatus operator()(const LineField& field, View<double> positions, const MutableLineSamples& target) const noexcept;
};
inline constexpr transfer_points_t transfer_points{};

// Resamples to target.nodes samples on one lattice: target k covers (k + [0, 1)) n / N - 1/2.
// Preview reads its centre, (k + 1/2) n / N - 1/2; canon averages over it (exact for the quintic
// cells). Lanes must match. On failure nothing has been written.
struct transfer_t final {
    [[nodiscard]] OperationStatus operator()(const LineField& field, Mode mode, const MutableLineSamples& target) const noexcept;
    // Transfers. The destination region must lie inside the destination image; the destination
    // must not overlap the field's storage. Output is straight-alpha RGBA8 (premultiplied value
    // clamped to [0, alpha], alpha to [0, 1], then divided). On failure no pixel of the region has
    // been written.
    [[nodiscard]] OperationStatus operator()(const Field& field, const AxisMap& map, Mode mode, const MutableRgba8Image& destination,
                                           const Region& region, Workspace& workspace) const noexcept;
    [[nodiscard]] OperationStatus operator()(const Field& field, const AffineMap& map, Mode mode, const MutableRgba8Image& destination,
                                           const Region& region, Workspace& workspace) const noexcept;
    [[nodiscard]] OperationStatus operator()(const Field& field, const MeshMap& map, Mode mode, const MutableRgba8Image& destination,
                                           const Region& region, Workspace& workspace) const noexcept;
    [[nodiscard]] OperationStatus operator()(const Field& field, const ProjectiveMap& map, Mode mode, const MutableRgba8Image& destination,
                                           const Region& region, Workspace& workspace) const noexcept;
};
inline constexpr transfer_t transfer{};

// ---------------------------------------------------------------- surfaces (2D, binary64)
//
// A tensor CONV interpolant through a lattice of binary64 nodes, with exact first derivatives,
// seams and an optional bubble limiter: stx_conv's surface (STX 7d6eef6, surface.hpp and
// detail/surface_kernel.hpp), restated with the same formulas in the same order, so every
// value and derivative is stx_conv's bit for bit. It is the surface of GUI.Forms' 3D plots
// (Plot3DView, through stx_raster3d's tessellation and picking): the owner's D6 "b: do pull
// it" (STXC audit ledger A1). The image Field above stays the paper closure without a bubble;
// a Surface's closure and bubble are its own shape's.
//
// A surface is addressed in node units: u in [0, cells_u], v in [0, cells_v], integer
// coordinates at the nodes. It passes through every node; its value at (u, v) depends on the
// 6 by 6 block of nodes around the cell (8 by 8 next to a seam) and on nothing else. Each
// channel is interpolated on its own: u-lines first, then one v-line through the u-line values
// at the query. Seams cut every difference stencil along a whole node row or column; values
// stay continuous across a seam. With the cubic closure a segment between seams reproduces a
// cubic exactly. The bubble adds the six-sample quintic's detail within a bound: `standard` is
// one-sided (discontinuous in the data), `continuous` symmetric and continuous in the data, so
// a surface through moving nodes never cracks.

enum class SurfaceBubble : u8 {
    none = 0,
    standard = 1,   // the one-sided sign bound
    continuous = 2, // the symmetric bound, continuous in the data
};

enum class SurfaceClosure : u8 {
    paper = 0, // second-order one-sided ends, as the paper
    cubic = 1, // cubic-exact ends: a cubic segment is reproduced exactly
};

inline constexpr usize max_surface_channels = 4;
// The largest finite node magnitude a surface accepts.
inline constexpr double max_surface_magnitude = 1e100;

// The fixed shape of a surface: node counts (at least 2 along v and along an open u, 3 around a
// periodic u), channels (1 to max_surface_channels), whether it closes around u, the end
// closure and the bubble.
struct SurfaceShape final {
    usize nodes_u{0};
    usize nodes_v{0};
    usize channels{1};
    bool periodic_u{false};
    SurfaceClosure closure{SurfaceClosure::cubic};
    SurfaceBubble bubble{SurfaceBubble::continuous};
};

// A surface point: per channel the value and its two derivatives per node unit. Only the
// first `channels` entries are written.
struct SurfaceSample final {
    double value[max_surface_channels]{};
    double along_u[max_surface_channels]{};
    double along_v[max_surface_channels]{};
};

namespace detail {
struct SurfaceState;
} // namespace detail

// States: unprepared (made, or after a failed first compile) and ready. compile and evaluation
// do not allocate; evaluation is const and may run on several threads at once on a ready
// surface. Move-only; the default (or moved-from) surface is empty and every operation refuses
// it.
class Surface final {
public:
    Surface() noexcept = default;
    ~Surface();
    Surface(const Surface&) = delete;
    Surface& operator=(const Surface&) = delete;
    Surface(Surface&& other) noexcept;
    Surface& operator=(Surface&& other) noexcept;

    // Allocates everything the shape needs. An invalid shape is invalid_argument, one whose
    // sizes overflow limit_exceeded, exhaustion out_of_memory; nothing is left behind.
    [[nodiscard]] static OperationResult<Surface> make(const SurfaceShape& shape) noexcept;

    // Compiles the surface through `nodes`, [v][u][channel] contiguous (nodes_u nodes_v
    // channels values). `seams_u` and `seams_v` are empty or hold one entry per node along
    // that direction, nonzero at a seam. Validation runs before anything is written: a wrong
    // length or a non-finite node is invalid_argument, a magnitude over max_surface_magnitude
    // out_of_range, and each leaves the surface as it was (ready or not). Nothing borrowed is
    // kept after the call.
    [[nodiscard]] OperationStatus compile(View<double> nodes, View<u8> seams_u, View<u8> seams_v) noexcept;

    // The value of every channel at (u, v) into values[0 .. channels). u is wrapped when
    // periodic and clamped otherwise; v is clamped. An unprepared surface, a short output or a
    // non-finite coordinate is refused (invalid_argument, out_of_range for the coordinate);
    // on failure the output is unchanged.
    [[nodiscard]] OperationStatus evaluate(double u, double v, MutableView<double> values) const noexcept;
    // The value and both derivatives (per node unit). Failures as evaluate.
    [[nodiscard]] OperationStatus evaluate_with_derivatives(double u, double v, SurfaceSample& sample) const noexcept;

    [[nodiscard]] bool ready() const noexcept;
    // The shape it was made with; an empty surface's has no nodes and no channels.
    [[nodiscard]] SurfaceShape shape() const noexcept;
    [[nodiscard]] usize cells_u() const noexcept;
    [[nodiscard]] usize cells_v() const noexcept;
    [[nodiscard]] usize storage_bytes() const noexcept;

private:
    explicit Surface(detail::SurfaceState* state) noexcept : state_(state) {}
    void release() noexcept;
    detail::SurfaceState* state_{nullptr};
};

} // namespace stxlib::conv
