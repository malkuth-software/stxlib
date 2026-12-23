#pragma once

// A private module's end: STXlib inside a module that another program loads
// and unloads while it keeps running (GUI.Forms' guest UI, a plug-in
// editor). Built with STXLIB_STATE_PRIVATE (CMakeLists.txt), the module
// holds its own STXlib state, hidden, shared with no other module (owner
// ruling A, 2026-12-21: "private. always private."), and at its unload gives
// back everything that state and its allocator hold:
// - every block of the allocator, at once (stx_minmallocpp: its regions,
//   huge mappings and heap table; the host backend: every tagged block in
//   its registry, and the registry), so that a never-destroyed static of
//   the module (rule 1: termination releases nothing) leaves nothing
//   behind once the module is gone;
// - the thread-exit hooks (POSIX: the pthread keys; Windows: nothing, the
//   TLS callback goes with the image), so that no thread exiting later calls
//   into unmapped code.
//
// When. Only once the module's user has said that nothing of the module
// runs any more (permit_module_release): its own threads joined, no object
// of it alive in the program, no callback of it registered with the host.
// Then the release runs at the module's end, from a module-end object in
// stxlib_state whose destructor runs with the module's other static
// destructors (at dlclose or FreeLibrary; at the process's exit too, where
// with nothing of the module running it changes nothing the process sees).
// Without the permission nothing is released, as before: a module still in
// use at its end is the process's exit, and termination releases nothing.
//
// Without STXLIB_STATE_PRIVATE (a shared stxlib_state, or a static one in a
// program) both calls do nothing: the state is the process's.
//
// macOS: dyld never unmaps an image that holds Objective-C metadata, so a
// module with Objective-C classes (GUI.Forms' AppKit host) is never
// unloaded and its end never comes before the process's; the release then
// runs at exit only.

namespace stxlib {

// Says that nothing of this module runs any more: the release at its end
// may go ahead. Called by the module's last owner (GUI.Forms: the last
// GuestSurface's destructor, after its threads are joined). A later use of
// the module (a new GuestSurface) withdraws it (hold_module_release).
struct permit_module_release_t final {
    void operator()() const noexcept;
};
inline constexpr permit_module_release_t permit_module_release{};

// Withdraws permit_module_release: the module is in use again.
struct hold_module_release_t final {
    void operator()() const noexcept;
};
inline constexpr hold_module_release_t hold_module_release{};

// Whether this build's state is private to the module (STXLIB_STATE_PRIVATE).
struct module_state_private_t final {
    [[nodiscard]] bool operator()() const noexcept;
};
inline constexpr module_state_private_t module_state_private{};

} // namespace stxlib
