#pragma once

// The inputs the block engine's blocks hand to stxlib::settings and
// FileLock (include/stxlib/settings_schema.ic.toml, settings_store.ic.toml
// and file_lock.ic.toml): one folder for every store and lock, beside the
// scratch files (ic_inputs.hpp, scratch_file), so remove_scratch takes it
// too; one schema every Store block opens with; a migration step that
// changes nothing; and default texts of a drawn length. The keys are
// ic_inputs.hpp's text_key ("k000" to "k255", and "kzzz"), each a valid
// settings key.
//
// Every store a block opens reads and writes the one file
// <folder>/preferences.settings, so the engine's two slots are two writers
// of one file, as two copies of a program are (settings.hpp, "Several
// processes").

#include "ic/engine/ic_inputs.hpp"
#include "stxlib/files.hpp"
#include "stxlib/path.hpp"
#include "stxlib/settings.hpp"
#include "stxlib/text.hpp"
#include "stxlib/types.hpp"

namespace stxlib_ic::inputs {

// <scratch directory>/settings, made when missing (each call, so a folder
// removed by remove_scratch is made again with the scratch directory).
inline const stxlib::Path& settings_directory() noexcept {
    static stxlib::Path folder{};
    static bool named = false;
    static_cast<void>(scratch_file(0));
    if (!named) {
        stxlib::OperationResult<stxlib::Path> relative = stxlib::Path::parse("settings");
        if (relative.failed()) unavailable("the settings folder's name");
        stxlib::OperationResult<stxlib::Path> joined = scratch().directory.join(*relative.value());
        if (joined.failed()) unavailable("the settings folder");
        folder = static_cast<stxlib::OperationResult<stxlib::Path>&&>(joined).take_value();
        named = true;
    }
    static_cast<void>(stxlib::create_directory(folder));
    return folder;
}

// <settings folder>/ic.lock, the file every FileLock block locks (not the
// stores' own .lock, so the two components never wait on each other).
inline const stxlib::Path& lock_file() noexcept {
    static stxlib::Path file{};
    static bool named = false;
    const stxlib::Path& folder = settings_directory();
    if (!named) {
        stxlib::OperationResult<stxlib::Path> relative = stxlib::Path::parse("ic.lock");
        if (relative.failed()) unavailable("the lock file's name");
        stxlib::OperationResult<stxlib::Path> joined = folder.join(*relative.value());
        if (joined.failed()) unavailable("the lock file");
        file = static_cast<stxlib::OperationResult<stxlib::Path>&&>(joined).take_value();
        named = true;
    }
    return file;
}

// The schema every Store block opens with: part "preferences", version 1,
// a boolean k000, an integer k001 in [0, 100] and a text k002 of at most 64
// bytes. Built once and never destroyed, so it outlives every store.
inline const stxlib::settings::Schema& settings_schema() noexcept {
    static stxlib::settings::Schema* schema = nullptr;
    if (schema == nullptr) {
        stxlib::OperationResult<stxlib::settings::Schema> made = stxlib::settings::Schema::create("preferences", 1);
        if (made.failed()) unavailable("the settings schema");
        static stxlib::settings::Schema kept = static_cast<stxlib::OperationResult<stxlib::settings::Schema>&&>(made).take_value();
        const bool added = kept.add_boolean(text_key(0), false).succeeded() &&
                           kept.add_integer(text_key(1), 0, 100, 50).succeeded() &&
                           kept.add_text(text_key(2), 64, "").succeeded();
        if (!added) unavailable("the settings schema's keys");
        schema = &kept;
    }
    return *schema;
}

// A migration step that changes nothing (Schema::add_migration's blocks).
inline stxlib::OperationStatus settings_step(stxlib::settings::MigrationEntries& entries) noexcept {
    static_cast<void>(entries);
    return stxlib::OperationStatus::success();
}

// `length` bytes of 'a' (at most 255): a text default.
inline stxlib::TextView settings_text(const usize length) noexcept {
    static char bytes[255]{};
    const usize count = length < sizeof(bytes) ? length : sizeof(bytes);
    for (usize index = 0; index < count; ++index) bytes[index] = 'a';
    stxlib::OperationResult<stxlib::TextView> text = stxlib::validate_utf8(bytes, count);
    if (text.failed()) unavailable("a settings text");
    return *text.value();
}

} // namespace stxlib_ic::inputs
