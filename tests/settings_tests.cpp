// Tests of stxlib::settings (include/stxlib/settings.hpp) and the pieces it
// added to files.hpp (FileLock, identify), in a fresh directory under the
// host's temporary directory that the test removes again:
// - the schema's refusals (names, secrets, ranges, migrations);
// - a round trip, the file's form, unknown keys kept, a hand edit, a bad
//   value;
// - defaults are not stored: after any seeded sequence of changes and
//   resets over every type, across saves and reopens, the file holds a line
//   for exactly the keys whose values differ from their defaults, and a
//   line written equal to the default or refused when read leaves at the
//   next change to the default;
// - retired keys: remove_undeclared, and a migration step that removes
//   every key the new schema does not declare;
// - damage and recovery from the last good copy, and the defaults without
//   one;
// - migration, a file older than every step, and a file newer than the
//   program (read-only, owner decision 5);
// - two stores of one part: different keys both saved, the same key a
//   conflict (decision 1, option a), resolve both ways, finish's conflict
//   copy and adopting or discarding it, reload adopting only unchanged keys
//   (decision 7);
// - the FileLock in one process, opening while the lock is held (read
//   through it; a damaged file waits and fails busy), two processes
//   racing their saves back to back (the test starts itself twice with
//   "race"; a child that fails names its exit and what it did), and a lock
//   a looping holder asks for again at once still reaching a waiter in
//   time (the lock's gate: waiters take turns).
// Tested, not proved (proofs/REPORT.md).

#include "stxlib/capabilities.hpp"
#include "stxlib/children.hpp"
#include "stxlib/clocks.hpp"
#include "stxlib/desktop.hpp"
#include "stxlib/files.hpp"
#include "stxlib/path.hpp"
#include "stxlib/settings.hpp"
#include "stxlib/text.hpp"
#include "stxlib/threads.hpp"

#include "hosted/file_backend.hpp"

#include "shard.hpp"
#include "stale_scratch.hpp"
#include "test_support.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

using stxlib::Buffer;
using stxlib::Byte;
using stxlib::Duration;
using stxlib::ErrorKind;
using stxlib::FileLock;
using stxlib::HostCode;
using stxlib::OperationResult;
using stxlib::OperationStatus;
using stxlib::Path;
using stxlib::TextView;
using stxlib::usize;
using stxlib::settings::Issue;
using stxlib::settings::LoadState;
using stxlib::settings::MigrationEntries;
using stxlib::settings::Resolution;
using stxlib::settings::SaveOutcome;
using stxlib::settings::Schema;
using stxlib::settings::Store;

TextView view_of(const std::string& text) {
    OperationResult<TextView> valid = stxlib::validate_utf8(text.data(), text.size());
    const TextView result = valid.succeeded() ? *valid.value() : TextView("");
    return result;
}

Path under(const Path& base, const std::string& relative) {
    OperationResult<Path> segment = Path::parse(view_of(relative));
    CHECK(segment.succeeded());
    if (segment.failed()) return Path();
    OperationResult<Path> joined = base.join(*segment.value());
    CHECK(joined.succeeded());
    if (joined.failed()) return Path();
    Path result = static_cast<OperationResult<Path>&&>(joined).take_value();
    return result;
}

std::string read_text(const Path& path) {
    OperationResult<Buffer<Byte>> read = stxlib::read_file(path, 1 << 20);
    if (read.failed()) return std::string();
    const stxlib::View<Byte> view = (*read.value()).view();
    std::string result(reinterpret_cast<const char*>(view.data()), view.count());
    return result;
}

bool write_text(const Path& path, const std::string& text) {
    const stxlib::View<Byte> bytes(reinterpret_cast<const Byte*>(text.data()), text.size());
    const OperationStatus written = stxlib::write_file(path, bytes, stxlib::Durability::none);
    const bool result = written.succeeded();
    return result;
}

bool exists(const Path& path) {
    const OperationResult<stxlib::FileInformation> found = stxlib::inspect(path, stxlib::LinkMode::follow);
    const bool result = found.succeeded();
    return result;
}

template <typename Value>
ErrorKind kind_of(const OperationResult<Value>& result) {
    const ErrorKind kind = result.succeeded() ? static_cast<ErrorKind>(0) : (*result.error()).kind();
    return kind;
}

template <typename Value>
HostCode code_of(const OperationResult<Value>& result) {
    const HostCode code = result.succeeded() ? HostCode::none : static_cast<HostCode>((*result.error()).code());
    return code;
}

HostCode code_of(const OperationStatus& status) {
    const HostCode code = status.succeeded() ? HostCode::none : static_cast<HostCode>((*status.error()).code());
    return code;
}

bool has_issue(const Store& store, const Issue issue) {
    const stxlib::View<stxlib::settings::Diagnostic> diagnostics = store.diagnostics();
    for (usize index = 0; index < diagnostics.count(); ++index) {
        if (diagnostics[index].issue == issue) return true;
    }
    return false;
}

// A scratch directory is "stxlib-settings-<name>-<stamp>", the stamp the
// IntervalTime nanoseconds it was made at, so two made at once differ. Each
// new Scratch first removes those of this prefix a killed run left behind
// (stale_scratch.hpp).
const std::string scratch_prefix = "stxlib-settings-";

class Scratch final {
public:
    explicit Scratch(const std::string& name) {
        OperationResult<Path> temporary = stxlib::temporary_directory();
        CHECK(temporary.succeeded());
        if (temporary.failed()) return;
        const long long stamp = stxlib::IntervalTime::now().count_nanoseconds();
        stxlib_tests::remove_stale_scratch(*temporary.value(), view_of(scratch_prefix));
        root = under(*temporary.value(), scratch_prefix + name + "-" + std::to_string(stamp));
        CHECK(stxlib::create_directory(root).succeeded());
    }
    ~Scratch() { (void)stxlib::remove_tree(root); }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;

    Path root{};
};

// The test schema: version `version` of part "preferences".
Schema make_schema(const stxlib::u32 version) {
    OperationResult<Schema> made = Schema::create("preferences", version);
    CHECK(made.succeeded());
    if (made.failed()) return Schema();
    Schema schema = static_cast<OperationResult<Schema>&&>(made).take_value();
    CHECK(schema.add_boolean("view.wrap", false).succeeded());
    CHECK(schema.add_integer("font.size", 6, 72, 12).succeeded());
    CHECK(schema.add_real("brush.size", 0.5, 64.0, 3.5).succeeded());
    CHECK(schema.add_text("theme", 64, "light").succeeded());
    const TextView sides[] = {"left", "right"};
    CHECK(schema.add_choice("panel.side", stxlib::View<TextView>(sides), 0).succeeded());
    CHECK(schema.add_text_list("recent.path", 4096, 4).succeeded());
    return schema;
}

Store open_store(const Path& directory, const Schema& schema) {
    OperationResult<Store> opened = Store::open_in(directory, schema);
    CHECK(opened.succeeded());
    if (opened.failed()) return Store();
    Store result = static_cast<OperationResult<Store>&&>(opened).take_value();
    return result;
}

