// The D-Bus transport (include/stxlib/dbus_connection.hpp): server
// addresses ("Server Addresses" in the D-Bus Specification 0.43) and a
// Connection's bytes over an io::Loop stream.

#include "stxlib/dbus_connection.hpp"
#include "stxlib/environment.hpp"
#include "stxlib/text.hpp"

namespace stxlib::dbus {

namespace {

using detail::TextViewAccess;

// The entries open() tries, at most.
constexpr usize maximum_addresses = 8;
// The smallest send open() and attach() accept.
constexpr usize minimum_chunk = 64;

[[nodiscard]] int hex_digit(const char value) noexcept {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

[[nodiscard]] bool same_text(const char* const text, const usize count, const TextView word) noexcept {
    if (count != word.count()) return false;
    const bool same = __builtin_memcmp(text, word.data(), count) == 0;
    return same;
}

// Undoes %xx escapes of [text, text + count) into `out`. False for a bad
// escape or a value that does not fit (with room for the abstract NUL).
[[nodiscard]] bool unescape(const char* const text, const usize count, BusAddress& out) noexcept {
    usize written = out.count;
    for (usize index = 0; index < count; ++index) {
        char value = text[index];
        if (value == '%') {
            if (index + 2U >= count) return false;
            const int high = hex_digit(text[index + 1U]);
            const int low = hex_digit(text[index + 2U]);
            if (high < 0 || low < 0) return false;
            value = static_cast<char>(high * 16 + low);
            index += 2U;
        }
        if (value == 0) return false;
        if (written + 1U >= BusAddress::capacity) return false;
        out.bytes[written] = value;
        ++written;
    }
    out.count = written;
    return true;
}

// One entry ("unix:path=...,guid=..."): false when malformed; `usable`
// false for a transport or key we do not connect with.
[[nodiscard]] bool parse_entry(const char* const text, const usize count, BusAddress& out, bool& usable) noexcept {
    usable = false;
    usize colon = 0;
    while (colon < count && text[colon] != ':') ++colon;
    if (colon == count || colon == 0) return false;
    const bool unix_transport = same_text(text, colon, "unix");
    usize position = colon + 1U;
    bool found = false;
    BusAddress entry{};
    while (position < count) {
        usize pair_end = position;
        while (pair_end < count && text[pair_end] != ',') ++pair_end;
        usize equals = position;
        while (equals < pair_end && text[equals] != '=') ++equals;
        if (equals == pair_end || equals == position) return false;
        const char* const key = text + position;
        const usize key_count = equals - position;
        const char* const value = text + equals + 1U;
        const usize value_count = pair_end - equals - 1U;
        if (unix_transport && (same_text(key, key_count, "path") || same_text(key, key_count, "abstract"))) {
            if (found) return false;
            const bool abstract_name = same_text(key, key_count, "abstract");
            entry = BusAddress{};
            entry.abstract_name = abstract_name;
            if (abstract_name) {
                entry.bytes[0] = 0;
                entry.count = 1;
            }
            if (!unescape(value, value_count, entry)) return false;
            if (entry.count == (abstract_name ? 1U : 0U)) return false;
            found = true;
        } else {
            // Other keys (guid, and a server's dir, tmpdir and runtime)
            // only need a well-formed value.
            if (value_count >= BusAddress::capacity * 4U) return false;
            for (usize index = 0; index < value_count; ++index) {
                if (value[index] == '%') {
                    if (index + 2U >= value_count) return false;
                    if (hex_digit(value[index + 1U]) < 0 || hex_digit(value[index + 2U]) < 0) return false;
                    index += 2U;
                }
            }
        }
        position = pair_end + 1U;
    }
    if (unix_transport && found) {
        out = entry;
        usable = true;
    }
    return true;
}

} // namespace

TextView BusAddress::name() const& noexcept {
    // An abstract name's leading NUL is valid UTF-8 (U+0000), as is every
    // byte below 0x80; unescaped bytes above it were checked by the
    // parser's caller through validate_utf8.
    const TextView result = TextViewAccess::adopt_validated_prefix(bytes, count);
    return result;
}

OperationResult<usize> parse_bus_address_t::operator()(const TextView address,
                                                         const MutableView<BusAddress> out) const noexcept {
    const Operation operation = "stxlib.dbus.parse_bus_address";
    const char* const text = address.data();
    const usize count = address.count();
    usize found = 0;
    usize start = 0;
    while (start <= count) {
        usize stop = start;
        while (stop < count && text[stop] != ';') ++stop;
        if (stop > start) {
            BusAddress entry{};
            bool usable = false;
            if (!parse_entry(text + start, stop - start, entry, usable)) {
                return OperationResult<usize>::failure(ErrorRecord::make(ErrorKind::invalid_argument, operation));
            }
            // Escapes may make bytes that are not UTF-8: such a name is
            // refused like a malformed one.
            const usize skip = entry.abstract_name ? 1U : 0U;
            const OperationResult<TextView> valid =
                validate_utf8(View<char>(entry.bytes).data() + skip, entry.count - skip);
            if (usable && valid.failed()) {
                return OperationResult<usize>::failure(ErrorRecord::make(ErrorKind::invalid_argument, operation));
            }
            if (usable && found < out.count()) {
                out[found] = entry;
                ++found;
            }
        }
        start = stop + 1U;
    }
    return OperationResult<usize>::success(found);
}

OperationResult<Utf8String> session_bus_address_t::operator()() const noexcept {
    OperationResult<Utf8String> named = read_variable("DBUS_SESSION_BUS_ADDRESS", maximum_environment_bytes);
    if (named.succeeded() && !(*named.value()).view().empty()) return named;
    OperationResult<Utf8String> runtime = read_variable("XDG_RUNTIME_DIR", BusAddress::capacity);
    if (runtime.failed() || (*runtime.value()).view().empty()) {
        return OperationResult<Utf8String>::failure(
            ErrorRecord::make(ErrorKind::not_found, "stxlib.dbus.session_bus_address"));
    }
    Vector<char> joined{};
    const char prefix[] = "unix:path=";
    const char suffix[] = "/bus";
    const TextView directory = (*runtime.value()).view();
    OperationStatus built = joined.append_copies(View<char>(prefix, sizeof prefix - 1U));
    if (built.succeeded()) built = joined.append_copies(View<char>(directory.data(), directory.count()));
    if (built.succeeded()) built = joined.append_copies(View<char>(suffix, sizeof suffix - 1U));
    if (built.failed()) return OperationResult<Utf8String>::failure(*built.error());
    const OperationResult<TextView> text = validate_utf8(joined.view().data(), joined.count());
    if (text.failed()) return OperationResult<Utf8String>::failure(*text.error());
    OperationResult<Utf8String> result = Utf8String::copy_of(*text.value());
    return result;
}

// ---- Bus --------------------------------------------------------------------

io::StreamOptions Bus::stream_options() noexcept {
    io::StreamOptions options{};
    options.framing = io::Framing::bytes;
    options.delivery = io::Delivery::in_place;
    options.directions = io::Directions::both;
    options.close_on_peer_end = true;
    return options;
}

io::StreamEvents Bus::stream_events() noexcept {
    io::StreamEvents events{};
    events.context = this;
    events.message = &Bus::on_message;
    events.writable = &Bus::on_writable;
    events.ended = &Bus::on_ended;
    return events;
}

Bus::~Bus() { close(); }

OperationStatus Bus::open(io::Loop& loop, const TextView address, const ConnectionRole role,
                          const ConnectionEvents& events, const usize send_chunk) noexcept {
    const Operation operation = "stxlib.dbus.bus.open";
    close();
    BusAddress entries[maximum_addresses]{};
    const OperationResult<usize> parsed = parse_bus_address(address, MutableView<BusAddress>(entries));
    if (parsed.failed()) return parsed.status();
    bool refused = false;
    for (usize index = 0; index < *parsed.value(); ++index) {
        const OperationResult<io::StreamId> connected =
            loop.connect_local(View<BusAddress>(entries)[index].name(), stream_options(), stream_events());
        if (connected.succeeded()) {
            attach(loop, *connected.value(), role, events, send_chunk);
            return OperationStatus::success();
        }
        const ErrorRecord* const record = connected.error();
        if (record != nullptr && (*record).kind() == ErrorKind::permission_denied) refused = true;
    }
    const ErrorKind kind = refused ? ErrorKind::permission_denied : ErrorKind::not_found;
    return OperationStatus::failure(ErrorRecord::make(kind, operation));
}

void Bus::attach(io::Loop& loop, const io::StreamId stream, const ConnectionRole role,
                 const ConnectionEvents& events, const usize send_chunk) noexcept {
    loop_ = &loop;
    stream_ = stream;
    chunk_ = send_chunk < minimum_chunk ? minimum_chunk : send_chunk;
    connection_.begin(role, events);
    flush();
}

void Bus::close() noexcept {
    if (loop_ == nullptr) return;
    io::Loop& loop = *loop_;
    loop_ = nullptr;
    static_cast<void>(loop.close(stream_, io::CloseMode::discard));
    connection_.closed();
}

void Bus::flush() noexcept {
    while (loop_ != nullptr) {
        const View<Byte> waiting = connection_.outgoing();
        if (waiting.empty()) return;
        const usize count = waiting.count() < chunk_ ? waiting.count() : chunk_;
        const io::SendResult sent = (*loop_).send(stream_, waiting.first(count));
        if (sent == io::SendResult::accepted) {
            connection_.sent(count);
            continue;
        }
        if (sent == io::SendResult::refused_oversized && chunk_ > minimum_chunk) {
            // The loop's lanes hold less than the chunk: smaller sends.
            chunk_ /= 2U;
            continue;
        }
        // would_block: the writable event resumes; closed or stale: the
        // ended event follows.
        return;
    }
}

io::Take Bus::on_message(void* const context, const io::Message& message) noexcept {
    Bus& bus = *static_cast<Bus*>(context);
    if (bus.loop_ == nullptr || message.grant.stream.slot != bus.stream_.slot ||
        message.grant.stream.generation != bus.stream_.generation) {
        return io::Take::taken;
    }
    const bool going = bus.connection_.receive(message.bytes);
    bus.flush();
    if (!going) bus.close();
    return io::Take::taken;
}

void Bus::on_writable(void* const context, const io::StreamId stream) noexcept {
    Bus& bus = *static_cast<Bus*>(context);
    if (stream.slot != bus.stream_.slot || stream.generation != bus.stream_.generation) return;
    bus.flush();
}

void Bus::on_ended(void* const context, const io::StreamId stream, const io::StreamEnd& end) noexcept {
    static_cast<void>(end);
    Bus& bus = *static_cast<Bus*>(context);
    if (bus.loop_ == nullptr || stream.slot != bus.stream_.slot || stream.generation != bus.stream_.generation) {
        return;
    }
    bus.loop_ = nullptr;
    bus.connection_.closed();
}

OperationResult<u32> Bus::call(const CallTarget& target, const TextView signature, const View<Byte> body,
                               const ReplyHandler& handler, const u8 flags) noexcept {
    OperationResult<u32> made = connection_.call(target, signature, body, handler, flags);
    flush();
    return made;
}

void Bus::forget(const u32 serial) noexcept { connection_.forget(serial); }

OperationStatus Bus::emit(const TextView path, const TextView interface, const TextView member,
                          const TextView destination, const TextView signature, const View<Byte> body) noexcept {
    const OperationStatus made = connection_.emit(path, interface, member, destination, signature, body);
    flush();
    return made;
}

OperationStatus Bus::reply(const CallReturn& call, const TextView signature, const View<Byte> body) noexcept {
    const OperationStatus made = connection_.reply(call, signature, body);
    flush();
    return made;
}

OperationStatus Bus::reply_error(const CallReturn& call, const TextView error_name, const TextView message) noexcept {
    const OperationStatus made = connection_.reply_error(call, error_name, message);
    flush();
    return made;
}

OperationResult<u32> Bus::watch(const SignalRule& rule, const SignalHandler& handler) noexcept {
    OperationResult<u32> made = connection_.watch(rule, handler);
    flush();
    return made;
}

void Bus::unwatch(const u32 watch) noexcept {
    connection_.unwatch(watch);
    flush();
}

void Bus::serve_objects(const MethodHandler& handler) noexcept { connection_.serve_objects(handler); }

} // namespace stxlib::dbus
