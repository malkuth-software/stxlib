#pragma once

// A door into Stream and BlockingStream for tests and tools: open either on
// a backend the caller made (the null backend with a test's setup), and
// reach the backend of an open one (to raise a null event or stall it).
// Not for programs: the public open() picks and owns the backend.

#include "stxlib/audio.hpp"
#include "stxlib/unique.hpp"

#include "audio/backend.hpp"

namespace stxlib::audio::detail {

struct StreamAccess final {
    // As Stream::open, on `backend` (its kind is the stream's; config.backend
    // is not read). Failures: as Stream::open.
    [[nodiscard]] static OperationResult<Stream> open_with(const StreamConfig& config, const StreamCallbacks& callbacks,
                                                           Unique<DeviceBackend> backend) noexcept;
    [[nodiscard]] static OperationResult<BlockingStream> open_blocking_with(const StreamConfig& config,
                                                                            Unique<DeviceBackend> backend) noexcept;
    // The backend of an open stream; null when empty. Borrowed.
    [[nodiscard]] static DeviceBackend* backend_of(Stream& stream) noexcept;
    [[nodiscard]] static DeviceBackend* backend_of(BlockingStream& stream) noexcept;
};

} // namespace stxlib::audio::detail