bool saved(Store& store) {
    const OperationResult<SaveOutcome> outcome = store.save();
    const bool result = outcome.succeeded();
    return result;
}

// ---- the schema --------------------------------------------------------------

void schema_refusals() {
    CHECK(Schema::create("Bad Part", 1).failed());
    CHECK(Schema::create("preferences", 0).failed());
    Schema schema = make_schema(1);
    CHECK(code_of(schema.add_boolean("view.wrap", true)) == HostCode::invalid_name);  // repeated
    CHECK(code_of(schema.add_boolean("9lives", true)) == HostCode::invalid_name);     // not a letter first
    CHECK(code_of(schema.add_text("sync.token", 64, "")) == HostCode::invalid_name);  // a secret
    CHECK(code_of(schema.add_text("account.password", 64, "")) == HostCode::invalid_name);
    CHECK(code_of(schema.add_integer("zoom", 10, 5, 7)) == HostCode::invalid_value);   // empty range
    CHECK(code_of(schema.add_integer("zoom", 1, 5, 7)) == HostCode::invalid_value);    // default outside
    CHECK(code_of(schema.add_text("name", 4, "toolong")) == HostCode::invalid_value);
    CHECK(code_of(schema.add_migration(1, nullptr)) == HostCode::invalid_value);
    CHECK(schema.version() == 1);
}

// ---- round trip, form, unknown keys, hand edits ------------------------------

void round_trip() {
    Scratch scratch("trip");
    const Schema schema = make_schema(1);
    {
        Store store = open_store(scratch.root, schema);
        CHECK(store.load_state() == LoadState::fresh);
        CHECK(store.integer("font.size") == 12);
        CHECK(store.text("theme") == TextView("light"));
        // Nothing changed: nothing written.
        CHECK(saved(store));
        CHECK(!exists(store.file()));
        CHECK(store.set_integer("font.size", 99).failed()); // outside the range
        CHECK(store.set_integer("font.size", 14).succeeded());
        CHECK(store.set_boolean("view.wrap", true).succeeded());
        CHECK(store.set_real("brush.size", 7.25).succeeded());
        CHECK(store.set_text("theme", "dark\nline").succeeded());
        CHECK(store.set_choice("panel.side", 1).succeeded());
        const TextView recent[] = {"/a/b.txt", "/c=d.txt"};
        CHECK(store.set_items("recent.path", stxlib::View<TextView>(recent)).succeeded());
        CHECK(store.changed());
        CHECK(saved(store));
        CHECK(!store.changed());
    }
    Store again = open_store(scratch.root, schema);
    CHECK(again.load_state() == LoadState::loaded);
    CHECK(again.integer("font.size") == 14);
    CHECK(again.boolean("view.wrap"));
    CHECK(again.real("brush.size") == 7.25);
    CHECK(again.text("theme") == TextView("dark\nline"));
    CHECK(again.choice("panel.side") == 1);
    CHECK(again.item_count("recent.path") == 2);
    CHECK(again.item("recent.path", 1) == TextView("/c=d.txt"));
    CHECK(again.diagnostics().count() == 0);
    // The file's form: header, schema line, escaped values, check line.
    const std::string text = read_text(again.file());
    CHECK(text.rfind("stxlib.settings 1\nschema=local.settings.store/preferences 1\n", 0) == 0);
    CHECK(text.find("theme=dark\\nline\n") != std::string::npos);
    CHECK(text.find("recent.path=/a/b.txt\nrecent.path=/c=d.txt\n") != std::string::npos);
    CHECK(text.find("\ncheck=blake2s:") != std::string::npos);
}

void unknown_keys_and_hand_edits() {
    Scratch scratch("unknown");
    const Schema wide = make_schema(1);
    OperationResult<Schema> narrow_made = Schema::create("preferences", 1);
    CHECK(narrow_made.succeeded());
    Schema narrow = static_cast<OperationResult<Schema>&&>(narrow_made).take_value();
    CHECK(narrow.add_integer("font.size", 6, 72, 12).succeeded());
    {
        Store store = open_store(scratch.root, wide);
        CHECK(store.set_text("theme", "sepia").succeeded());
        CHECK(saved(store));
    }
    {
        // A program that does not know "theme" keeps it.
        Store store = open_store(scratch.root, narrow);
        CHECK(store.set_integer("font.size", 20).succeeded());
        CHECK(saved(store));
    }
    {
        Store store = open_store(scratch.root, wide);
        CHECK(store.text("theme") == TextView("sepia"));
        CHECK(store.integer("font.size") == 20);
    }
    // A hand edit: the checksum disagrees, the value is read; a bad value
    // keeps its default with a diagnostic.
    Store probe = open_store(scratch.root, wide);
    std::string text = read_text(probe.file());
    const usize at = text.find("font.size=20");
    CHECK(at != std::string::npos);
    text.replace(at, 12, "font.size=30");
    const usize theme = text.find("theme=sepia");
    CHECK(theme != std::string::npos);
    text.insert(theme, "view.wrap=maybe\n");
    CHECK(write_text(probe.file(), text));
    Store edited = open_store(scratch.root, wide);
    CHECK(edited.load_state() == LoadState::loaded);
    CHECK(edited.integer("font.size") == 30);
    CHECK(!edited.boolean("view.wrap"));
    CHECK(has_issue(edited, Issue::checksum_mismatch));
    CHECK(has_issue(edited, Issue::invalid_value));
}

// ---- defaults are not stored ----------------------------------------------------

constexpr usize elision_keys = 6;
const char* const elision_names[elision_keys] = {"view.wrap", "font.size", "brush.size",
                                                 "theme",     "panel.side", "recent.path"};
const usize elision_sizes[elision_keys] = {2, 4, 3, 3, 2, 3};

// Sets key `key` to its pool's value `value` (0 is make_schema's default).
bool elision_write(Store& store, const usize key, const usize value) {
    const bool booleans[] = {false, true};
    const stxlib::i64 integers[] = {12, 6, 40, 72};
    const double reals[] = {3.5, 0.5, 7.25};
    const TextView themes[] = {"light", "dark", ""};
    const TextView items[] = {"/a", "/b"};
    // view_of reads a std::string: hold it for the whole call, not one statement.
    const std::string held = elision_names[key];
    const TextView name = view_of(held);
    switch (key) {
    case 0: return store.set_boolean(name, booleans[value]).succeeded();
    case 1: return store.set_integer(name, integers[value]).succeeded();
    case 2: return store.set_real(name, reals[value]).succeeded();
    case 3: return store.set_text(name, themes[value]).succeeded();
    case 4: return store.set_choice(name, value).succeeded();
    default: return store.set_items(name, stxlib::View<TextView>(items, value)).succeeded();
    }
}

bool line_for(const std::string& text, const char* const key) {
    const bool result = text.find("\n" + std::string(key) + "=") != std::string::npos;
    return result;
}

