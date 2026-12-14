#pragma once

// stxlib::drape: a thin plate draped over obstacles. A height field z on a regular lattice of
// nodes relaxes toward the minimum of the plate energy
//
//     E(z) = bending/2 |lap z|^2 + tension/2 |grad z|^2 + spring/2 |z - load|^2
//
// subject to z >= obstacle at every node. The lattice operators are the five-point stencils
// over 16 (lap z at a node is (sum of its four neighbours - 4 z) / 16; grad z is the difference
// along each lattice edge over 4). The sheet is a graph over the lattice, one height per node,
// so it cannot fold over itself, and contact is the projection z = max(obstacle, z): no
// collision search exists. Where a draped look needs material that never self-folds (keys,
// wells, folds and creases pressed into paper or cloth), this is the whole problem; a cloth
// simulation would solve a harder one.
//
// The iteration is projected gradient descent with Nesterov's constant momentum for a strongly
// convex quadratic (Nesterov, Introductory Lectures on Convex Optimization, 2004, section 2.2,
// the constant step scheme with the gradient mapping for simple sets). The Laplacian over 16
// has its spectrum in [-1/2, 0], so the energy's Hessian has its spectrum in [mu, L] with
//
//     mu = spring,   L = spring + tension/2 + bending/4,
//
// and each sweep takes the step 1/L from the extrapolated point (the lookahead), projects onto
// the obstacle, and extrapolates again by the momentum (sqrt(L) - sqrt(mu)) / (sqrt(L) +
// sqrt(mu)). In exact arithmetic, from a lookahead equal to the height, after n sweeps
//
//     E(z_n) - E* <= (1 - sqrt(mu/L))^n (E(z_0) - E* + mu/2 |z_0 - z*|^2),
//
// the optimal first-order rate: about sqrt(L/mu) sweeps per factor e of error, against L/mu for
// plain gradient (Jacobi) relaxation. In binary32 the iteration converges to the rounding of
// the heights; that floor is not certified.
//
// A box of nodes relaxes against the rest of the sheet: the ring of nodes around it is held, so
// a moved obstacle re-solves only the box it touched. A call reads the obstacle, the load and
// the height inside the box, and the lookahead on the box grown by two nodes (clipped to the
// lattice); it writes the height and the lookahead inside the box, and nothing else (subnormal
// values it reads in the height and lookahead are written back as zero of their sign, below).
// The lattice's outermost nodes are always held, so the box is clipped to the interior.
//
// The lookahead is the iteration's state: keep it with the height between calls. A new sheet
// starts with its lookahead equal to its height (both zero is the usual start).
//
// Floating point (docs/CODE_STYLE_APPENDIX.md, A1): binary32, operations in the order written
// above (each sum left to right), no contraction and no fused multiply-add; every SIMD tier
// (stxlib/simd.hpp) gives the scalar tier's bits, so a result is the same on every target, at
// every level and on every thread. No subnormal is accepted or produced: one read is taken as
// zero of its sign (a subnormal height or lookahead the call reads is rewritten so), and a
// result that would be subnormal is stored as zero of its sign. Non-finite values are refused.
//
// Threads: relax is reentrant. Calls on separate threads need separate workspaces, and boxes
// that do not overlap the nodes the other calls read (each box grown by two). Outside its box a
// call stores only the flushed subnormals it read.

#include "stxlib/result.hpp"
#include "stxlib/types.hpp"
#include "stxlib/vector.hpp"
#include "stxlib/view.hpp"

namespace stxlib::drape {

// The lattice: columns x rows nodes, row-major, node (i, j) at index j * columns + i. Both are at
// least 3, so the interior is not empty.
struct Lattice final {
    usize columns{0};
    usize rows{0};
};

// Nodes [left, right) x [top, bottom). A box is clipped to the lattice's interior,
// [1, columns - 1) x [1, rows - 1); a box empty after clipping relaxes nothing.
struct Box final {
    usize left{0};
    usize top{0};
    usize right{0};
    usize bottom{0};
};

// The plate's coefficients: bending >= 0, tension >= 0, spring > 0 (and normal), all finite,
// with 1 / L normal (L as above).
struct Plate final {
    float bending{1.0f};
    float tension{0.0f};
    float spring{0.01f};
};

// What the sheet lies on and is pulled toward: the obstacle it cannot go below, and the load,
// the height the spring pulls each node to. Each holds columns * rows values. They may be the
// same storage as each other, never the sheet's.
struct Ground final {
    View<float> obstacle;
    View<float> load;
};

// The sheet: its height and its lookahead (the extrapolated point), columns * rows values each.
// Neither overlaps the other or the ground.
struct Sheet final {
    MutableView<float> height;
    MutableView<float> lookahead;
};

namespace detail {
struct WorkspaceAccess;
} // namespace detail

// Scratch for relax: the curvature of the box's band, and copies of the ground where it holds
// subnormal values. Grows to the largest box it has served and keeps its storage. One workspace
// per thread. Moving leaves the source empty.
class Workspace final {
public:
    Workspace() noexcept = default;
    Workspace(const Workspace&) = delete;
    Workspace& operator=(const Workspace&) = delete;
    Workspace(Workspace&& other) noexcept = default;
    Workspace& operator=(Workspace&& other) noexcept = default;
    ~Workspace() = default;

private:
    friend struct detail::WorkspaceAccess;
    Vector<float> curvature_;
    Vector<float> obstacle_;
    Vector<float> load_;
};

struct relax_t final {
    // Relaxes the sheet inside `box` (clipped to the interior) by `sweeps` sweeps against the
    // ground. Each sweep costs two five-point stencils per node of the box.
    //
    // Fails with invalid_argument, and changes nothing, when the lattice is smaller than 3 x 3
    // or its node count is not representable, a view does not hold columns * rows values, the
    // sheet overlaps itself or the ground, the plate is outside its domain, or a value the call
    // reads is not finite; with out_of_memory, and changes nothing, when the workspace cannot
    // grow. Zero sweeps or an empty box validate and change nothing.
    [[nodiscard]] OperationStatus operator()(const Lattice& lattice, const Box& box, usize sweeps, const Plate& plate,
                                             const Ground& ground, const Sheet& sheet,
                                             Workspace& workspace) const noexcept;
};
inline constexpr relax_t relax{};

} // namespace stxlib::drape
