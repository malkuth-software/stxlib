#pragma once

// Scratch directories a killed run left behind. A test that makes its
// scratch directory in the temporary directory removes it when it ends;
// a run ctest kills past its budget cannot, and leaves the directory with
// everything in it (the store's files, a FileLock's lock and its gate,
// files.hpp). Each new run removes the directories of its own prefix
// whose last change (their WallTime, which survives a reboot, where an
// IntervalTime stamp does not) is older than stale_scratch_age, longer
// than any run lasts, so the directories of runs going on beside it (other
// shards, a race's children) are kept: a run's directory changes whenever
// a file in it is made, replaced or removed.

#include "stxlib/clocks.hpp"
#include "stxlib/error.hpp"
#include "stxlib/files.hpp"
#include "stxlib/path.hpp"
#include "stxlib/text.hpp"
#include "stxlib/types.hpp"

namespace stxlib_tests {

inline constexpr stxlib::Duration stale_scratch_age = stxlib::Duration::seconds(7200);
inline constexpr stxlib::usize stale_scratch_listing_limit = 1U << 16U;

// Removes each entry of `temporary` whose name begins with `prefix` and
// that has not changed for stale_scratch_age.
inline void remove_stale_scratch(const stxlib::Path& temporary, const stxlib::TextView prefix) noexcept {
    const stxlib::OperationResult<stxlib::DirectoryListing> listing =
        stxlib::list_directory(temporary, stale_scratch_listing_limit);
    if (listing.failed()) return;
    const stxlib::DirectoryListing& entries = *listing.value();
    const stxlib::WallTime now = stxlib::WallTime::now();
    for (stxlib::usize index = 0; index < entries.count(); ++index) {
        const stxlib::PathText name = entries.name(index);
        if (name.count() < prefix.count()) continue;
        bool matches = true;
        for (stxlib::usize at = 0; at < prefix.count() && matches; ++at) matches = name.data()[at] == prefix.data()[at];
        if (!matches) continue;
        stxlib::OperationResult<stxlib::Path> relative = stxlib::Path::parse_wtf8(name.data(), name.count());
        if (relative.failed()) continue;
        stxlib::OperationResult<stxlib::Path> entry = temporary.join(*relative.value());
        if (entry.failed()) continue;
        const stxlib::OperationResult<stxlib::FileInformation> seen =
            stxlib::inspect(*entry.value(), stxlib::LinkMode::no_follow);
        if (seen.failed() || (*seen.value()).kind != stxlib::FileKind::directory) continue;
        if (stale_scratch_age < now.since((*seen.value()).modified)) {
            static_cast<void>(stxlib::remove_tree(*entry.value()));
        }
    }
}

} // namespace stxlib_tests