void default_elision() {
    Scratch scratch("elision");
    const Schema schema = make_schema(1);
    usize model[elision_keys] = {};
    stxlib::u64 seed = 0x2545F4914F6CDD1DULL;
    Path file{};
    for (int round = 0; round < 4; ++round) {
        Store store = open_store(scratch.root, schema);
        file = store.file();
        CHECK(store.diagnostics().count() == 0);
        for (usize key = 0; key < elision_keys; ++key) {
            CHECK(store.holds(view_of(elision_names[key])) == (model[key] != 0));
        }
        for (int step = 0; step < 60; ++step) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            const usize key = static_cast<usize>(seed >> 33U) % elision_keys;
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            const usize pick = static_cast<usize>(seed >> 33U) % (elision_sizes[key] + 1);
            if (pick == elision_sizes[key]) {
                CHECK(store.reset(view_of(elision_names[key])).succeeded());
                model[key] = 0;
            } else {
                CHECK(elision_write(store, key, pick));
                model[key] = pick;
            }
            for (usize each = 0; each < elision_keys; ++each) {
                CHECK(store.holds(view_of(elision_names[each])) == (model[each] != 0));
            }
        }
        CHECK(saved(store));
        const std::string text = exists(file) ? read_text(file) : std::string();
        for (usize key = 0; key < elision_keys; ++key) {
            CHECK(line_for(text, elision_names[key]) == (model[key] != 0));
        }
    }
    // A line written equal to the default (an older writer, a hand edit)
    // and a line refused when read both leave at a change to the default.
    {
        Store store = open_store(scratch.root, schema);
        for (usize key = 0; key < elision_keys; ++key) CHECK(store.reset(view_of(elision_names[key])).succeeded());
        CHECK(store.set_integer("font.size", 40).succeeded());
        CHECK(saved(store));
    }
    std::string text = read_text(file);
    const usize at = text.find("font.size=40\n");
    CHECK(at != std::string::npos);
    text.replace(at, 13, "font.size=12\nview.wrap=maybe\n");
    CHECK(write_text(file, text));
    {
        Store store = open_store(scratch.root, schema);
        CHECK(store.integer("font.size") == 12 && !store.boolean("view.wrap"));
        CHECK(has_issue(store, Issue::invalid_value));
        CHECK(store.holds("font.size") && store.holds("view.wrap"));
        CHECK(store.set_integer("font.size", 12).succeeded());
        CHECK(store.reset("view.wrap").succeeded());
        CHECK(!store.holds("font.size") && !store.holds("view.wrap"));
        CHECK(store.changed());
        CHECK(saved(store));
    }
    text = read_text(file);
    CHECK(!line_for(text, "font.size") && !line_for(text, "view.wrap"));
}

// ---- retired keys ------------------------------------------------------------------

// Removes every key the schema being migrated to does not declare.
OperationStatus drop_undeclared(MigrationEntries& entries) noexcept {
    usize index = 0;
    while (index < entries.key_count()) {
        const TextView key = entries.key(index);
        if (entries.declares(key)) {
            index = index + 1;
            continue;
        }
        entries.remove_key(key);
    }
    return OperationStatus::success();
}

void retired_keys() {
    Scratch scratch("retired");
    const Schema wide = make_schema(1);
    OperationResult<Schema> narrow_made = Schema::create("preferences", 1);
    CHECK(narrow_made.succeeded());
    Schema narrow = static_cast<OperationResult<Schema>&&>(narrow_made).take_value();
    CHECK(narrow.add_integer("font.size", 6, 72, 12).succeeded());
    {
        Store store = open_store(scratch.root, wide);
        CHECK(store.set_text("theme", "sepia").succeeded());
        CHECK(store.set_choice("panel.side", 1).succeeded());
        CHECK(store.set_integer("font.size", 20).succeeded());
        CHECK(saved(store));
    }
    {
        Store store = open_store(scratch.root, narrow);
        CHECK(store.holds("theme") && store.holds("panel.side") && !store.holds("brush.size"));
        CHECK(code_of(store.remove_undeclared("Bad Key")) == HostCode::invalid_name);
        CHECK(store.remove_undeclared("brush.size").succeeded()); // none held: nothing
        CHECK(!store.changed());
        CHECK(store.remove_undeclared("theme").succeeded());
        CHECK(!store.holds("theme") && store.holds("panel.side"));
        CHECK(store.changed());
        CHECK(saved(store));
    }
    std::string text = read_text(under(scratch.root, "preferences.settings"));
    CHECK(!line_for(text, "theme") && line_for(text, "panel.side") && line_for(text, "font.size"));
    // A version whose step removes every undeclared key: the declared value
    // stays, the retired one goes.
    OperationResult<Schema> next_made = Schema::create("preferences", 2);
    CHECK(next_made.succeeded());
    Schema next = static_cast<OperationResult<Schema>&&>(next_made).take_value();
    CHECK(next.add_integer("font.size", 6, 72, 12).succeeded());
    CHECK(next.add_migration(1, drop_undeclared).succeeded());
    {
        Store store = open_store(scratch.root, next);
        CHECK(store.integer("font.size") == 20);
        CHECK(!store.holds("panel.side"));
        CHECK(saved(store));
    }
    text = read_text(under(scratch.root, "preferences.settings"));
    CHECK(!line_for(text, "panel.side") && line_for(text, "font.size"));
}

// ---- damage and recovery -------------------------------------------------------

void damage_and_recovery() {
    Scratch scratch("damage");
    const Schema schema = make_schema(1);
    Path file{};
    {
        Store store = open_store(scratch.root, schema);
        file = store.file();
        CHECK(store.set_integer("font.size", 16).succeeded());
        CHECK(saved(store));
        // The second save keeps the first file as the last good copy.
        CHECK(store.set_integer("font.size", 18).succeeded());
        CHECK(saved(store));
    }
    CHECK(exists(under(scratch.root, "preferences.settings.last-good")));
    // Truncated mid-line: damaged; the last good copy is read and restored.
    std::string text = read_text(file);
    CHECK(write_text(file, text.substr(0, text.size() / 2)));
    {
        Store store = open_store(scratch.root, schema);
        CHECK(store.load_state() == LoadState::recovered);
        CHECK(store.integer("font.size") == 16);
        CHECK(has_issue(store, Issue::damaged_file));
        CHECK(has_issue(store, Issue::recovered));
    }
    CHECK(read_text(file).find("font.size=16\n") != std::string::npos);
    OperationResult<stxlib::DirectoryListing> listing = stxlib::list_directory(scratch.root, 64);
    CHECK(listing.succeeded());
    bool set_aside = false;
    if (listing.succeeded()) {
        for (usize index = 0; index < (*listing.value()).count(); ++index) {
            const stxlib::PathText name = (*listing.value()).name(index);
            const std::string spelled(name.data(), name.count());
            if (spelled.rfind("preferences.settings.damaged-", 0) == 0) set_aside = true;
        }
    }
    CHECK(set_aside);
    // Damaged with no good copy: the defaults.
    Scratch bare("bare");
    CHECK(write_text(under(bare.root, "preferences.settings"), "not a settings file\n"));
    Store fresh = open_store(bare.root, schema);
    CHECK(fresh.load_state() == LoadState::reset);
    CHECK(fresh.integer("font.size") == 12);
}

