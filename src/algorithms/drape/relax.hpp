#pragma once

// stxlib::drape's relaxation with a chosen kernel table (include/stxlib/drape.hpp). The public
// relax runs it with simd::selected_level()'s table; the tests run it with every tier's and
// compare the results bit for bit.

#include "kernels.hpp"

#include "stxlib/drape.hpp"
#include "stxlib/result.hpp"
#include "stxlib/types.hpp"
#include "stxlib/vector.hpp"

namespace stxlib::drape::detail {

// The workspace's storage, for relax.cpp only.
struct WorkspaceAccess final {
    [[nodiscard]] static Vector<float>& curvature(Workspace& workspace) noexcept { return workspace.curvature_; }
    [[nodiscard]] static Vector<float>& obstacle(Workspace& workspace) noexcept { return workspace.obstacle_; }
    [[nodiscard]] static Vector<float>& load(Workspace& workspace) noexcept { return workspace.load_; }
};

// relax (drape.hpp) on `kernels`' tier: the same contract, the same bits on every tier.
[[nodiscard]] OperationStatus relax_with(const Kernels& kernels, const Lattice& lattice, const Box& box, usize sweeps,
                                         const Plate& plate, const Ground& ground, const Sheet& sheet,
                                         Workspace& workspace) noexcept;

} // namespace stxlib::drape::detail
