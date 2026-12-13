// Web storage (include/stxlib/web.hpp): validation, then the Emscripten
// family's storage module (hosted/web_backend.hpp). Every other family
// answers unsupported here and links no web module. Holds no state.

#include "stxlib/capabilities.hpp"
#include "stxlib/web.hpp"

#include "core/host_failure.hpp"

#if defined(__EMSCRIPTEN__)
#include "hosted/web_backend.hpp"
#endif

namespace stxlib {

namespace {

OperationStatus unsupported(const Operation operation) noexcept {
    const OperationStatus result = host_failure::failed(ErrorKind::unsupported, operation, HostCode::none);
    return result;
}

bool known_kind(const StorageKind kind) noexcept {
    const bool result = kind == StorageKind::memory || kind == StorageKind::indexed_db ||
                        kind == StorageKind::origin_private;
    return result;
}

} // namespace

Durability web_storage_durability_t::operator()(const StorageKind kind) const noexcept {
    switch (kind) {
    case StorageKind::memory:
        return Durability::none;
    case StorageKind::indexed_db:
        return Durability::ordered;
    case StorageKind::origin_private:
        return Durability::durable;
    }
    return Durability::none;
}

OperationStatus mount_web_storage_t::operator()(const Path& path, const StorageKind kind) const noexcept {
    const Operation operation = "stxlib.web.mount";
    if (!capability_supported(Capability::web_storage)) return unsupported(operation);
    if (!known_kind(kind)) return host_failure::failed(ErrorKind::invalid_argument, operation, HostCode::invalid_value);
    if (!path.is_absolute()) return host_failure::failed(ErrorKind::invalid_argument, operation, HostCode::invalid_name);
#if defined(__EMSCRIPTEN__)
    OperationResult<Buffer<char>> name = path.posix_name();
    if (name.failed()) {
        const ErrorKind failure = (*name.error()).kind();
        if (failure == ErrorKind::out_of_memory) return OperationStatus::failure(*name.error());
        return host_failure::failed(ErrorKind::invalid_argument, operation, HostCode::invalid_name);
    }
    const OperationStatus result = web_backend::mount((*name.value()).view().data(), kind);
    return result;
#else
    return unsupported(operation);
#endif
}

OperationStatus restore_web_storage_t::operator()() const noexcept {
    const Operation operation = "stxlib.web.restore";
    if (!capability_supported(Capability::web_storage)) return unsupported(operation);
#if defined(__EMSCRIPTEN__)
    const OperationStatus result = web_backend::restore();
    return result;
#else
    return unsupported(operation);
#endif
}

OperationStatus persist_web_storage_t::operator()() const noexcept {
    const Operation operation = "stxlib.web.persist";
    if (!capability_supported(Capability::web_storage)) return unsupported(operation);
#if defined(__EMSCRIPTEN__)
    const OperationStatus result = web_backend::persist();
    return result;
#else
    return unsupported(operation);
#endif
}

OperationStatus persist_web_storage_on_page_hide_t::operator()() const noexcept {
    const Operation operation = "stxlib.web.persist_on_page_hide";
    if (!capability_supported(Capability::web_storage)) return unsupported(operation);
#if defined(__EMSCRIPTEN__)
    const OperationStatus result = web_backend::persist_on_page_hide();
    return result;
#else
    return unsupported(operation);
#endif
}

OperationStatus request_web_storage_persist_t::operator()() const noexcept {
    const Operation operation = "stxlib.web.request_persist";
    if (!capability_supported(Capability::web_storage)) return unsupported(operation);
#if defined(__EMSCRIPTEN__)
    const OperationStatus result = web_backend::request_persist();
    return result;
#else
    return unsupported(operation);
#endif
}

} // namespace stxlib