// ---- migration and versions ------------------------------------------------------

OperationStatus rename_size(MigrationEntries& entries) noexcept {
    const OperationStatus result = entries.rename_key("size", "font.size");
    return result;
}

void migration_and_versions() {
    Scratch scratch("versions");
    {
        OperationResult<Schema> old_made = Schema::create("preferences", 1);
        CHECK(old_made.succeeded());
        Schema old_schema = static_cast<OperationResult<Schema>&&>(old_made).take_value();
        CHECK(old_schema.add_integer("size", 6, 72, 12).succeeded());
        Store store = open_store(scratch.root, old_schema);
        CHECK(store.set_integer("size", 22).succeeded());
        CHECK(saved(store));
    }
    Schema current = make_schema(2);
    CHECK(current.add_migration(1, &rename_size).succeeded());
    {
        Store store = open_store(scratch.root, current);
        CHECK(store.load_state() == LoadState::loaded);
        CHECK(store.integer("font.size") == 22);
        // Nothing changed, but the file is written in version 2.
        CHECK(saved(store));
        CHECK(read_text(store.file()).find("/preferences 2\n") != std::string::npos);
    }
    // Older than every step reaches: defaults, with a diagnostic.
    Scratch ancient("ancient");
    {
        OperationResult<Schema> old_made = Schema::create("preferences", 1);
        Schema old_schema = static_cast<OperationResult<Schema>&&>(old_made).take_value();
        CHECK(old_schema.add_integer("font.size", 6, 72, 12).succeeded());
        Store store = open_store(ancient.root, old_schema);
        CHECK(store.set_integer("font.size", 40).succeeded());
        CHECK(saved(store));
    }
    Schema third = make_schema(3);
    CHECK(third.add_migration(2, &rename_size).succeeded());
    {
        Store store = open_store(ancient.root, third);
        CHECK(store.integer("font.size") == 12);
        CHECK(has_issue(store, Issue::too_old));
    }
    // Newer than the program (decision 5): read, never written back.
    const Schema older = make_schema(1);
    Store reader = open_store(scratch.root, older);
    CHECK(reader.load_state() == LoadState::newer);
    CHECK(reader.read_only());
    CHECK(reader.integer("font.size") == 22);
    CHECK(reader.set_integer("font.size", 9).succeeded());
    const OperationResult<SaveOutcome> refused = reader.save();
    CHECK(code_of(refused) == HostCode::invalid_state);
    CHECK(read_text(reader.file()).find("font.size=22\n") != std::string::npos);
}

// ---- two stores of one part --------------------------------------------------------

// Two stores on one file, in three cases (each its own scratch, so each is
// a part of its own: every save is durable, two flushes, and a loaded disk
// spends seconds on each). Different keys: both saved, and a reload adopts
// only the keys this store did not change.
void two_stores_merge() {
    Scratch scratch("two");
    const Schema schema = make_schema(1);
    Store first = open_store(scratch.root, schema);
    Store second = open_store(scratch.root, schema);
    // Different keys: both saved.
    CHECK(first.set_integer("font.size", 30).succeeded());
    CHECK(saved(first));
    CHECK(second.set_text("theme", "dark").succeeded());
    const OperationResult<SaveOutcome> both = second.save();
    CHECK(both.succeeded());
    if (both.succeeded()) CHECK((*both.value()).conflicts == 0);
    {
        Store reader = open_store(scratch.root, schema);
        CHECK(reader.integer("font.size") == 30);
        CHECK(reader.text("theme") == TextView("dark"));
    }
    // Frozen view: second has not adopted first's font size yet.
    CHECK(second.integer("font.size") == 12);
    // Reload adopts only unchanged keys: second's pending choice stays.
    CHECK(first.set_boolean("view.wrap", true).succeeded());
    CHECK(saved(first));
    CHECK(second.set_choice("panel.side", 1).succeeded());
    const OperationResult<bool> reloaded = second.reload_if_changed();
    CHECK(reloaded.succeeded() && *reloaded.value());
    CHECK(second.integer("font.size") == 30);
    CHECK(second.boolean("view.wrap"));
    CHECK(second.choice("panel.side") == 1);
    CHECK(saved(second));
}

// The same key: the later save is refused for it, the file keeps the
// earlier writer's value; use_mine and keep_theirs resolve it.
void two_stores_conflict() {
    Scratch scratch("clash");
    const Schema schema = make_schema(1);
    Store first = open_store(scratch.root, schema);
    Store second = open_store(scratch.root, schema);
    CHECK(first.set_integer("font.size", 40).succeeded());
    CHECK(second.set_integer("font.size", 50).succeeded());
    CHECK(saved(first));
    const OperationResult<SaveOutcome> clash = second.save();
    CHECK(clash.succeeded());
    if (clash.succeeded()) CHECK((*clash.value()).conflicts == 1);
    CHECK(second.conflict_count() == 1);
    CHECK(second.conflict_key(0) == TextView("font.size"));
    CHECK(has_issue(second, Issue::conflict));
    CHECK(second.integer("font.size") == 50); // kept in memory
    CHECK(read_text(second.file()).find("font.size=40\n") != std::string::npos);
    // use_mine: the next save writes it.
    CHECK(second.resolve("font.size", Resolution::use_mine).succeeded());
    CHECK(saved(second));
    CHECK(read_text(second.file()).find("font.size=50\n") != std::string::npos);
    // keep_theirs: the file's value is adopted.
    CHECK(first.set_integer("font.size", 60).succeeded());
    CHECK(second.set_integer("font.size", 61).succeeded());
    CHECK(saved(second));
    CHECK(saved(first));
    CHECK(first.conflict_count() == 1);
    CHECK(first.resolve("font.size", Resolution::keep_theirs).succeeded());
    CHECK(first.integer("font.size") == 61);
    CHECK(!first.changed());
    CHECK(first.resolve("font.size", Resolution::keep_theirs).failed());
}

// finish: a change still in conflict goes to a conflict copy, which a
// later store adopts.
void two_stores_finish() {
    Scratch scratch("copy");
    const Schema schema = make_schema(1);
    Store first = open_store(scratch.root, schema);
    Store second = open_store(scratch.root, schema);
    CHECK(first.set_text("theme", "first").succeeded());
    CHECK(second.set_text("theme", "second").succeeded());
    CHECK(saved(first));
    CHECK(second.finish().succeeded());
    CHECK(!second.changed());
    CHECK(exists(under(scratch.root, "preferences.1.settings")));
    Store later = open_store(scratch.root, schema);
    CHECK(later.text("theme") == TextView("first"));
    CHECK(later.conflict_copy_count() == 1);
    CHECK(has_issue(later, Issue::conflict_copy));
    if (later.conflict_copy_count() == 1) {
        CHECK(later.conflict_copy_number(0) == 1);
        CHECK(later.adopt_conflict_copy(1).succeeded());
        CHECK(later.text("theme") == TextView("second"));
        CHECK(later.changed());
        CHECK(saved(later));
    }
    CHECK(!exists(under(scratch.root, "preferences.1.settings")));
    CHECK(later.discard_conflict_copy(1).failed());
}

