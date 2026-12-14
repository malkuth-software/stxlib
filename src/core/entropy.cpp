// Host entropy (include/stxlib/entropy.hpp) over the family's generator
// (host::fill_entropy, hosted/<family>/entropy_<family>.cpp).

#include "stxlib/entropy.hpp"

#include "core/host_failure.hpp"
#include "hosted/host.hpp"

namespace stxlib {

OperationStatus fill_entropy_t::operator()(const MutableView<Byte> output) const noexcept {
    if (output.count() == 0) return OperationStatus::success();
    if (!host::fill_entropy(output.data(), output.count())) {
        return host_failure::failed(ErrorKind::foreign_failure, "stxlib.entropy.fill", HostCode::none);
    }
    return OperationStatus::success();
}

} // namespace stxlib
