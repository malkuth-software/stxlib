// The D-Bus conversation (include/stxlib/dbus_connection.hpp): SASL
// EXTERNAL, Hello, serials, replies, signals and calls to our objects, from
// the D-Bus Specification 0.43, "Authentication Protocol" and "Message Bus
// Specification".

#include "stxlib/dbus_connection.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/text.hpp"

namespace stxlib::dbus {

namespace {

using detail::TextViewAccess;

constexpr TextView bus_name = "org.freedesktop.DBus";
constexpr TextView bus_path = "/org/freedesktop/DBus";
constexpr TextView bus_interface = "org.freedesktop.DBus";
constexpr TextView peer_interface = "org.freedesktop.DBus.Peer";
constexpr TextView disconnected_error = "org.freedesktop.DBus.Error.Disconnected";
constexpr TextView unknown_object_error = "org.freedesktop.DBus.Error.UnknownObject";
constexpr TextView not_supported_error = "org.freedesktop.DBus.Error.NotSupported";
// A peer server's acceptance, with the GUID it announces (any 32 hex
// digits do for a test peer).
constexpr TextView server_accepts = "OK 6775692e666f726d732e737478646275";
// Received bytes compacted once this many have been taken.
constexpr usize compaction_bytes = 65536;

[[nodiscard]] bool starts_with(const TextView text, const TextView prefix) noexcept {
    if (text.count() < prefix.count()) return false;
    const bool same = __builtin_memcmp(text.data(), prefix.data(), prefix.count()) == 0;
    return same;
}

// The line is `word` alone or `word` and a space and more.
[[nodiscard]] bool is_command(const TextView line, const TextView word) noexcept {
    if (!starts_with(line, word)) return false;
    const bool alone = line.count() == word.count() || line.data()[word.count()] == ' ';
    return alone;
}

[[nodiscard]] bool same_text(const TextView text, const char* const bytes, const usize count) noexcept {
    if (text.count() != count) return false;
    const bool same = count == 0 || __builtin_memcmp(text.data(), bytes, count) == 0;
    return same;
}

// The same, against a bounded view of stored bytes (a watch's owner).
[[nodiscard]] bool same_text(const TextView text, const View<char> bytes) noexcept {
    return same_text(text, bytes.data(), bytes.count());
}

// Appends `value` to a match rule as a quoted value: a quote inside it is
// closed, escaped and reopened ('\''), as the specification asks.
[[nodiscard]] OperationStatus append_rule_value(Vector<char>& rule, const TextView key, const TextView value) noexcept {
    if (value.empty()) return OperationStatus::success();
    if (rule.count() != 0) {
        const OperationStatus comma = rule.push_copy(',');
        if (comma.failed()) return comma;
    }
    const OperationStatus named = rule.append_copies(View<char>(key.data(), key.count()));
    if (named.failed()) return named;
    const char open[2] = {'=', '\''};
    const OperationStatus opened = rule.append_copies(View<char>(open));
    if (opened.failed()) return opened;
    for (usize index = 0; index < value.count(); ++index) {
        const char character = value.data()[index];
        if (character == '\'') {
            const char escaped[4] = {'\'', '\\', '\'', '\''};
            const OperationStatus quoted = rule.append_copies(View<char>(escaped));
            if (quoted.failed()) return quoted;
            continue;
        }
        const OperationStatus copied = rule.push_copy(character);
        if (copied.failed()) return copied;
    }
    const OperationStatus closed = rule.push_copy('\'');
    return closed;
}

} // namespace

Reader Incoming::body() const noexcept {
    if (header == nullptr) return Reader{};
    const Reader result = body_reader(bytes, *header);
    return result;
}

CallReturn CallReturn::of(const MessageHeader& call) noexcept {
    CallReturn result{};
    result.serial = call.serial;
    result.reply_expected = (call.flags & message_flag::no_reply_expected) == 0U;
    const usize count = call.sender.count() <= maximum_name_bytes ? call.sender.count() : 0;
    for (usize index = 0; index < count; ++index) result.sender[index] = call.sender.data()[index];
    result.sender_count = count;
    return result;
}

TextView CallReturn::sender_name() const& noexcept {
    const TextView result = TextViewAccess::adopt_validated_prefix(sender, sender_count);
    return result;
}

TextView Connection::unique_name() const& noexcept {
    const TextView result = TextViewAccess::adopt_validated_prefix(unique_name_, unique_name_count_);
    return result;
}

void Connection::begin(const ConnectionRole role, const ConnectionEvents& events) noexcept {
    role_ = role;
    events_ = events;
    phase_ = ConnectionPhase::authenticating;
    end_ = ConnectionEnd::none;
    received_.clear();
    received_taken_ = 0;
    outgoing_.clear();
    outgoing_sent_ = 0;
    held_.clear();
    pending_.clear();
    unique_name_count_ = 0;
    server_saw_nul_ = false;
    if (role == ConnectionRole::server) return;
    // The credentials byte, then the mechanism with no initial response.
    const OperationStatus nul = outgoing_.push_copy(Byte{0});
    const OperationStatus auth = nul.succeeded() ? queue_line("AUTH EXTERNAL") : nul;
    if (auth.failed()) end(ConnectionEnd::overflow);
}

u32 Connection::next_serial() noexcept {
    if (serial_ == u32_max) return 0;
    ++serial_;
    return serial_;
}

OperationStatus Connection::queue_line(const TextView line) noexcept {
    const OperationStatus text = outgoing_.append_copies(View<Byte>(byte_view<const Byte>(line.data()), line.count()));
    if (text.failed()) return text;
    const Byte ending[2] = {'\r', '\n'};
    const OperationStatus ended = outgoing_.append_copies(View<Byte>(ending));
    return ended;
}

OperationStatus Connection::queue(const MessageFields& fields, const TextView signature, const View<Byte> body) noexcept {
    const Operation operation = "stxlib.dbus.connection.queue";
    if (phase_ == ConnectionPhase::ended || phase_ == ConnectionPhase::idle) {
        return OperationStatus::failure(ErrorRecord::make(ErrorKind::interrupted, operation));
    }
    const usize waiting = outgoing_.count() - outgoing_sent_ + held_.count();
    if (waiting + body.count() > maximum_outgoing_bytes) {
        return OperationStatus::failure(ErrorRecord::make(ErrorKind::limit_exceeded, operation));
    }
    // Before BEGIN nothing but the conversation may be sent.
    Vector<Byte>& target = phase_ == ConnectionPhase::authenticating ? held_ : outgoing_;
    const OperationStatus composed = compose_message(fields, signature, body, target);
    return composed;
}

OperationStatus Connection::send_hello() noexcept {
    const u32 serial = next_serial();
    MessageFields fields{};
    fields.type = MessageType::method_call;
    fields.serial = serial;
    fields.destination = bus_name;
    fields.path = bus_path;
    fields.interface = bus_interface;
    fields.member = "Hello";
    const OperationStatus composed = compose_message(fields, TextView{}, View<Byte>{}, outgoing_);
    if (composed.failed()) return composed;
    Pending entry{};
    entry.serial = serial;
    entry.handler = ReplyHandler{this, &Connection::hello_replied};
    const OperationStatus kept = pending_.push(static_cast<Pending&&>(entry));
    return kept;
}

void Connection::release_held() noexcept {
    if (held_.empty()) return;
    const OperationStatus moved = outgoing_.append_copies(held_.view());
    held_.clear();
    if (moved.failed()) end(ConnectionEnd::overflow);
}

void Connection::hello_replied(void* const context, const Incoming& reply) noexcept {
    Connection& connection = *static_cast<Connection*>(context);
    if (connection.phase_ != ConnectionPhase::greeting) return;
    if ((*reply.header).type != MessageType::method_return) {
        connection.end(ConnectionEnd::rejected);
        return;
    }
    Reader body = reply.body();
    TextView name{};
    if (!body.string(name) || !is_valid_bus_name(name) || name.count() > maximum_name_bytes) {
        connection.end(ConnectionEnd::protocol_violation);
        return;
    }
    for (usize index = 0; index < name.count(); ++index) connection.unique_name_[index] = name.data()[index];
    connection.unique_name_count_ = name.count();
    connection.phase_ = ConnectionPhase::ready;
    if (connection.events_.ready != nullptr) connection.events_.ready(connection.events_.context, connection.unique_name());
}

void Connection::end(const ConnectionEnd reason) noexcept {
    if (phase_ == ConnectionPhase::ended) return;
    phase_ = ConnectionPhase::ended;
    end_ = reason;
    // Every call still waiting is answered, once, with Disconnected.
    Vector<Pending> waiting = static_cast<Vector<Pending>&&>(pending_);
    pending_ = Vector<Pending>();
    for (usize index = 0; index < waiting.count(); ++index) {
        const Pending& entry = waiting[index];
        if (entry.handler.replied == nullptr || entry.handler.context == this) continue;
        MessageHeader header{};
        header.type = MessageType::error;
        header.serial = 1;
        header.reply_serial = entry.serial;
        header.error_name = disconnected_error;
        const Incoming answer{&header, View<Byte>{}};
        entry.handler.replied(entry.handler.context, answer);
    }
    if (events_.ended != nullptr) events_.ended(events_.context, reason);
}

void Connection::closed() noexcept { end(ConnectionEnd::closed); }

View<Byte> Connection::outgoing() const& noexcept {
    const View<Byte> result = outgoing_.view().from(outgoing_sent_);
    return result;
}

void Connection::sent(const usize bytes) noexcept {
    const usize waiting = outgoing_.count() - outgoing_sent_;
    outgoing_sent_ += bytes < waiting ? bytes : waiting;
    if (outgoing_sent_ == outgoing_.count()) {
        outgoing_.clear();
        outgoing_sent_ = 0;
        return;
    }
    if (outgoing_sent_ >= compaction_bytes && outgoing_sent_ * 2U >= outgoing_.count()) {
        outgoing_.erase_range(0, outgoing_sent_);
        outgoing_sent_ = 0;
    }
}

bool Connection::receive(const View<Byte> bytes) noexcept {
    if (phase_ == ConnectionPhase::ended || phase_ == ConnectionPhase::idle) return false;
    // What is held unread is at most one message (and its line of
    // conversation): more is a peer that sends past every bound.
    if (received_.count() - received_taken_ + bytes.count() > maximum_message_bytes + header_prefix_bytes) {
        end(ConnectionEnd::protocol_violation);
        return false;
    }
    const OperationStatus kept = received_.append_copies(bytes);
    if (kept.failed()) {
        end(ConnectionEnd::overflow);
        return false;
    }
    if (phase_ == ConnectionPhase::authenticating && !take_lines()) return false;
    if (phase_ == ConnectionPhase::greeting || phase_ == ConnectionPhase::ready) {
        if (!take_messages()) return false;
    }
    if (received_taken_ == received_.count()) {
        received_.clear();
        received_taken_ = 0;
    } else if (received_taken_ >= compaction_bytes) {
        received_.erase_range(0, received_taken_);
        received_taken_ = 0;
    }
    return phase_ != ConnectionPhase::ended;
}

bool Connection::take_lines() noexcept {
    while (phase_ == ConnectionPhase::authenticating) {
        const View<Byte> waiting = received_.view().from(received_taken_);
        if (waiting.empty()) return true;
        if (role_ == ConnectionRole::server && !server_saw_nul_) {
            if (waiting[0] != 0) {
                end(ConnectionEnd::protocol_violation);
                return false;
            }
            server_saw_nul_ = true;
            ++received_taken_;
            continue;
        }
        usize line_end = 0;
        bool found = false;
        for (usize index = 0; index + 1U < waiting.count(); ++index) {
            if (waiting[index] == '\r' && waiting[index + 1U] == '\n') {
                line_end = index;
                found = true;
                break;
            }
        }
        if (!found) {
            if (waiting.count() > maximum_auth_line_bytes) {
                end(ConnectionEnd::protocol_violation);
                return false;
            }
            return true;
        }
        const OperationResult<TextView> line = validate_utf8(byte_view<const char>(waiting.data()), line_end);
        received_taken_ += line_end + 2U;
        if (line.failed()) {
            end(ConnectionEnd::protocol_violation);
            return false;
        }
        const bool taken = role_ == ConnectionRole::server ? server_line(*line.value()) : client_line(*line.value());
        if (!taken) return false;
    }
    return true;
}

bool Connection::client_line(const TextView line) noexcept {
    if (is_command(line, "DATA")) {
        // The server's challenge for EXTERNAL: an empty answer asks it to
        // use the socket's credentials.
        const OperationStatus answered = queue_line("DATA");
        if (answered.failed()) end(ConnectionEnd::overflow);
        return answered.succeeded();
    }
    if (is_command(line, "OK")) {
        const OperationStatus begun = queue_line("BEGIN");
        if (begun.failed()) {
            end(ConnectionEnd::overflow);
            return false;
        }
        if (role_ == ConnectionRole::bus_client) {
            phase_ = ConnectionPhase::greeting;
            const OperationStatus greeted = send_hello();
            if (greeted.failed()) {
                end(ConnectionEnd::overflow);
                return false;
            }
            release_held();
            return phase_ != ConnectionPhase::ended;
        }
        phase_ = ConnectionPhase::ready;
        release_held();
        if (phase_ == ConnectionPhase::ended) return false;
        if (events_.ready != nullptr) events_.ready(events_.context, TextView{});
        return phase_ != ConnectionPhase::ended;
    }
    if (is_command(line, "REJECTED") || is_command(line, "ERROR")) {
        end(ConnectionEnd::rejected);
        return false;
    }
    end(ConnectionEnd::protocol_violation);
    return false;
}

bool Connection::server_line(const TextView line) noexcept {
    OperationStatus answered = OperationStatus::success();
    if (is_command(line, "AUTH")) {
        if (same_text(line, "AUTH EXTERNAL", 13)) {
            answered = queue_line("DATA");
        } else if (starts_with(line, "AUTH EXTERNAL ")) {
            answered = queue_line(server_accepts);
        } else {
            answered = queue_line("REJECTED EXTERNAL");
        }
    } else if (is_command(line, "DATA")) {
        answered = queue_line(server_accepts);
    } else if (same_text(line, "BEGIN", 5)) {
        phase_ = ConnectionPhase::ready;
        release_held();
        if (phase_ == ConnectionPhase::ended) return false;
        if (events_.ready != nullptr) events_.ready(events_.context, TextView{});
        return phase_ != ConnectionPhase::ended;
    } else if (is_command(line, "CANCEL")) {
        answered = queue_line("REJECTED EXTERNAL");
    } else {
        answered = queue_line("ERROR");
    }
    if (answered.failed()) {
        end(ConnectionEnd::overflow);
        return false;
    }
    return true;
}

bool Connection::take_messages() noexcept {
    while (phase_ == ConnectionPhase::greeting || phase_ == ConnectionPhase::ready) {
        const View<Byte> waiting = received_.view().from(received_taken_);
        if (waiting.count() < header_prefix_bytes) return true;
        const OperationResult<usize> size = message_size(waiting);
        if (size.failed()) {
            end(ConnectionEnd::protocol_violation);
            return false;
        }
        const usize whole = *size.value();
        if (waiting.count() < whole) return true;
        const View<Byte> bytes = waiting.first(whole);
        // A message of a type this protocol revision does not define is
        // ignored, as the specification asks.
        const u8 type = bytes[1];
        if (type < 1U || type > 4U) {
            received_taken_ += whole;
            continue;
        }
        MessageHeader header{};
        const OperationStatus parsed = parse_message(bytes, header);
        if (parsed.failed()) {
            end(ConnectionEnd::protocol_violation);
            return false;
        }
        // The bytes stay where they are while the handlers run: handlers
        // only queue output, and receive is never re-entered from them.
        const Incoming message{&header, bytes};
        dispatch(message);
        received_taken_ += whole;
    }
    return phase_ != ConnectionPhase::ended;
}

void Connection::dispatch(const Incoming& message) noexcept {
    switch ((*message.header).type) {
    case MessageType::method_return:
    case MessageType::error:
        dispatch_reply(message);
        return;
    case MessageType::signal:
        dispatch_signal(message);
        return;
    case MessageType::method_call:
        dispatch_call(message);
        return;
    case MessageType::invalid:
    default:
        return;
    }
}

void Connection::dispatch_reply(const Incoming& message) noexcept {
    const u32 serial = (*message.header).reply_serial;
    for (usize index = 0; index < pending_.count(); ++index) {
        if (pending_[index].serial != serial) continue;
        // Removed before the call: the handler may make calls of its own.
        const ReplyHandler handler = pending_[index].handler;
        pending_.erase(index);
        if (handler.replied != nullptr) handler.replied(handler.context, message);
        return;
    }
}

namespace {

// A sender the bus stamps as written: a unique name, or the bus itself. Any
// other is a well-known name, which only its owner's unique name stands for.
[[nodiscard]] bool names_itself(const TextView sender) noexcept {
    const bool result = (sender.count() > 0 && sender.data()[0] == ':') || sender == bus_name;
    return result;
}

} // namespace

bool Connection::matches(const Watch& watch, const Incoming& message) const noexcept {
    const MessageHeader& header = *message.header;
    const char* const text = watch.text.view().data();
    if (watch.sender_count != 0 && role_ == ConnectionRole::bus_client) {
        const TextView sender = TextViewAccess::adopt_validated(text, watch.sender_count);
        if (names_itself(sender)) {
            if (!same_text(header.sender, text, watch.sender_count)) return false;
        } else {
            if (watch.owner_count == 0 || !same_text(header.sender, View<char>(watch.owner).first(watch.owner_count))) return false;
        }
    }
    usize at = watch.sender_count;
    if (watch.path_count != 0 && !same_text(header.path, text + at, watch.path_count)) return false;
    at += watch.path_count;
    if (watch.interface_count != 0 && !same_text(header.interface, text + at, watch.interface_count)) return false;
    at += watch.interface_count;
    if (watch.member_count != 0 && !same_text(header.member, text + at, watch.member_count)) return false;
    at += watch.member_count;
    if (watch.argument_count != 0) {
        Reader body = message.body();
        TextView first{};
        if (body.peek() != code::string || !body.string(first)) return false;
        if (!same_text(first, text + at, watch.argument_count)) return false;
    }
    return true;
}

// The bus's NameOwnerChanged (name, old owner, new owner): every watch of
// that name follows its new owner. Only the bus's own message counts.
void Connection::owner_changed(const Incoming& message) noexcept {
    const MessageHeader& header = *message.header;
    if (role_ != ConnectionRole::bus_client || !(header.sender == bus_name) || !(header.interface == bus_interface) ||
        !(header.member == TextView("NameOwnerChanged"))) {
        return;
    }
    Reader body = message.body();
    TextView name{};
    TextView old_owner{};
    TextView new_owner{};
    if (!body.string(name) || !body.string(old_owner) || !body.string(new_owner)) return;
    if (new_owner.count() > maximum_name_bytes) return;
    for (usize index = 0; index < watches_.count(); ++index) {
        Watch& entry = watches_[index];
        if (entry.sender_count == 0 || !same_text(name, entry.text.view().data(), entry.sender_count)) continue;
        for (usize at = 0; at < new_owner.count(); ++at) entry.owner[at] = new_owner.data()[at];
        entry.owner_count = new_owner.count();
        // A change from the bus outranks an answer still on its way.
        entry.owner_serial = 0;
    }
}

void Connection::owner_replied(void* const context, const Incoming& reply) noexcept {
    Connection& connection = *static_cast<Connection*>(context);
    const MessageHeader& header = *reply.header;
    TextView owner{};
    if (header.type == MessageType::method_return) {
        Reader body = reply.body();
        if (!body.string(owner) || owner.count() > maximum_name_bytes) owner = TextView{};
    }
    // An error (NameHasNoOwner, Disconnected) leaves the owner unknown.
    for (usize index = 0; index < connection.watches_.count(); ++index) {
        Watch& entry = connection.watches_[index];
        if (entry.owner_serial != header.reply_serial) continue;
        for (usize at = 0; at < owner.count(); ++at) entry.owner[at] = owner.data()[at];
        entry.owner_count = owner.count();
        entry.owner_serial = 0;
    }
}

// Asks the bus to tell this watch about `name`'s owner changes (AddMatch
// or RemoveMatch, by `member`) and, when adding, who owns it now.
OperationStatus Connection::follow_owner(Watch& entry, const TextView member, const TextView name) noexcept {
    SignalRule changes{};
    changes.sender = bus_name;
    changes.path = bus_path;
    changes.interface = bus_interface;
    changes.member = "NameOwnerChanged";
    changes.first_argument = name;
    const OperationStatus matched = send_match(member, changes);
    if (matched.failed() || !(member == TextView("AddMatch"))) return matched;
    Vector<Byte> body{};
    Writer writer(body);
    writer.string(name);
    if (writer.failed()) return OperationStatus::failure(ErrorRecord::make(writer.failure(), "stxlib.dbus.connection.watch"));
    const CallTarget target{bus_name, bus_path, bus_interface, "GetNameOwner"};
    const OperationResult<u32> asked =
        call(target, writer.signature_written(), body.view(), ReplyHandler{this, &Connection::owner_replied}, 0U);
    if (asked.failed()) return asked.status();
    entry.owner_serial = *asked.value();
    return OperationStatus::success();
}

void Connection::dispatch_signal(const Incoming& message) noexcept {
    owner_changed(message);
    // The matching watches' identities first, then each handler, checking
    // that its watch still stands (a handler may unwatch any of them).
    u32 matched[maximum_watches]{};
    usize count = 0;
    for (usize index = 0; index < watches_.count() && count < maximum_watches; ++index) {
        if (matches(watches_[index], message)) {
            (MutableView<u32>(matched))[count] = watches_[index].identity;
            ++count;
        }
    }
    for (usize slot = 0; slot < count; ++slot) {
        if (phase_ == ConnectionPhase::ended) return;
        const u32 identity = View<u32>(matched)[slot];
        SignalHandler handler{};
        bool live = false;
        for (usize index = 0; index < watches_.count(); ++index) {
            if (watches_[index].identity == identity) {
                handler = watches_[index].handler;
                live = true;
                break;
            }
        }
        if (live && handler.signalled != nullptr) handler.signalled(handler.context, message);
    }
}

void Connection::dispatch_call(const Incoming& message) noexcept {
    const MessageHeader& header = *message.header;
    const CallReturn answer = CallReturn::of(header);
    if (header.interface == peer_interface) {
        OperationStatus replied = OperationStatus::success();
        if (header.member == TextView("Ping")) {
            replied = reply(answer, TextView{}, View<Byte>{});
        } else {
            replied = reply_error(answer, not_supported_error, "GUI.Forms peers have no machine identity");
        }
        static_cast<void>(replied);
        return;
    }
    if (objects_.called != nullptr) {
        objects_.called(objects_.context, message);
        return;
    }
    const OperationStatus refused = reply_error(answer, unknown_object_error, "No object here");
    static_cast<void>(refused);
}

OperationResult<u32> Connection::call(const CallTarget& target, const TextView signature, const View<Byte> body,
                                      const ReplyHandler& handler, const u8 flags) noexcept {
    const Operation operation = "stxlib.dbus.connection.call";
    if (phase_ == ConnectionPhase::ended || phase_ == ConnectionPhase::idle) {
        return OperationResult<u32>::failure(ErrorRecord::make(ErrorKind::interrupted, operation));
    }
    const bool answered = handler.replied != nullptr && (flags & message_flag::no_reply_expected) == 0U;
    if (answered && pending_.count() >= maximum_pending_calls) {
        return OperationResult<u32>::failure(ErrorRecord::make(ErrorKind::limit_exceeded, operation));
    }
    const u32 serial = next_serial();
    if (serial == 0) {
        end(ConnectionEnd::overflow);
        return OperationResult<u32>::failure(ErrorRecord::make(ErrorKind::limit_exceeded, operation));
    }
    MessageFields fields{};
    fields.type = MessageType::method_call;
    fields.flags = flags;
    fields.serial = serial;
    fields.destination = target.destination;
    fields.path = target.path;
    fields.interface = target.interface;
    fields.member = target.member;
    if (answered) {
        Pending entry{};
        entry.serial = serial;
        entry.handler = handler;
        const OperationStatus kept = pending_.push(static_cast<Pending&&>(entry));
        if (kept.failed()) return OperationResult<u32>::failure(*kept.error());
    }
    const OperationStatus queued = queue(fields, signature, body);
    if (queued.failed()) {
        if (answered) pending_.remove_last();
        return OperationResult<u32>::failure(*queued.error());
    }
    return OperationResult<u32>::success(serial);
}

void Connection::forget(const u32 serial) noexcept {
    for (usize index = 0; index < pending_.count(); ++index) {
        if (pending_[index].serial == serial) {
            pending_.erase(index);
            return;
        }
    }
}

OperationStatus Connection::emit(const TextView path, const TextView interface, const TextView member,
                                 const TextView destination, const TextView signature, const View<Byte> body) noexcept {
    const u32 serial = next_serial();
    if (serial == 0) {
        end(ConnectionEnd::overflow);
        return OperationStatus::failure(ErrorRecord::make(ErrorKind::limit_exceeded, "stxlib.dbus.connection.emit"));
    }
    MessageFields fields{};
    fields.type = MessageType::signal;
    fields.serial = serial;
    fields.path = path;
    fields.interface = interface;
    fields.member = member;
    fields.destination = destination;
    const OperationStatus queued = queue(fields, signature, body);
    return queued;
}

OperationStatus Connection::reply(const CallReturn& call, const TextView signature, const View<Byte> body) noexcept {
    if (!call.reply_expected) return OperationStatus::success();
    const u32 serial = next_serial();
    if (serial == 0) {
        end(ConnectionEnd::overflow);
        return OperationStatus::failure(ErrorRecord::make(ErrorKind::limit_exceeded, "stxlib.dbus.connection.reply"));
    }
    MessageFields fields{};
    fields.type = MessageType::method_return;
    fields.serial = serial;
    fields.reply_serial = call.serial;
    fields.destination = call.sender_name();
    const OperationStatus queued = queue(fields, signature, body);
    return queued;
}

OperationStatus Connection::reply_error(const CallReturn& call, const TextView error_name,
                                        const TextView message) noexcept {
    if (!call.reply_expected) return OperationStatus::success();
    const u32 serial = next_serial();
    if (serial == 0) {
        end(ConnectionEnd::overflow);
        return OperationStatus::failure(
            ErrorRecord::make(ErrorKind::limit_exceeded, "stxlib.dbus.connection.reply_error"));
    }
    Vector<Byte> body{};
    Writer writer(body);
    if (!message.empty()) writer.string(message);
    if (writer.failed()) return OperationStatus::failure(ErrorRecord::make(writer.failure(), "stxlib.dbus.connection.reply_error"));
    MessageFields fields{};
    fields.type = MessageType::error;
    fields.serial = serial;
    fields.reply_serial = call.serial;
    fields.error_name = error_name;
    fields.destination = call.sender_name();
    const OperationStatus queued = queue(fields, writer.signature_written(), body.view());
    return queued;
}

OperationStatus Connection::send_match(const TextView member, const SignalRule& rule) noexcept {
    Vector<char> text{};
    OperationStatus built = append_rule_value(text, "type", "signal");
    if (built.succeeded()) built = append_rule_value(text, "sender", rule.sender);
    if (built.succeeded()) built = append_rule_value(text, "path", rule.path);
    if (built.succeeded()) built = append_rule_value(text, "interface", rule.interface);
    if (built.succeeded()) built = append_rule_value(text, "member", rule.member);
    if (built.succeeded()) built = append_rule_value(text, "arg0", rule.first_argument);
    if (built.failed()) return built;
    const OperationResult<TextView> rule_text = validate_utf8(text.view().data(), text.count());
    if (rule_text.failed()) return rule_text.status();
    Vector<Byte> body{};
    Writer writer(body);
    writer.string(*rule_text.value());
    if (writer.failed()) return OperationStatus::failure(ErrorRecord::make(writer.failure(), "stxlib.dbus.connection.watch"));
    const CallTarget target{bus_name, bus_path, bus_interface, member};
    const OperationResult<u32> sent = call(target, writer.signature_written(), body.view(), ReplyHandler{}, 0U);
    return sent.status();
}

OperationResult<u32> Connection::watch(const SignalRule& rule, const SignalHandler& handler) noexcept {
    const Operation operation = "stxlib.dbus.connection.watch";
    if (watches_.count() >= maximum_watches || watch_issued_ == u32_max) {
        return OperationResult<u32>::failure(ErrorRecord::make(ErrorKind::limit_exceeded, operation));
    }
    if ((!rule.path.empty() && !is_valid_object_path(rule.path)) ||
        (!rule.interface.empty() && !is_valid_interface_name(rule.interface)) ||
        (!rule.member.empty() && !is_valid_member_name(rule.member)) ||
        (!rule.sender.empty() && !is_valid_bus_name(rule.sender))) {
        return OperationResult<u32>::failure(ErrorRecord::make(ErrorKind::invalid_argument, operation));
    }
    Watch entry{};
    entry.identity = watch_issued_ + 1U;
    entry.handler = handler;
    const TextView parts[5] = {rule.sender, rule.path, rule.interface, rule.member, rule.first_argument};
    for (const TextView& part : parts) {
        const OperationStatus copied = entry.text.append_copies(View<char>(part.data(), part.count()));
        if (copied.failed()) return OperationResult<u32>::failure(*copied.error());
    }
    entry.sender_count = rule.sender.count();
    entry.path_count = rule.path.count();
    entry.interface_count = rule.interface.count();
    entry.member_count = rule.member.count();
    entry.argument_count = rule.first_argument.count();
    if (role_ == ConnectionRole::bus_client) {
        const OperationStatus asked = send_match("AddMatch", rule);
        if (asked.failed()) return OperationResult<u32>::failure(*asked.error());
        if (!rule.sender.empty() && !names_itself(rule.sender)) {
            const OperationStatus followed = follow_owner(entry, "AddMatch", rule.sender);
            if (followed.failed()) return OperationResult<u32>::failure(*followed.error());
        }
    }
    const OperationStatus kept = watches_.push(static_cast<Watch&&>(entry));
    if (kept.failed()) return OperationResult<u32>::failure(*kept.error());
    ++watch_issued_;
    return OperationResult<u32>::success(watch_issued_);
}

void Connection::unwatch(const u32 watch) noexcept {
    for (usize index = 0; index < watches_.count(); ++index) {
        if (watches_[index].identity != watch) continue;
        if (role_ == ConnectionRole::bus_client && phase_ != ConnectionPhase::ended) {
            // The bus's rule goes too, spelled exactly as it was added.
            const Watch& entry = watches_[index];
            const char* const text = entry.text.view().data();
            usize at = 0;
            SignalRule rule{};
            rule.sender = TextViewAccess::adopt_validated(text + at, entry.sender_count);
            at += entry.sender_count;
            rule.path = TextViewAccess::adopt_validated(text + at, entry.path_count);
            at += entry.path_count;
            rule.interface = TextViewAccess::adopt_validated(text + at, entry.interface_count);
            at += entry.interface_count;
            rule.member = TextViewAccess::adopt_validated(text + at, entry.member_count);
            at += entry.member_count;
            rule.first_argument = TextViewAccess::adopt_validated(text + at, entry.argument_count);
            static_cast<void>(send_match("RemoveMatch", rule));
            if (!rule.sender.empty() && !names_itself(rule.sender)) {
                static_cast<void>(follow_owner(watches_[index], "RemoveMatch", rule.sender));
                forget(watches_[index].owner_serial);
            }
        }
        watches_.erase(index);
        return;
    }
}

void Connection::serve_objects(const MethodHandler& handler) noexcept { objects_ = handler; }

} // namespace stxlib::dbus