// ---- locks and processes ---------------------------------------------------------

void file_lock() {
    Scratch scratch("lock");
    const Path lock_path = under(scratch.root, ".lock");
    OperationResult<FileLock> held = FileLock::acquire(lock_path, Duration::milliseconds(0));
    CHECK(held.succeeded());
    CHECK(held.succeeded() && (*held.value()).held());
    // A second holder, even in this process, waits and gives up.
    const OperationResult<FileLock> second = FileLock::acquire(lock_path, Duration::milliseconds(30));
    CHECK(kind_of(second) == ErrorKind::limit_exceeded);
    CHECK(code_of(second) == HostCode::busy);
    if (held.succeeded()) (*held.value()).release();
    const OperationResult<FileLock> third = FileLock::acquire(lock_path, Duration::milliseconds(0));
    CHECK(third.succeeded());
    // identify tells a replaced file from the one read before.
    const Path file = under(scratch.root, "file");
    CHECK(write_text(file, "one"));
    const OperationResult<stxlib::FileIdentity> before = stxlib::identify(file);
    CHECK(write_text(file, "two"));
    const OperationResult<stxlib::FileIdentity> after = stxlib::identify(file);
    CHECK(before.succeeded() && after.succeeded());
    if (before.succeeded() && after.succeeded()) CHECK(*before.value() != *after.value());
    CHECK(kind_of(stxlib::identify(under(scratch.root, "missing"))) == ErrorKind::not_found);
}

// ---- turns -----------------------------------------------------------------------
//
// Whether a lock gives a waiter its turn against a holder that releases and
// asks again at once. Each round forces one interleaving, by handshakes and
// not by time, so the result does not depend on load or the scheduler:
//   1. the holder (a thread) takes the lock;
//   2. the waiter (this side) asks, and is shown to be waiting: with
//      FileLock, the holder finds the gate `<path>.gate` taken (the waiter
//      holds the gate until it holds the lock, files.hpp); without the gate,
//      the waiter's own try has come back refused;
//   3. the holder releases and asks again at once, before the waiter's next
//      try;
//   4. whoever holds the lock next takes the next number of `order`.
// With the gate the holder waits at it, so the waiter is next every round,
// and the holder has its own turn after. Without it (the negative control:
// the try loop FileLock was, file_backend's open_lock and try_lock) the
// holder's second ask comes first every round: a lost turn, each time.

constexpr int turns_rounds = 8;
constexpr Duration turns_timeout = Duration::seconds(30);

struct Turns final {
    std::string name;
    std::string gate_name;
    const Path* lock_path = nullptr;
    bool gated = true;
    // Each side's step in the round, set when it is done (round * 8 + step).
    std::atomic<int> holder_step{0};
    std::atomic<int> waiter_step{0};
    std::atomic<int> order{0};
    // The order numbers of the round's holds: the waiter's, the holder's
    // second.
    std::atomic<int> waiter_hold{0};
    std::atomic<int> holder_again{0};
    std::atomic<bool> stalled{false};
};

constexpr int step_of(const int round, const int step) { return round * 8 + step; }

// Waits, polling, until `value` reaches `wanted`; false (and the run marked
// stalled) past turns_timeout, so a broken lock fails the case instead of
// hanging it.
bool reach(Turns& turns, const std::atomic<int>& value, const int wanted) {
    const stxlib::IntervalTime began = stxlib::IntervalTime::now();
    while (value.load(std::memory_order_acquire) < wanted) {
        if (turns.stalled.load(std::memory_order_acquire)) return false;
        if (stxlib::IntervalTime::now().since(began) > turns_timeout) {
            turns.stalled.store(true, std::memory_order_release);
            return false;
        }
        stxlib::sleep_for(Duration::milliseconds(1));
    }
    return true;
}

// One try at the lock without the gate: the handle, held, or no_handle.
stxlib::i64 try_ungated(const std::string& name) {
    stxlib::i64 handle = stxlib::file_backend::no_handle;
    if (!stxlib::file_backend::open_lock(name.c_str(), handle).ok()) return stxlib::file_backend::no_handle;
    bool acquired = false;
    if (stxlib::file_backend::try_lock(handle, acquired).ok() && acquired) return handle;
    static_cast<void>(stxlib::file_backend::close(handle));
    return stxlib::file_backend::no_handle;
}

// Whether another holds the gate: one try at it, let go at once if had.
bool gate_taken(const std::string& gate_name) {
    const stxlib::i64 probe = try_ungated(gate_name);
    if (probe == stxlib::file_backend::no_handle) return true;
    static_cast<void>(stxlib::file_backend::close(probe));
    return false;
}

// A hold of the lock, gated (a FileLock) or not (a handle).
struct Hold final {
    FileLock gated{};
    stxlib::i64 handle = stxlib::file_backend::no_handle;

    bool held() const { return gated.held() || handle != stxlib::file_backend::no_handle; }

    void release() {
        gated.release();
        if (handle != stxlib::file_backend::no_handle) static_cast<void>(stxlib::file_backend::close(handle));
        handle = stxlib::file_backend::no_handle;
    }
};

// Takes the lock: through FileLock, waiting up to turns_timeout, or by one
// try without the gate, which the schedule makes certain to succeed.
void take(const Turns& turns, Hold& hold) {
    if (turns.gated) {
        OperationResult<FileLock> acquired = FileLock::acquire(*turns.lock_path, turns_timeout);
        if (acquired.succeeded()) hold.gated = static_cast<OperationResult<FileLock>&&>(acquired).take_value();
    } else {
        hold.handle = try_ungated(turns.name);
    }
}

// The holder's rounds (steps 1, 3, 5 of each).
void hold_and_ask_again(const stxlib::StopSignal&, void* const address) noexcept {
    Turns& turns = *static_cast<Turns*>(address);
    for (int round = 1; round <= turns_rounds; ++round) {
        Hold hold{};
        take(turns, hold);
        if (!hold.held()) {
            turns.stalled.store(true, std::memory_order_release);
            return;
        }
        turns.holder_step.store(step_of(round, 1), std::memory_order_release);
        // The waiter is waiting: at the gate, or refused once.
        if (turns.gated) {
            const stxlib::IntervalTime began = stxlib::IntervalTime::now();
            while (!gate_taken(turns.gate_name)) {
                if (turns.stalled.load(std::memory_order_acquire) ||
                    stxlib::IntervalTime::now().since(began) > turns_timeout) {
                    turns.stalled.store(true, std::memory_order_release);
                    hold.release();
                    return;
                }
                stxlib::sleep_for(Duration::milliseconds(1));
            }
        } else if (!reach(turns, turns.waiter_step, step_of(round, 2))) {
            hold.release();
            return;
        }
        // Release and ask again at once.
        hold.release();
        Hold again{};
        take(turns, again);
        if (!again.held()) {
            turns.stalled.store(true, std::memory_order_release);
            return;
        }
        turns.holder_again.store(turns.order.fetch_add(1, std::memory_order_acq_rel) + 1, std::memory_order_release);
        turns.holder_step.store(step_of(round, 3), std::memory_order_release);
        // Ungated, the waiter tries once more while this side holds it (the
        // lost turn), then this side lets it go.
        if (!turns.gated && !reach(turns, turns.waiter_step, step_of(round, 4))) {
            again.release();
            return;
        }
        again.release();
        turns.holder_step.store(step_of(round, 5), std::memory_order_release);
        if (!reach(turns, turns.waiter_step, step_of(round, 6))) return;
    }
}

struct TurnsSeen final {
    int rounds = 0;
    int waiter_first = 0;
    int holder_first = 0;
    bool stalled = false;
};

TurnsSeen run_turns(const Path& lock_path, const bool gated) {
    TurnsSeen seen{};
    Turns turns{};
    turns.lock_path = &lock_path;
    const stxlib::PathText text = lock_path.text();
    turns.name.assign(text.data(), text.count());
    turns.gate_name = turns.name + ".gate";
    turns.gated = gated;
    OperationResult<stxlib::Thread> started = stxlib::Thread::start(hold_and_ask_again, &turns);
    CHECK(started.succeeded());
    if (started.failed()) return seen;
    stxlib::Thread holder = static_cast<OperationResult<stxlib::Thread>&&>(started).take_value();
    for (int round = 1; round <= turns_rounds; ++round) {
        if (!reach(turns, turns.holder_step, step_of(round, 1))) break;
        Hold hold{};
        if (gated) {
            // Blocks at the lock, holding the gate, until the holder lets go.
            take(turns, hold);
        } else {
            // Refused once while the holder holds it (step 2), and once more
            // after its second ask (step 4); then had.
            CHECK(try_ungated(turns.name) == stxlib::file_backend::no_handle);
            turns.waiter_step.store(step_of(round, 2), std::memory_order_release);
            if (!reach(turns, turns.holder_step, step_of(round, 3))) break;
            const stxlib::i64 refused = try_ungated(turns.name);
            if (refused != stxlib::file_backend::no_handle) static_cast<void>(stxlib::file_backend::close(refused));
            turns.waiter_step.store(step_of(round, 4), std::memory_order_release);
            if (!reach(turns, turns.holder_step, step_of(round, 5))) break;
            take(turns, hold);
        }
        if (!hold.held()) {
            turns.stalled.store(true, std::memory_order_release);
            break;
        }
        turns.waiter_hold.store(turns.order.fetch_add(1, std::memory_order_acq_rel) + 1, std::memory_order_release);
        hold.release();
        if (!reach(turns, turns.holder_step, step_of(round, 5))) break;
        seen.rounds += 1;
        if (turns.waiter_hold.load() < turns.holder_again.load()) {
            seen.waiter_first += 1;
        } else {
            seen.holder_first += 1;
        }
        turns.waiter_step.store(step_of(round, 6), std::memory_order_release);
    }
    turns.stalled.store(turns.stalled.load() || seen.rounds < turns_rounds, std::memory_order_release);
    static_cast<void>(holder.join());
    seen.stalled = turns.stalled.load();
    return seen;
}

void print_turns(const char* const which, const TurnsSeen& seen) {
    std::printf("file_lock_takes_turns: %s: %d rounds of %d, the waiter next in %d, the holder's second ask first "
                "in %d%s\n",
                which, seen.rounds, turns_rounds, seen.waiter_first, seen.holder_first,
                seen.stalled ? ", stalled" : "");
}

// The class: a lock a holder releases and asks for again at once still
// gives the waiter its turn, and the holder its own after. The control,
// the same schedule on the lock without its gate, loses the turn in every
// round.
void file_lock_takes_turns() {
    Scratch scratch("turns");
    const Path lock_path = under(scratch.root, ".lock");
    const TurnsSeen gated = run_turns(lock_path, true);
    print_turns("gated", gated);
    CHECK(!gated.stalled);
    CHECK(gated.rounds == turns_rounds);
    CHECK(gated.waiter_first == turns_rounds);
    CHECK(exists(under(scratch.root, ".lock.gate")));

    const Path control_path = under(scratch.root, "control.lock");
    const TurnsSeen ungated = run_turns(control_path, false);
    print_turns("control without the gate", ungated);
    CHECK(!ungated.stalled);
    CHECK(ungated.rounds == turns_rounds);
    CHECK(ungated.holder_first == turns_rounds);
}

// Each child saves its key race_rounds times, back to back with no pause:
// FileLock's gate (files.hpp) makes the two take turns, so every save but
// the first of each child follows one of the other's and merges it. The
// race is judged by turns, not by time. After each round a child writes
// how many rounds it has done to `<key>.rounds` beside the store, and
// around a save that came back busy (the other held the lock past
// lock_timeout_milliseconds) it reads the other's count: a waiter at the
// gate is next, so the other finishes at most turns_rounds_bound rounds
// during one busy save, and more is starvation (race_starved). A save is durable (two
// flushes), and a loaded disk has taken 12 s over one (w9, 2026-12-28): a
// child that reaches race_limit with every busy save inside its turns has
// shown no fault, only a slow disk, and the run is inconclusive (77, a
// skip). A child decides that early: once its rounds so far, at their
// pace, cannot finish the rest inside race_limit, it ends out of time at
// once, after a round and after each busy save (the round under way
// counted at least as long as it has taken). Either way the store must hold each child's last saved round: a
// lost save fails whatever the time. The parent waits until race_wait
// after the children's start, then kills those left; and once one child
// has ended inconclusive (out of time, or killed), it kills the other at
// once instead of waiting it out, so an inconclusive run is skipped in
// seconds, not a minute. The case is a part of its own (CMakeLists.txt).
constexpr int race_rounds = 8;
constexpr Duration race_limit = Duration::seconds(24);
constexpr Duration race_wait = Duration::seconds(28);

// The child's exit codes, which the parent names.
constexpr int race_done = 0;
constexpr int race_bad_directory = 2;
constexpr int race_no_schema = 3;
constexpr int race_no_keys = 4;
constexpr int race_no_store = 5;
constexpr int race_set_failed = 6;
constexpr int race_out_of_time = 7;
constexpr int race_conflict = 8;
constexpr int race_save_failed = 9;
constexpr int race_starved = 10;
constexpr int race_no_count = 11;

const char* race_exit_meaning(const int code) {
    switch (code) {
    case race_done: return "done";
    case race_bad_directory: return "the directory did not parse";
    case race_no_schema: return "no schema";
    case race_no_keys: return "the schema refused its keys";
    case race_no_store: return "the store did not open";
    case race_set_failed: return "set_integer failed";
    case race_out_of_time: return "out of time, every busy save inside its turns: a slow disk, inconclusive";
    case race_conflict: return "a conflict: a save found its own key changed";
    case race_save_failed: return "a save failed other than busy";
    case race_starved: return "starved: the other child finished more than its turns during one busy save";
    case race_no_count: return "its round count could not be written";
    default: return "not a race exit";
    }
}

// What the child did, said on its stderr when it fails: its rounds, its
// saves and how many came back busy, the most rounds the other finished
// during one busy save, and the slowest save.
struct RaceAccount final {
    int rounds = 0;
    int saves = 0;
    int busy = 0;
    int most_other_rounds = 0;
    stxlib::i64 slowest_save_milliseconds = 0;
};

int race_end(const char* const key, const int code, const RaceAccount& account, const stxlib::IntervalTime began) {
    if (code != race_done) {
        std::fprintf(stderr,
                     "race child %s: exit %d (%s) after %d of %d rounds, %d saves (%d busy), the other finished at "
                     "most %d rounds in one busy save, slowest save %lld ms, %lld ms in all\n",
                     key, code, race_exit_meaning(code), account.rounds, race_rounds, account.saves, account.busy,
                     account.most_other_rounds, static_cast<long long>(account.slowest_save_milliseconds),
                     static_cast<long long>(stxlib::IntervalTime::now().since(began).count_nanoseconds() / 1000000));
    }
    return code;
}

constexpr int turns_rounds_bound = 2;

Path rounds_file(const Path& directory, const std::string& key) { return under(directory, key + ".rounds"); }

// The rounds the child for `key` has written as done; 0 before its first.
int rounds_done(const Path& directory, const std::string& key) {
    const std::string text = read_text(rounds_file(directory, key));
    int result = 0;
    for (const char each : text) {
        if (each < '0' || each > '9') break;
        result = result * 10 + (each - '0');
    }
    return result;
}

// The child's part of the race: opens the store in `directory` and saves
// its own key `key` race_rounds times, retrying a busy save.
int race_child(const char* const directory, const char* const key) {
    const stxlib::IntervalTime began = stxlib::IntervalTime::now();
    RaceAccount account{};
    OperationResult<Path> root = Path::parse(view_of(directory));
    if (root.failed()) return race_end(key, race_bad_directory, account, began);
    const std::string own(key);
    const std::string other = own == "first" ? std::string("second") : std::string("first");
    OperationResult<Schema> made = Schema::create("race", 1);
    if (made.failed()) return race_end(key, race_no_schema, account, began);
    Schema schema = static_cast<OperationResult<Schema>&&>(made).take_value();
    if (schema.add_integer("first", 0, 1000, 0).failed() || schema.add_integer("second", 0, 1000, 0).failed()) {
        return race_end(key, race_no_keys, account, began);
    }
    OperationResult<Store> opened = Store::open_in(*root.value(), schema);
    if (opened.failed()) return race_end(key, race_no_store, account, began);
    Store store = static_cast<OperationResult<Store>&&>(opened).take_value();
    for (int round = 1; round <= race_rounds; ++round) {
        if (store.set_integer(view_of(key), round).failed()) return race_end(key, race_set_failed, account, began);
        const stxlib::i64 round_began = stxlib::IntervalTime::now().since(began).count_nanoseconds();
        bool done = false;
        while (!done && !(race_limit < stxlib::IntervalTime::now().since(began))) {
            const int other_before = rounds_done(*root.value(), other);
            const stxlib::IntervalTime tried = stxlib::IntervalTime::now();
            const OperationResult<SaveOutcome> outcome = store.save();
            const stxlib::i64 took = stxlib::IntervalTime::now().since(tried).count_nanoseconds() / 1000000;
            account.saves += 1;
            done = outcome.succeeded();
            if (done && took > account.slowest_save_milliseconds) account.slowest_save_milliseconds = took;
            if (!done && kind_of(outcome) != ErrorKind::limit_exceeded) {
                return race_end(key, race_save_failed, account, began);
            }
            if (!done) {
                account.busy += 1;
                const int other_during = rounds_done(*root.value(), other) - other_before;
                if (other_during > account.most_other_rounds) account.most_other_rounds = other_during;
                if (other_during > turns_rounds_bound) return race_end(key, race_starved, account, began);
                // The same decision as after a round, made on a busy save
                // too: this round so far, or the rounds done at their pace
                // when slower, for it and every round left, past
                // race_limit is inconclusive now. A round that never
                // completed used to spin here until race_limit (a skip
                // after 26 s, w11 2026-12-28).
                const stxlib::i64 spent = stxlib::IntervalTime::now().since(began).count_nanoseconds();
                const stxlib::i64 this_round = spent - round_began;
                const stxlib::i64 pace = round > 1 ? round_began / (round - 1) : 0;
                const stxlib::i64 per_round = this_round > pace ? this_round : pace;
                const stxlib::i64 projected = round_began + per_round * (race_rounds - round + 1);
                if (projected > race_limit.count_nanoseconds()) return race_end(key, race_out_of_time, account, began);
            }
        }
        if (!done) return race_end(key, race_out_of_time, account, began);
        if (store.conflict_count() != 0) return race_end(key, race_conflict, account, began);
        account.rounds = round;
        if (!write_text(rounds_file(*root.value(), own), std::to_string(round))) {
            return race_end(key, race_no_count, account, began);
        }
        // The rest at this pace past race_limit: inconclusive now, not at
        // the limit (the turns were judged on every busy save so far).
        const stxlib::i64 spent = stxlib::IntervalTime::now().since(began).count_nanoseconds();
        const stxlib::i64 projected = spent + spent / round * (race_rounds - round);
        if (round < race_rounds && projected > race_limit.count_nanoseconds()) {
            return race_end(key, race_out_of_time, account, began);
        }
    }
    return race_end(key, race_done, account, began);
}

// ctest's skip code (SKIP_RETURN_CODE in CMakeLists.txt, every shard): a
// case that could not reach a verdict says "skipped:" and the program
// returns it when nothing failed.
constexpr int skip_return_code = 77;
bool settings_inconclusive = false;

std::string self_program() {
    OperationResult<Path> self = stxlib::current_executable();
    CHECK(self.succeeded());
    if (self.failed()) return std::string();
    const stxlib::PathText text = (*self.value()).text();
    std::string result(text.data(), text.count());
    return result;
}

void two_processes() {
    Scratch scratch("race");
    const std::string program = self_program();
    const stxlib::PathText root_text = scratch.root.text();
    const std::string root(root_text.data(), root_text.count());
    const std::string keys[] = {"first", "second"};
    std::vector<stxlib::Child> children;
    for (const std::string& key : keys) {
        const std::string words[] = {"race", root, key};
        std::vector<stxlib::PathText> views;
        for (const std::string& word : words) views.push_back(view_of(word));
        const stxlib::ChildRequest request{.program = view_of(program),
                                           .arguments = stxlib::View<stxlib::PathText>(views.data(), views.size())};
        OperationResult<stxlib::Child> started = stxlib::Child::start(request);
        CHECK(started.succeeded());
        if (started.succeeded()) children.push_back(static_cast<OperationResult<stxlib::Child>&&>(started).take_value());
    }
    // A child ends done (0), out of time (a slow disk: inconclusive), or
    // killed past race_wait (as slow); any other end fails.
    bool out_of_time = false;
    bool killed[2] = {false, false};
    const stxlib::IntervalTime started_children = stxlib::IntervalTime::now();
    for (usize index = 0; index < children.size(); ++index) {
        // One deadline for both: race_wait from their start; none once the
        // other has ended inconclusive (the verdict is a skip already).
        const stxlib::i64 remaining = race_wait.count_nanoseconds() -
                                      stxlib::IntervalTime::now().since(started_children).count_nanoseconds();
        const Duration left = Duration::nanoseconds(out_of_time || remaining < 0 ? 0 : remaining);
        OperationResult<stxlib::ChildEnd> first = children[index].wait(left);
        const bool ran_past = first.failed() && code_of(first) == HostCode::timed_out;
        if (ran_past) {
            std::fprintf(stderr, "two_processes: the child for key %s %s, killed\n", keys[index].c_str(),
                         out_of_time ? "was left when the other ended inconclusive" : "ran past race_wait");
            killed[index] = true;
            CHECK(children[index].kill().succeeded());
        }
        // An OperationResult is not assigned: the end is the second wait's
        // after a kill, else the first's, moved.
        OperationResult<stxlib::ChildEnd> end = ran_past ? children[index].wait(race_wait)
                                                         : static_cast<OperationResult<stxlib::ChildEnd>&&>(first);
        CHECK(end.succeeded());
        if (end.failed()) continue;
        const stxlib::u32* const status = (*end.value()).exit_status();
        if (status == nullptr && !killed[index]) {
            std::fprintf(stderr, "two_processes: the child for key %s was ended by a signal\n", keys[index].c_str());
        } else if (status != nullptr && *status != 0) {
            const int code = static_cast<int>(*status);
            std::fprintf(stderr, "two_processes: the child for key %s exited %d (%s)\n", keys[index].c_str(), code,
                         race_exit_meaning(code));
        }
        const bool slow = killed[index] || (status != nullptr && static_cast<int>(*status) == race_out_of_time);
        if (slow) out_of_time = true;
        CHECK(slow || (status != nullptr && *status == 0));
    }
    OperationResult<Schema> made = Schema::create("race", 1);
    CHECK(made.succeeded());
    Schema schema = static_cast<OperationResult<Schema>&&>(made).take_value();
    CHECK(schema.add_integer("first", 0, 1000, 0).succeeded());
    CHECK(schema.add_integer("second", 0, 1000, 0).succeeded());
    Store reader = open_store(scratch.root, schema);
    // Each process changed only its own key: neither lost a save, finished
    // or not. The store holds each child's last round written as done; a
    // child killed between its save and that write saved one more.
    for (usize index = 0; index < 2; ++index) {
        const int done = rounds_done(scratch.root, keys[index]);
        const stxlib::i64 held = reader.integer(view_of(keys[index]));
        CHECK(held == done || (killed[index] && held == done + 1));
        if (!out_of_time) CHECK(done == race_rounds);
    }
    CHECK(reader.diagnostics().count() == 0);
    if (out_of_time) {
        std::printf("skipped: two_processes: a child ran out of time with every busy save inside its turns (a "
                    "slow disk); %d and %d of %d rounds, no save lost\n",
                    rounds_done(scratch.root, keys[0]), rounds_done(scratch.root, keys[1]), race_rounds);
        settings_inconclusive = true;
    }
}

} // namespace

// Opening while another holder has the lock: the lock in another process is
// the normal state of a store in use (its saves), so every open must read
// through it; only the recovery of a damaged file waits for the lock and,
// past lock_timeout_milliseconds, fails busy. This process's own FileLock
// stands in for the other process (flock and LockFileEx exclude per open
// file, as file_lock shows).
void open_while_locked() {
    Scratch scratch("held");
    const Schema schema = make_schema(1);
    const Path lock_path = under(scratch.root, ".lock");
    Path file{};
    {
        OperationResult<FileLock> held = FileLock::acquire(lock_path, Duration::milliseconds(0));
        CHECK(held.succeeded());
        Store store = open_store(scratch.root, schema);
        CHECK(store.load_state() == LoadState::fresh);
        file = store.file();
    }
    {
        Store store = open_store(scratch.root, schema);
        CHECK(store.set_integer("font.size", 20).succeeded());
        CHECK(saved(store));
    }
    {
        OperationResult<FileLock> held = FileLock::acquire(lock_path, Duration::milliseconds(0));
        CHECK(held.succeeded());
        Store store = open_store(scratch.root, schema);
        CHECK(store.load_state() == LoadState::loaded);
        CHECK(store.integer("font.size") == 20);
        CHECK(store.diagnostics().count() == 0);
    }
    // A damaged file is recovered under the lock: held throughout, busy.
    const std::string text = read_text(file);
    CHECK(write_text(file, text.substr(0, text.size() / 2)));
    {
        OperationResult<FileLock> held = FileLock::acquire(lock_path, Duration::milliseconds(0));
        CHECK(held.succeeded());
        const OperationResult<Store> refused = Store::open_in(scratch.root, schema);
        CHECK(kind_of(refused) == ErrorKind::limit_exceeded);
        CHECK(code_of(refused) == HostCode::busy);
    }
    Store store = open_store(scratch.root, schema);
    CHECK(store.load_state() == LoadState::recovered || store.load_state() == LoadState::reset);
}

int main(const int argument_count, char** const arguments) {
    if (argument_count == 4 && std::strcmp(arguments[1], "race") == 0) return race_child(arguments[2], arguments[3]);
    // `--shard K/N` (tests/shard.hpp, cases dealt): each check is a case.
    if (!stxlib_tests::take_case_shard(argument_count, arguments)) {
        std::fprintf(stderr, "usage: settings_tests [--shard K/N]\n");
        return 2;
    }
    if (stxlib_tests::next_case()) schema_refusals();
    if (stxlib_tests::next_case()) round_trip();
    if (stxlib_tests::next_case()) unknown_keys_and_hand_edits();
    if (stxlib_tests::next_case()) default_elision();
    if (stxlib_tests::next_case()) retired_keys();
    if (stxlib_tests::next_case()) damage_and_recovery();
    if (stxlib_tests::next_case()) migration_and_versions();
    if (stxlib_tests::next_case()) two_stores_merge();
    if (stxlib_tests::next_case()) two_stores_conflict();
    if (stxlib_tests::next_case()) two_stores_finish();
    if (stxlib_tests::next_case()) file_lock();
    if (stxlib_tests::next_case()) open_while_locked();
    if (stxlib_tests::next_case()) two_processes();
    if (stxlib_tests::next_case()) file_lock_takes_turns();
    stxlib_tests::case_report("settings_tests");
    const int status = stxlib_tests::finish("settings_tests");
    if (status == 0 && settings_inconclusive) return skip_return_code;
    return status;
}
