// stx_dbus (include/stxlib/dbus.hpp, dbus_connection.hpp) against the
// D-Bus Specification 0.43. Expected bytes come from the encoder below,
// written here from the specification's "Marshaling (Wire Format)" and
// "Message Format" sections alone (alignment, lengths, terminators), and a
// few are spelled out literally to pin that encoder. Nothing here comes
// from libdbus's or sd-bus's output.
//
// The class of defect: a value written or read with the wrong alignment,
// width, length or terminator; a container's length or signature wrong; a
// malformed or hostile message read past its end or too deep; the
// conversation cut where the socket cuts it; a reply, signal or call
// routed to the wrong handler or to none. So:
//   - every basic type and container is written and compared byte for
//     byte, then read back;
//   - writer misuse and malformed input of each kind are refused;
//   - every truncation of a message is refused;
//   - a recorded bus conversation (authentication, Hello, a held call, a
//     match rule, a signal, a reply, a Ping from a peer) is replayed
//     through a client at every cut and byte by byte, and must end in the
//     same state with the same bytes sent;
//   - a client talks to a fake bus (a server-role connection) over a
//     socket pair of an io::Loop: Hello, AddMatch, a call and its reply, a
//     signal, the end of the stream.

#include "stxlib/dbus.hpp"
#include "stxlib/dbus_connection.hpp"
#include "stxlib/io.hpp"
#include "stxlib/text.hpp"

#include "test_support.hpp"

#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <vector>

namespace {

namespace dbus = stxlib::dbus;
using stxlib::Byte;
using stxlib::OperationResult;
using stxlib::OperationStatus;
using stxlib::TextView;
using stxlib::u16;
using stxlib::u32;
using stxlib::u64;
using stxlib::u8;
using stxlib::usize;
using stxlib::Vector;
using stxlib::View;

// ---- the specification's encoder --------------------------------------------

// Little-endian, offsets from the start of the buffer (a message or a
// body, both of which start 8-aligned).
struct Spec final {
    std::vector<Byte> bytes{};

    void align(const usize alignment) {
        while (bytes.size() % alignment != 0) bytes.push_back(0);
    }
    void y(const u8 value) { bytes.push_back(value); }
    void word(const u64 value, const usize width) {
        align(width);
        for (usize index = 0; index < width; ++index) bytes.push_back(static_cast<Byte>((value >> (8U * index)) & 0xFFU));
    }
    void q(const u16 value) { word(value, 2); }
    void u(const u32 value) { word(value, 4); }
    void t(const u64 value) { word(value, 8); }
    void s(const char* const text) {
        const usize count = std::strlen(text);
        u(static_cast<u32>(count));
        for (usize index = 0; index < count; ++index) bytes.push_back(static_cast<Byte>(text[index]));
        bytes.push_back(0);
    }
    void g(const char* const text) {
        const usize count = std::strlen(text);
        bytes.push_back(static_cast<Byte>(count));
        for (usize index = 0; index < count; ++index) bytes.push_back(static_cast<Byte>(text[index]));
        bytes.push_back(0);
    }
    void put_u32_at(const usize offset, const u32 value) {
        for (usize index = 0; index < 4; ++index) bytes[offset + index] = static_cast<Byte>((value >> (8U * index)) & 0xFFU);
    }
};

// A header field for the specification's message builder.
struct SpecField final {
    u8 code{0};
    char type{0}; // 'o', 's', 'g' or 'u'
    const char* text{nullptr};
    u32 number{0};
};

// A whole message: the fixed prefix, the field array a(yv), padding to 8,
// the body.
std::vector<Byte> spec_message(const u8 type, const u8 flags, const u32 serial, const std::vector<SpecField>& fields,
                               const std::vector<Byte>& body) {
    Spec message{};
    message.y('l');
    message.y(type);
    message.y(flags);
    message.y(1);
    message.u(static_cast<u32>(body.size()));
    message.u(serial);
    const usize length_at = message.bytes.size();
    message.u(0);
    message.align(8);
    const usize start = message.bytes.size();
    for (const SpecField& field : fields) {
        message.align(8);
        message.y(field.code);
        const char signature[2] = {field.type, 0};
        message.g(signature);
        if (field.type == 'u') {
            message.u(field.number);
        } else if (field.type == 'g') {
            message.g(field.text);
        } else {
            message.s(field.text);
        }
    }
    message.put_u32_at(length_at, static_cast<u32>(message.bytes.size() - start));
    message.align(8);
    message.bytes.insert(message.bytes.end(), body.begin(), body.end());
    return message.bytes;
}

std::vector<Byte> string_body(const char* const text) {
    Spec body{};
    body.s(text);
    return body.bytes;
}

std::vector<Byte> to_std(const View<Byte> bytes) {
    const std::vector<Byte> result(bytes.data(), bytes.data() + bytes.count());
    return result;
}

std::vector<Byte> to_std(const Vector<Byte>& bytes) { return to_std(bytes.view()); }

View<Byte> view_of(const std::vector<Byte>& bytes) {
    const View<Byte> result(bytes.data(), bytes.size());
    return result;
}

std::vector<Byte> text_bytes(const char* const text, const usize count) {
    const std::vector<Byte> result(reinterpret_cast<const Byte*>(text), reinterpret_cast<const Byte*>(text) + count);
    return result;
}

void append(std::vector<Byte>& out, const std::vector<Byte>& more) { out.insert(out.end(), more.begin(), more.end()); }

bool same_text(const TextView text, const char* const expected) {
    const usize count = std::strlen(expected);
    const bool same = text.count() == count && (count == 0 || std::memcmp(text.data(), expected, count) == 0);
    return same;
}

TextView text_of(const char* const bytes, const usize count) {
    const OperationResult<TextView> text = stxlib::validate_utf8(bytes, count);
    CHECK(text.succeeded());
    if (text.failed()) return TextView{};
    return *text.value();
}

// ---- the marshaler, byte for byte -------------------------------------------

void basic_types_match_the_layout() {
    // The encoder itself, pinned: y, then n at 2, then s at 4.
    Vector<Byte> out{};
    dbus::Writer writer(out);
    writer.byte_value(0x12);
    writer.int16(-2);
    writer.string("ab");
    CHECK(!writer.failed());
    const std::vector<Byte> literal = {0x12, 0x00, 0xFE, 0xFF, 0x02, 0x00, 0x00, 0x00, 'a', 'b', 0x00};
    CHECK(to_std(out) == literal);

    Vector<Byte> all{};
    dbus::Writer every(all);
    every.byte_value(7);
    every.boolean(true);
    every.int16(-300);
    every.uint16(65000);
    every.int32(-70000);
    every.uint32(4000000000U);
    every.int64(-5);
    every.uint64(0x0102030405060708ULL);
    every.real(1.0);
    every.string("hello");
    every.object_path("/org/a_b/c1");
    every.signature("a{sv}");
    CHECK(!every.failed());
    CHECK(same_text(every.signature_written(), "ybnqiuxtdsog"));
    Spec spec{};
    spec.y(7);
    spec.u(1);
    spec.q(static_cast<u16>(-300));
    spec.q(65000);
    spec.u(static_cast<u32>(-70000));
    spec.u(4000000000U);
    spec.t(static_cast<u64>(-5));
    spec.t(0x0102030405060708ULL);
    spec.t(0x3FF0000000000000ULL);
    spec.s("hello");
    spec.s("/org/a_b/c1");
    spec.g("a{sv}");
    CHECK(to_std(all) == spec.bytes);

    // Read back.
    dbus::Reader reader(all.view(), 0, all.count(), dbus::Endian::little, every.signature_written());
    u8 y = 0;
    bool b = false;
    stxlib::i16 n = 0;
    u16 q = 0;
    stxlib::i32 i = 0;
    u32 u = 0;
    stxlib::i64 x = 0;
    u64 t = 0;
    double d = 0.0;
    TextView s{};
    TextView o{};
    TextView g{};
    CHECK(reader.byte_value(y) && y == 7);
    CHECK(reader.boolean(b) && b);
    CHECK(reader.int16(n) && n == -300);
    CHECK(reader.uint16(q) && q == 65000);
    CHECK(reader.int32(i) && i == -70000);
    CHECK(reader.uint32(u) && u == 4000000000U);
    CHECK(reader.int64(x) && x == -5);
    CHECK(reader.uint64(t) && t == 0x0102030405060708ULL);
    CHECK(reader.real(d) && d == 1.0);
    CHECK(reader.string(s) && same_text(s, "hello"));
    CHECK(reader.object_path(o) && same_text(o, "/org/a_b/c1"));
    CHECK(reader.signature(g) && same_text(g, "a{sv}"));
    CHECK(reader.at_end() && !reader.failed());
    // Reading the wrong type is refused and sticks.
    dbus::Reader wrong(all.view(), 0, all.count(), dbus::Endian::little, every.signature_written());
    CHECK(!wrong.uint32(u));
    CHECK(wrong.failed());
    CHECK(!wrong.byte_value(y));
}

void containers_match_the_layout() {
    // a{sv} {"k": <u 7>, "name": <s "x">}, then an empty a(ii), then
    // (i(sv)) and a variant holding ai [1, 2].
    Vector<Byte> out{};
    dbus::Writer writer(out);
    writer.begin_array("{sv}");
    writer.begin_dict_entry();
    writer.string("k");
    writer.begin_variant("u");
    writer.uint32(7);
    writer.end_variant();
    writer.end_dict_entry();
    writer.begin_dict_entry();
    writer.string("name");
    writer.begin_variant("s");
    writer.string("x");
    writer.end_variant();
    writer.end_dict_entry();
    writer.end_array();
    writer.begin_array("(ii)");
    writer.end_array();
    writer.begin_struct();
    writer.int32(3);
    writer.begin_struct();
    writer.string("q");
    writer.begin_variant("ai");
    writer.begin_array("i");
    writer.int32(1);
    writer.int32(2);
    writer.end_array();
    writer.end_variant();
    writer.end_struct();
    writer.end_struct();
    CHECK(!writer.failed());
    CHECK(writer.complete());
    CHECK(same_text(writer.signature_written(), "a{sv}a(ii)(i(sv))"));

    Spec spec{};
    spec.u(0);
    spec.align(8);
    usize start = spec.bytes.size();
    spec.align(8);
    spec.s("k");
    spec.g("u");
    spec.u(7);
    spec.align(8);
    spec.s("name");
    spec.g("s");
    spec.s("x");
    spec.put_u32_at(0, static_cast<u32>(spec.bytes.size() - start));
    const usize empty_at = (spec.bytes.size() + 3U) / 4U * 4U;
    spec.u(0);
    spec.align(8); // an empty array still pads to its element's alignment
    static_cast<void>(empty_at);
    spec.align(8);
    spec.u(3);
    spec.align(8);
    spec.s("q");
    spec.g("ai");
    const usize length_at = (spec.bytes.size() + 3U) / 4U * 4U;
    spec.u(0);
    start = spec.bytes.size();
    spec.u(1);
    spec.u(2);
    spec.put_u32_at(length_at, static_cast<u32>(spec.bytes.size() - start));
    CHECK(to_std(out) == spec.bytes);

    // Read back through every container.
    dbus::Reader reader(out.view(), 0, out.count(), dbus::Endian::little, writer.signature_written());
    dbus::Reader entries{};
    CHECK(reader.enter_array(entries));
    usize seen = 0;
    while (!entries.at_end()) {
        dbus::Reader entry{};
        CHECK(entries.enter_dict_entry(entry));
        TextView key{};
        CHECK(entry.string(key));
        dbus::Reader value{};
        CHECK(entry.enter_variant(value));
        if (same_text(key, "k")) {
            u32 number = 0;
            CHECK(same_text(value.contained(), "u"));
            CHECK(value.uint32(number) && number == 7);
        } else {
            TextView text{};
            CHECK(same_text(key, "name"));
            CHECK(value.string(text) && same_text(text, "x"));
        }
        ++seen;
        if (entries.failed()) break;
    }
    CHECK(seen == 2);
    dbus::Reader none{};
    CHECK(reader.enter_array(none));
    CHECK(none.at_end());
    dbus::Reader outer{};
    CHECK(reader.enter_struct(outer));
    stxlib::i32 three = 0;
    CHECK(outer.int32(three) && three == 3);
    dbus::Reader inner{};
    CHECK(outer.enter_struct(inner));
    TextView q{};
    CHECK(inner.string(q) && same_text(q, "q"));
    dbus::Reader held{};
    CHECK(inner.enter_variant(held));
    dbus::Reader numbers{};
    CHECK(held.enter_array(numbers));
    stxlib::i32 first = 0;
    stxlib::i32 second = 0;
    CHECK(numbers.int32(first) && first == 1);
    CHECK(numbers.int32(second) && second == 2);
    CHECK(numbers.at_end());
    CHECK(reader.at_end() && !reader.failed());

    // skip passes over a whole value of each kind.
    dbus::Reader skipping(out.view(), 0, out.count(), dbus::Endian::little, writer.signature_written());
    CHECK(skipping.skip());
    CHECK(skipping.skip());
    CHECK(skipping.skip());
    CHECK(skipping.at_end() && skipping.offset() == out.count());
}

void dict_entries_hold_any_value() {
    // A dict entry's value is any complete type, not only a single
    // character: a{sa{sv}} (ReadAll's settings by namespace) and a{s(ii)}.
    Vector<Byte> out{};
    dbus::Writer writer(out);
    writer.begin_array("{sa{sv}}");
    writer.begin_dict_entry();
    writer.string("org.a");
    writer.begin_array("{sv}");
    writer.begin_dict_entry();
    writer.string("k");
    writer.begin_variant("u");
    writer.uint32(7);
    writer.end_variant();
    writer.end_dict_entry();
    writer.end_array();
    writer.end_dict_entry();
    writer.end_array();
    writer.begin_array("{s(ii)}");
    writer.begin_dict_entry();
    writer.string("p");
    writer.begin_struct();
    writer.int32(1);
    writer.int32(2);
    writer.end_struct();
    writer.end_dict_entry();
    writer.end_array();
    CHECK(!writer.failed());
    CHECK(writer.complete());
    CHECK(same_text(writer.signature_written(), "a{sa{sv}}a{s(ii)}"));

    dbus::Reader reader(out.view(), 0, out.count(), dbus::Endian::little, writer.signature_written());
    dbus::Reader spaces{};
    CHECK(reader.enter_array(spaces));
    dbus::Reader space{};
    CHECK(spaces.enter_dict_entry(space));
    TextView name{};
    CHECK(space.string(name) && same_text(name, "org.a"));
    dbus::Reader settings{};
    CHECK(space.enter_array(settings));
    dbus::Reader setting{};
    CHECK(settings.enter_dict_entry(setting));
    TextView key{};
    CHECK(setting.string(key) && same_text(key, "k"));
    dbus::Reader held{};
    CHECK(setting.enter_variant(held));
    u32 number = 0;
    CHECK(held.uint32(number) && number == 7);
    CHECK(settings.at_end() && spaces.at_end());
    dbus::Reader points{};
    CHECK(reader.enter_array(points));
    dbus::Reader point{};
    CHECK(points.enter_dict_entry(point));
    TextView label{};
    CHECK(point.string(label) && same_text(label, "p"));
    dbus::Reader pair{};
    CHECK(point.enter_struct(pair));
    stxlib::i32 x = 0;
    stxlib::i32 y = 0;
    CHECK(pair.int32(x) && x == 1 && pair.int32(y) && y == 2);
    CHECK(reader.at_end() && !reader.failed());
}

void writer_misuse_is_refused() {
    {
        Vector<Byte> out{};
        dbus::Writer writer(out);
        writer.begin_array("i");
        writer.string("no");
        CHECK(writer.failed());
    }
    {
        Vector<Byte> out{};
        dbus::Writer writer(out);
        writer.begin_struct();
        writer.end_struct();
        CHECK(writer.failed());
    }
    {
        Vector<Byte> out{};
        dbus::Writer writer(out);
        writer.end_array();
        CHECK(writer.failed());
    }
    {
        Vector<Byte> out{};
        dbus::Writer writer(out);
        writer.begin_dict_entry();
        CHECK(writer.failed());
    }
    {
        Vector<Byte> out{};
        dbus::Writer writer(out);
        writer.begin_variant("i");
        writer.end_variant();
        CHECK(writer.failed());
    }
    {
        Vector<Byte> out{};
        dbus::Writer writer(out);
        writer.begin_variant("ii");
        CHECK(writer.failed());
    }
    {
        Vector<Byte> out{};
        dbus::Writer writer(out);
        writer.object_path("a/b");
        CHECK(writer.failed());
    }
    {
        Vector<Byte> out{};
        dbus::Writer writer(out);
        const char with_nul[3] = {'a', 0, 'b'};
        writer.string(text_of(with_nul, 3));
        CHECK(writer.failed());
    }
    {
        Vector<Byte> out{};
        dbus::Writer writer(out);
        writer.begin_array("{sv}");
        writer.begin_dict_entry();
        writer.string("k");
        writer.end_dict_entry();
        CHECK(writer.failed());
    }
    {
        Vector<Byte> out{};
        dbus::Writer writer(out);
        writer.begin_array("(is)");
        writer.begin_struct();
        writer.int32(1);
        writer.end_struct(); // s missing
        CHECK(writer.failed());
    }
    {
        // An unclosed container is not complete.
        Vector<Byte> out{};
        dbus::Writer writer(out);
        writer.begin_array("i");
        CHECK(!writer.failed());
        CHECK(!writer.complete());
    }
}

void names_and_signatures() {
    CHECK(dbus::is_valid_signature(""));
    CHECK(dbus::is_valid_signature("a{sv}(iai)v"));
    CHECK(!dbus::is_valid_signature("a"));
    CHECK(!dbus::is_valid_signature("()"));
    CHECK(!dbus::is_valid_signature("a{vs}"));
    CHECK(!dbus::is_valid_signature("{sv}"));
    CHECK(!dbus::is_valid_signature("a{sss}"));
    CHECK(!dbus::is_valid_signature("(i"));
    CHECK(!dbus::is_valid_signature("z"));
    std::vector<char> deep(33, 'a');
    deep.push_back('i');
    CHECK(!dbus::is_valid_signature(text_of(deep.data(), deep.size())));
    deep.erase(deep.begin());
    CHECK(dbus::is_valid_signature(text_of(deep.data(), deep.size())));
    CHECK(dbus::is_single_type("a{sv}"));
    CHECK(!dbus::is_single_type("ii"));
    CHECK(dbus::is_valid_object_path("/"));
    CHECK(dbus::is_valid_object_path("/org/a11y/atspi/accessible/root"));
    CHECK(!dbus::is_valid_object_path("/org/"));
    CHECK(!dbus::is_valid_object_path("/org//x"));
    CHECK(!dbus::is_valid_object_path("org"));
    CHECK(!dbus::is_valid_object_path("/a-b"));
    CHECK(dbus::is_valid_interface_name("org.a11y.atspi.Accessible"));
    CHECK(!dbus::is_valid_interface_name("org"));
    CHECK(!dbus::is_valid_interface_name("org.1a"));
    CHECK(!dbus::is_valid_interface_name("org..a"));
    CHECK(dbus::is_valid_member_name("GetItems"));
    CHECK(!dbus::is_valid_member_name("1Get"));
    CHECK(!dbus::is_valid_member_name("Get.Items"));
    CHECK(dbus::is_valid_bus_name(":1.42"));
    CHECK(dbus::is_valid_bus_name("org.freedesktop.portal-Desktop"));
    CHECK(!dbus::is_valid_bus_name(":1"));
    CHECK(!dbus::is_valid_bus_name("org.1x"));
}

// ---- the demarshaler, refusing ----------------------------------------------

bool reads_one(const std::vector<Byte>& bytes, const TextView signature) {
    dbus::Reader reader(view_of(bytes), 0, bytes.size(), dbus::Endian::little, signature);
    while (!reader.at_end()) {
        if (!reader.skip()) return false;
    }
    return !reader.failed() && reader.offset() == bytes.size();
}

void malformed_values_are_refused() {
    Spec good{};
    good.u(1);
    CHECK(reads_one(good.bytes, "b"));
    Spec boolean{};
    boolean.u(2);
    CHECK(!reads_one(boolean.bytes, "b"));
    // A string without its NUL, with an interior NUL, not UTF-8, or
    // longer than the bytes.
    std::vector<Byte> unterminated = {2, 0, 0, 0, 'a', 'b', 'c'};
    CHECK(!reads_one(unterminated, "s"));
    std::vector<Byte> interior = {3, 0, 0, 0, 'a', 0, 'b', 0};
    CHECK(!reads_one(interior, "s"));
    std::vector<Byte> not_utf8 = {1, 0, 0, 0, 0xFF, 0};
    CHECK(!reads_one(not_utf8, "s"));
    std::vector<Byte> too_long = {200, 0, 0, 0, 'a', 0};
    CHECK(!reads_one(too_long, "s"));
    std::vector<Byte> bad_path = {2, 0, 0, 0, 'a', 'b', 0};
    CHECK(!reads_one(bad_path, "o"));
    // An array longer than the bytes, and one whose elements overrun it.
    std::vector<Byte> array_past = {16, 0, 0, 0, 1, 0, 0, 0};
    CHECK(!reads_one(array_past, "ai"));
    std::vector<Byte> array_cut = {6, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0};
    CHECK(!reads_one(array_cut, "ai"));
    // A variant whose signature is not one type.
    std::vector<Byte> two_types = {2, 'i', 'i', 0, 1, 0, 0, 0, 2, 0, 0, 0};
    CHECK(!reads_one(two_types, "v"));
    std::vector<Byte> bad_variant = {1, 'z', 0, 0};
    CHECK(!reads_one(bad_variant, "v"));
    // Nested variants: ten are fine, two hundred are refused without
    // reading two hundred deep.
    for (const usize depth : {static_cast<usize>(10), static_cast<usize>(200)}) {
        std::vector<Byte> nested{};
        for (usize level = 0; level < depth; ++level) {
            nested.push_back(1);
            nested.push_back('v');
            nested.push_back(0);
        }
        nested.push_back(1);
        nested.push_back('y');
        nested.push_back(0);
        nested.push_back(9);
        CHECK(reads_one(nested, "v") == (depth == 10));
    }
    // A reader bounded short of its value refuses it.
    Spec number{};
    number.t(5);
    for (usize cut = 0; cut < number.bytes.size(); ++cut) {
        dbus::Reader reader(view_of(number.bytes), 0, cut, dbus::Endian::little, "t");
        u64 value = 0;
        CHECK(!reader.uint64(value));
    }
}

std::vector<Byte> hello_by_the_specification(const u32 serial) {
    const std::vector<SpecField> fields = {{1, 'o', "/org/freedesktop/DBus", 0},
                                           {2, 's', "org.freedesktop.DBus", 0},
                                           {3, 's', "Hello", 0},
                                           {6, 's', "org.freedesktop.DBus", 0}};
    return spec_message(1, 0, serial, fields, std::vector<Byte>{});
}

void messages_match_the_layout() {
    dbus::MessageFields fields{};
    fields.type = dbus::MessageType::method_call;
    fields.serial = 1;
    fields.path = "/org/freedesktop/DBus";
    fields.interface = "org.freedesktop.DBus";
    fields.member = "Hello";
    fields.destination = "org.freedesktop.DBus";
    Vector<Byte> out{};
    CHECK(dbus::compose_message(fields, TextView{}, View<Byte>{}, out).succeeded());
    const std::vector<Byte> expected = hello_by_the_specification(1);
    CHECK(to_std(out) == expected);
    // Literally: the prefix, and the first field's start.
    const std::vector<Byte> prefix = {'l', 1, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0};
    CHECK(std::vector<Byte>(expected.begin(), expected.begin() + 12) == prefix);
    CHECK(expected[16] == 1 && expected[17] == 1 && expected[18] == 'o' && expected[19] == 0);

    // A signal with a body, parsed back.
    Vector<Byte> body{};
    dbus::Writer writer(body);
    writer.string(":1.42");
    dbus::MessageFields signal{};
    signal.type = dbus::MessageType::signal;
    signal.serial = 7;
    signal.path = "/org/freedesktop/DBus";
    signal.interface = "org.freedesktop.DBus";
    signal.member = "NameAcquired";
    signal.destination = ":1.42";
    signal.sender = "org.freedesktop.DBus";
    Vector<Byte> message{};
    CHECK(dbus::compose_message(signal, writer.signature_written(), body.view(), message).succeeded());
    const std::vector<SpecField> spec_fields = {{1, 'o', "/org/freedesktop/DBus", 0},
                                                {2, 's', "org.freedesktop.DBus", 0},
                                                {3, 's', "NameAcquired", 0},
                                                {6, 's', ":1.42", 0},
                                                {7, 's', "org.freedesktop.DBus", 0},
                                                {8, 'g', "s", 0}};
    CHECK(to_std(message) == spec_message(4, 0, 7, spec_fields, string_body(":1.42")));
    dbus::MessageHeader header{};
    CHECK(dbus::parse_message(message.view(), header).succeeded());
    CHECK(header.type == dbus::MessageType::signal && header.serial == 7);
    CHECK(same_text(header.member, "NameAcquired") && same_text(header.sender, "org.freedesktop.DBus"));
    CHECK(same_text(header.signature, "s"));
    dbus::Reader reader = dbus::body_reader(message.view(), header);
    TextView name{};
    CHECK(reader.string(name) && same_text(name, ":1.42"));

    // Composing refuses what no peer would take.
    dbus::MessageFields bad = fields;
    bad.serial = 0;
    Vector<Byte> refused{};
    CHECK(dbus::compose_message(bad, TextView{}, View<Byte>{}, refused).failed());
    bad = fields;
    bad.member = TextView{};
    CHECK(dbus::compose_message(bad, TextView{}, View<Byte>{}, refused).failed());
    bad = fields;
    bad.type = dbus::MessageType::method_return;
    CHECK(dbus::compose_message(bad, TextView{}, View<Byte>{}, refused).failed());
    CHECK(refused.empty());
}

void every_truncation_is_refused() {
    const std::vector<SpecField> fields = {{1, 'o', "/a", 0}, {2, 's', "org.x.Y", 0}, {3, 's', "Get", 0},
                                           {8, 'g', "s", 0}};
    const std::vector<Byte> message = spec_message(1, 0, 3, fields, string_body("value"));
    dbus::MessageHeader header{};
    CHECK(dbus::parse_message(view_of(message), header).succeeded());
    for (usize cut = 0; cut < message.size(); ++cut) {
        const std::vector<Byte> part(message.begin(), message.begin() + static_cast<std::ptrdiff_t>(cut));
        CHECK(dbus::parse_message(view_of(part), header).failed());
    }
    // Each malformed header of a kind: serial 0, an unknown byte order, a
    // call with no member, a field twice, a field of the wrong type, a body
    // with no signature, an unknown protocol version.
    std::vector<Byte> zero_serial = message;
    zero_serial[8] = 0;
    CHECK(dbus::parse_message(view_of(zero_serial), header).failed());
    std::vector<Byte> order = message;
    order[0] = 'x';
    CHECK(dbus::parse_message(view_of(order), header).failed());
    std::vector<Byte> version = message;
    version[3] = 2;
    CHECK(dbus::parse_message(view_of(version), header).failed());
    const std::vector<SpecField> no_member = {{1, 'o', "/a", 0}};
    CHECK(dbus::parse_message(view_of(spec_message(1, 0, 3, no_member, {})), header).failed());
    const std::vector<SpecField> twice = {{1, 'o', "/a", 0}, {3, 's', "Get", 0}, {3, 's', "Put", 0}};
    CHECK(dbus::parse_message(view_of(spec_message(1, 0, 3, twice, {})), header).failed());
    const std::vector<SpecField> wrong_type = {{1, 's', "/a", 0}, {3, 's', "Get", 0}};
    CHECK(dbus::parse_message(view_of(spec_message(1, 0, 3, wrong_type, {})), header).failed());
    const std::vector<SpecField> unsigned_body = {{1, 'o', "/a", 0}, {3, 's', "Get", 0}};
    CHECK(dbus::parse_message(view_of(spec_message(1, 0, 3, unsigned_body, string_body("x"))), header).failed());
    // An unknown field is ignored.
    const std::vector<SpecField> unknown = {{1, 'o', "/a", 0}, {3, 's', "Get", 0}, {42, 'u', nullptr, 9}};
    CHECK(dbus::parse_message(view_of(spec_message(1, 0, 3, unknown, {})), header).succeeded());
}

// ---- the conversation, recorded ---------------------------------------------

struct Observed final {
    u32 ready{0};
    char unique[64]{};
    u32 ended{0};
    dbus::ConnectionEnd end{dbus::ConnectionEnd::none};
    u32 replies{0};
    char reply_text[64]{};
    u32 errors{0};
    char error_name[96]{};
    u32 signals{0};
};

void copy_text(char* const into, const usize capacity, const TextView text) {
    const usize count = text.count() < capacity - 1U ? text.count() : capacity - 1U;
    if (count != 0U) std::memcpy(into, text.data(), count); // an empty view may hold no pointer
    into[count] = 0;
}

void on_ready(void* const context, const TextView unique_name) noexcept {
    Observed& observed = *static_cast<Observed*>(context);
    ++observed.ready;
    copy_text(observed.unique, sizeof observed.unique, unique_name);
}

void on_ended(void* const context, const dbus::ConnectionEnd end) noexcept {
    Observed& observed = *static_cast<Observed*>(context);
    ++observed.ended;
    observed.end = end;
}

void on_reply(void* const context, const dbus::Incoming& reply) noexcept {
    Observed& observed = *static_cast<Observed*>(context);
    if ((*reply.header).type == dbus::MessageType::error) {
        ++observed.errors;
        copy_text(observed.error_name, sizeof observed.error_name, (*reply.header).error_name);
        return;
    }
    ++observed.replies;
    dbus::Reader body = reply.body();
    TextView text{};
    if (body.string(text)) copy_text(observed.reply_text, sizeof observed.reply_text, text);
}

void on_signal(void* const context, const dbus::Incoming& signal) noexcept {
    static_cast<void>(signal);
    ++(*static_cast<Observed*>(context)).signals;
}

dbus::ConnectionEvents events_of(Observed& observed) {
    const dbus::ConnectionEvents events{&observed, &on_ready, &on_ended};
    return events;
}

const char guid_line[] = "OK 0123456789abcdef0123456789abcdef\r\n";

// The bus's side of a conversation with a client that made one call and
// one watch before it was ready: serials 1 (the call), 2 (AddMatch), 3
// (Hello, sent first after BEGIN).
std::vector<Byte> recorded_bus_stream() {
    std::vector<Byte> stream = text_bytes("DATA\r\n", 6);
    append(stream, text_bytes(guid_line, sizeof guid_line - 1U));
    const std::vector<SpecField> hello_reply = {{5, 'u', nullptr, 3}, {6, 's', ":1.42", 0},
                                                {7, 's', "org.freedesktop.DBus", 0}, {8, 'g', "s", 0}};
    append(stream, spec_message(2, 1, 1, hello_reply, string_body(":1.42")));
    const std::vector<SpecField> acquired = {{1, 'o', "/org/freedesktop/DBus", 0},
                                             {2, 's', "org.freedesktop.DBus", 0},
                                             {3, 's', "NameAcquired", 0},
                                             {6, 's', ":1.42", 0},
                                             {7, 's', "org.freedesktop.DBus", 0},
                                             {8, 'g', "s", 0}};
    append(stream, spec_message(4, 1, 2, acquired, string_body(":1.42")));
    const std::vector<SpecField> match_reply = {{5, 'u', nullptr, 2}, {6, 's', ":1.42", 0},
                                                {7, 's', "org.freedesktop.DBus", 0}};
    append(stream, spec_message(2, 1, 3, match_reply, {}));
    const std::vector<SpecField> call_reply = {{5, 'u', nullptr, 1}, {6, 's', ":1.42", 0},
                                               {7, 's', ":1.9", 0}, {8, 'g', "s", 0}};
    append(stream, spec_message(2, 1, 11, call_reply, string_body("value")));
    const std::vector<SpecField> ping = {{1, 'o', "/", 0},     {2, 's', "org.freedesktop.DBus.Peer", 0},
                                         {3, 's', "Ping", 0},  {6, 's', ":1.42", 0},
                                         {7, 's', ":1.7", 0}};
    append(stream, spec_message(1, 0, 9, ping, {}));
    return stream;
}

// What the client must have sent once the whole stream is in.
std::vector<Byte> expected_client_stream() {
    std::vector<Byte> stream{};
    stream.push_back(0);
    append(stream, text_bytes("AUTH EXTERNAL\r\nDATA\r\nBEGIN\r\n", 28));
    append(stream, hello_by_the_specification(3));
    const std::vector<SpecField> call = {{1, 'o', "/org/example", 0}, {2, 's', "org.example.Store", 0},
                                         {3, 's', "Get", 0},          {6, 's', ":1.9", 0},
                                         {8, 'g', "s", 0}};
    append(stream, spec_message(1, 0, 1, call, string_body("key")));
    const std::vector<SpecField> add_match = {{1, 'o', "/org/freedesktop/DBus", 0},
                                              {2, 's', "org.freedesktop.DBus", 0},
                                              {3, 's', "AddMatch", 0},
                                              {6, 's', "org.freedesktop.DBus", 0},
                                              {8, 'g', "s", 0}};
    append(stream, spec_message(1, 0, 2, add_match, string_body("type='signal',member='NameAcquired'")));
    const std::vector<SpecField> pong = {{5, 'u', nullptr, 9}, {6, 's', ":1.7", 0}};
    append(stream, spec_message(2, 0, 4, pong, {}));
    return stream;
}

struct Client final {
    dbus::Connection connection{};
    Observed observed{};
    std::vector<Byte> sent{};

    void begin() {
        connection.begin(dbus::ConnectionRole::bus_client, events_of(observed));
        Vector<Byte> key{};
        dbus::Writer writer(key);
        writer.string("key");
        const dbus::CallTarget target{":1.9", "/org/example", "org.example.Store", "Get"};
        const OperationResult<u32> called =
            connection.call(target, writer.signature_written(), key.view(), dbus::ReplyHandler{&observed, &on_reply}, 0);
        CHECK(called.succeeded() && *called.value() == 1U);
        dbus::SignalRule rule{};
        rule.member = "NameAcquired";
        const OperationResult<u32> watched = connection.watch(rule, dbus::SignalHandler{&observed, &on_signal});
        CHECK(watched.succeeded());
        drain();
    }
    void drain() {
        const View<Byte> waiting = connection.outgoing();
        append(sent, to_std(waiting));
        connection.sent(waiting.count());
    }
};

void check_finished(const Client& client) {
    CHECK(client.connection.phase() == dbus::ConnectionPhase::ready);
    CHECK(client.observed.ready == 1 && std::strcmp(client.observed.unique, ":1.42") == 0);
    CHECK(same_text(client.connection.unique_name(), ":1.42"));
    CHECK(client.observed.signals == 1);
    CHECK(client.observed.replies == 1 && std::strcmp(client.observed.reply_text, "value") == 0);
    CHECK(client.observed.errors == 0 && client.observed.ended == 0);
    CHECK(client.sent == expected_client_stream());
}

void conversation_at_every_cut() {
    const std::vector<Byte> stream = recorded_bus_stream();
    for (usize cut = 0; cut <= stream.size(); ++cut) {
        Client client{};
        client.begin();
        CHECK(client.connection.receive(View<Byte>(stream.data(), cut)));
        client.drain();
        CHECK(client.connection.receive(View<Byte>(stream.data() + cut, stream.size() - cut)));
        client.drain();
        check_finished(client);
    }
    Client client{};
    client.begin();
    for (usize index = 0; index < stream.size(); ++index) {
        CHECK(client.connection.receive(View<Byte>(stream.data() + index, 1)));
        client.drain();
    }
    check_finished(client);
    // The end answers nothing more and says why once.
    client.connection.closed();
    CHECK(client.observed.ended == 1 && client.observed.end == dbus::ConnectionEnd::closed);
    CHECK(!client.connection.receive(View<Byte>(stream.data(), 1)));
}

void ends_and_refusals() {
    {
        // A call waiting at the end is answered with Disconnected, once.
        Client client{};
        client.begin();
        client.connection.closed();
        CHECK(client.observed.errors == 1);
        CHECK(std::strcmp(client.observed.error_name, "org.freedesktop.DBus.Error.Disconnected") == 0);
        CHECK(client.observed.ended == 1);
        client.connection.closed();
        CHECK(client.observed.errors == 1 && client.observed.ended == 1);
    }
    {
        // A forgotten call is not answered.
        dbus::Connection connection{};
        Observed observed{};
        connection.begin(dbus::ConnectionRole::bus_client, events_of(observed));
        const dbus::CallTarget target{":1.9", "/a", "org.x.Y", "Get"};
        const OperationResult<u32> called =
            connection.call(target, TextView{}, View<Byte>{}, dbus::ReplyHandler{&observed, &on_reply}, 0);
        CHECK(called.succeeded());
        connection.forget(*called.value());
        connection.closed();
        CHECK(observed.errors == 0 && observed.ended == 1);
    }
    {
        dbus::Connection connection{};
        Observed observed{};
        connection.begin(dbus::ConnectionRole::bus_client, events_of(observed));
        const std::vector<Byte> rejected = text_bytes("REJECTED EXTERNAL\r\n", 19);
        CHECK(!connection.receive(view_of(rejected)));
        CHECK(observed.end == dbus::ConnectionEnd::rejected && observed.ready == 0);
    }
    {
        dbus::Connection connection{};
        Observed observed{};
        connection.begin(dbus::ConnectionRole::bus_client, events_of(observed));
        const std::vector<Byte> garbage = text_bytes("HELLO THERE\r\n", 13);
        CHECK(!connection.receive(view_of(garbage)));
        CHECK(observed.end == dbus::ConnectionEnd::protocol_violation);
    }
    {
        // A line that never ends is refused past its bound.
        dbus::Connection connection{};
        Observed observed{};
        connection.begin(dbus::ConnectionRole::bus_client, events_of(observed));
        const std::vector<Byte> endless(dbus::maximum_auth_line_bytes + 1U, 'A');
        CHECK(!connection.receive(view_of(endless)));
        CHECK(observed.end == dbus::ConnectionEnd::protocol_violation);
    }
    {
        // A malformed message after authentication ends the connection.
        dbus::Connection connection{};
        Observed observed{};
        connection.begin(dbus::ConnectionRole::peer_client, events_of(observed));
        std::vector<Byte> stream = text_bytes(guid_line, sizeof guid_line - 1U);
        CHECK(connection.receive(view_of(stream)));
        CHECK(observed.ready == 1 && connection.phase() == dbus::ConnectionPhase::ready);
        std::vector<Byte> bad = spec_message(1, 0, 1, {{1, 'o', "/a", 0}, {3, 's', "Get", 0}}, {});
        bad[0] = 'q';
        CHECK(!connection.receive(view_of(bad)));
        CHECK(observed.end == dbus::ConnectionEnd::protocol_violation);
    }
    {
        // A call to no object gets UnknownObject; one asking no reply gets
        // nothing.
        dbus::Connection connection{};
        Observed observed{};
        connection.begin(dbus::ConnectionRole::peer_client, events_of(observed));
        std::vector<Byte> stream = text_bytes(guid_line, sizeof guid_line - 1U);
        append(stream, spec_message(1, 0, 5, {{1, 'o', "/x", 0}, {2, 's', "org.x.Y", 0}, {3, 's', "Get", 0}}, {}));
        append(stream, spec_message(1, 1, 6, {{1, 'o', "/x", 0}, {2, 's', "org.x.Y", 0}, {3, 's', "Get", 0}}, {}));
        CHECK(connection.receive(view_of(stream)));
        const std::vector<Byte> sent = to_std(connection.outgoing());
        const std::vector<Byte> lines = text_bytes("AUTH EXTERNAL\r\nBEGIN\r\n", 22);
        CHECK(sent.size() > lines.size() + 1U);
        const std::vector<Byte> answer(sent.begin() + 1 + static_cast<std::ptrdiff_t>(lines.size()), sent.end());
        dbus::MessageHeader header{};
        CHECK(dbus::parse_message(view_of(answer), header).succeeded());
        CHECK(header.type == dbus::MessageType::error && header.reply_serial == 5);
        CHECK(same_text(header.error_name, "org.freedesktop.DBus.Error.UnknownObject"));
    }
}

// ---- a client and a fake bus over a socket pair -----------------------------

struct FakeBus final {
    dbus::Bus bus{};
    Observed observed{};
    u32 hellos{0};
    u32 matches{0};
    u32 calls{0};
};

void fake_bus_called(void* const context, const dbus::Incoming& call) noexcept {
    FakeBus& fake = *static_cast<FakeBus*>(context);
    const dbus::MessageHeader& header = *call.header;
    const dbus::CallReturn answer = dbus::CallReturn::of(header);
    Vector<Byte> body{};
    dbus::Writer writer(body);
    if (header.member == TextView("Hello")) {
        ++fake.hellos;
        writer.string(":1.5");
        static_cast<void>(fake.bus.reply(answer, writer.signature_written(), body.view()));
        return;
    }
    if (header.member == TextView("AddMatch")) {
        ++fake.matches;
        static_cast<void>(fake.bus.reply(answer, TextView{}, View<Byte>{}));
        return;
    }
    ++fake.calls;
    dbus::Reader reader = call.body();
    TextView asked{};
    if (!reader.string(asked)) {
        static_cast<void>(fake.bus.reply_error(answer, "org.example.Error.Invalid", "a string, please"));
        return;
    }
    writer.string(asked);
    static_cast<void>(fake.bus.reply(answer, writer.signature_written(), body.view()));
    // Then a signal to everyone.
    static_cast<void>(fake.bus.emit("/org/example", "org.example.Echo", "Echoed", TextView{}, writer.signature_written(),
                                    body.view()));
}

void client_against_a_fake_bus() {
    stxlib::io::LoopLimits limits{};
    limits.streams = 4;
    limits.lanes = 4;
    limits.lane_bytes = 256; // small lanes: messages go in several sends
    // The buses and what they report outlive the loop, which raises the
    // last ended events as it goes.
    FakeBus fake{};
    dbus::Bus client{};
    Observed observed{};
    OperationResult<stxlib::io::Loop> made = stxlib::io::Loop::create(limits);
    CHECK(made.succeeded());
    if (made.failed()) return;
    stxlib::io::Loop loop = static_cast<OperationResult<stxlib::io::Loop>&&>(made).take_value();
    OperationResult<stxlib::io::StreamPair> pair = loop.open_pair(dbus::Bus::stream_options(), client.stream_events(),
                                                                  dbus::Bus::stream_options(), fake.bus.stream_events());
    CHECK(pair.succeeded());
    if (pair.failed()) return;
    fake.bus.attach(loop, (*pair.value()).second, dbus::ConnectionRole::server, events_of(fake.observed), 1024);
    fake.bus.serve_objects(dbus::MethodHandler{&fake, &fake_bus_called});
    client.attach(loop, (*pair.value()).first, dbus::ConnectionRole::bus_client, events_of(observed), 1024);
    dbus::SignalRule rule{};
    rule.interface = "org.example.Echo";
    CHECK(client.watch(rule, dbus::SignalHandler{&observed, &on_signal}).succeeded());
    // A long argument: its message spans several lanes.
    std::vector<char> long_text(3000, 'x');
    Vector<Byte> body{};
    dbus::Writer writer(body);
    writer.string(text_of(long_text.data(), long_text.size()));
    const dbus::CallTarget target{"org.example", "/org/example", "org.example.Echo", "Say"};
    CHECK(client.call(target, writer.signature_written(), body.view(), dbus::ReplyHandler{&observed, &on_reply}, 0)
              .succeeded());
    for (u32 pass = 0; pass < 2000 && (observed.replies == 0 || observed.signals == 0); ++pass) {
        CHECK(loop.serve(stxlib::io::Wait::poll).succeeded());
    }
    CHECK(observed.ready == 1 && std::strcmp(observed.unique, ":1.5") == 0);
    CHECK(fake.hellos == 1 && fake.matches == 1 && fake.calls == 1);
    CHECK(observed.replies == 1 && std::strlen(observed.reply_text) == sizeof observed.reply_text - 1U);
    CHECK(observed.signals == 1);
    // The bus goes; the client hears the end once.
    fake.bus.close();
    for (u32 pass = 0; pass < 200 && observed.ended == 0; ++pass) {
        CHECK(loop.serve(stxlib::io::Wait::poll).succeeded());
    }
    CHECK(observed.ended == 1 && observed.end == dbus::ConnectionEnd::closed);
    CHECK(!client.open_now());
}

// ---- a watched sender is checked here ---------------------------------------

// One message from `sender` to the client (":1.42"), fed to it. A signal
// when `reply_serial` is 0, else a method return; `body` is one string, or
// three for NameOwnerChanged when `third` is given.
void deliver_to(dbus::Connection& client, const dbus::MessageType type, const u32 serial, const u32 reply_serial,
                const char* const sender, const char* const interface, const char* const member,
                const char* const first, const char* const second, const char* const third) {
    Vector<Byte> body{};
    dbus::Writer writer(body);
    // The arguments are C strings (nullptr for none); the writer and the fields take TextView.
    const auto view_of = [](const char* const bytes) { return text_of(bytes, std::strlen(bytes)); };
    if (first != nullptr) writer.string(view_of(first));
    if (second != nullptr) writer.string(view_of(second));
    if (third != nullptr) writer.string(view_of(third));
    dbus::MessageFields fields{};
    fields.type = type;
    fields.serial = serial;
    fields.reply_serial = reply_serial;
    fields.destination = ":1.42";
    fields.sender = view_of(sender);
    if (type == dbus::MessageType::signal) {
        fields.path = "/org/example/request";
        fields.interface = view_of(interface);
        fields.member = view_of(member);
    }
    Vector<Byte> message{};
    CHECK(dbus::compose_message(fields, writer.signature_written(), body.view(), message).succeeded());
    CHECK(client.receive(message.view()));
}

void forged_or_genuine(dbus::Connection& client, const u32 serial, const char* const sender) {
    deliver_to(client, dbus::MessageType::signal, serial, 0U, sender, "org.example.Request", "Response", "done",
               nullptr, nullptr);
}

// The serial of the client's waiting call to `member`, read from what it
// has to send; the bytes are then taken as sent. The messages start after
// the client's last authentication line, BEGIN, when it is still waiting.
u32 sent_call_serial(dbus::Connection& client, const char* const member) {
    u32 found = 0U;
    const View<Byte> waiting = client.outgoing();
    const char begin[] = "BEGIN\r\n";
    const usize begin_count = sizeof begin - 1U;
    usize at = 0;
    for (usize line = 0; line + begin_count <= waiting.count(); ++line) {
        if (std::memcmp(waiting.from(line).first(begin_count).data(), begin, begin_count) == 0) {
            at = line + begin_count;
            break;
        }
    }
    while (at < waiting.count()) {
        const OperationResult<usize> size = dbus::message_size(waiting.from(at));
        CHECK(size.succeeded());
        if (size.failed()) break;
        dbus::MessageHeader header{};
        CHECK(dbus::parse_message(waiting.from(at).first(*size.value()), header).succeeded());
        if (header.type == dbus::MessageType::method_call && same_text(header.member, member)) found = header.serial;
        at += *size.value();
    }
    client.sent(waiting.count());
    return found;
}

// The class: a signal a watch names a sender for reaches it only from that
// sender as the bus stamps it, whoever else addresses it to us. Negative
// controls: an unnamed sender's watch takes anything; a forged owner change
// is ignored.
void watched_senders_are_checked_here() {
    dbus::Connection client{};
    Observed observed{};
    client.begin(dbus::ConnectionRole::bus_client, events_of(observed));
    client.sent(client.outgoing().count());
    std::vector<Byte> greeting = text_bytes("DATA\r\n", 6);
    append(greeting, text_bytes(guid_line, sizeof guid_line - 1U));
    CHECK(client.receive(view_of(greeting)));
    const u32 hello = sent_call_serial(client, "Hello");
    deliver_to(client, dbus::MessageType::method_return, 1U, hello, "org.freedesktop.DBus", nullptr, nullptr, ":1.42",
               nullptr, nullptr);
    CHECK(client.phase() == dbus::ConnectionPhase::ready);

    dbus::SignalRule rule{};
    rule.sender = "org.example.Portal";
    rule.interface = "org.example.Request";
    rule.member = "Response";
    CHECK(client.watch(rule, dbus::SignalHandler{&observed, &on_signal}).succeeded());
    const u32 owner_call = sent_call_serial(client, "GetNameOwner");
    CHECK(owner_call != 0U);
    // Before the bus has said who owns the name, nobody's signal is taken.
    forged_or_genuine(client, 2U, ":1.77");
    CHECK(observed.signals == 0);
    deliver_to(client, dbus::MessageType::method_return, 3U, owner_call, "org.freedesktop.DBus", nullptr, nullptr,
               ":1.77", nullptr, nullptr);
    // Another peer's, addressed to us, is refused; the owner's is taken.
    forged_or_genuine(client, 4U, ":1.66");
    CHECK(observed.signals == 0);
    forged_or_genuine(client, 5U, ":1.77");
    CHECK(observed.signals == 1);
    // An owner change sent by a peer is no owner change.
    deliver_to(client, dbus::MessageType::signal, 6U, 0U, ":1.66", "org.freedesktop.DBus", "NameOwnerChanged",
               "org.example.Portal", ":1.77", ":1.66");
    forged_or_genuine(client, 7U, ":1.66");
    CHECK(observed.signals == 1);
    // The bus's is: the old owner is refused, the new one taken.
    deliver_to(client, dbus::MessageType::signal, 8U, 0U, "org.freedesktop.DBus", "org.freedesktop.DBus",
               "NameOwnerChanged", "org.example.Portal", ":1.77", ":1.88");
    forged_or_genuine(client, 9U, ":1.77");
    CHECK(observed.signals == 1);
    forged_or_genuine(client, 10U, ":1.88");
    CHECK(observed.signals == 2);
    // The name lost: nobody's signal is taken.
    deliver_to(client, dbus::MessageType::signal, 11U, 0U, "org.freedesktop.DBus", "org.freedesktop.DBus",
               "NameOwnerChanged", "org.example.Portal", ":1.88", "");
    forged_or_genuine(client, 12U, ":1.88");
    CHECK(observed.signals == 2);

    // A unique sender is compared as written, and asks the bus nothing.
    dbus::Connection unique_client{};
    Observed unique_observed{};
    unique_client.begin(dbus::ConnectionRole::bus_client, events_of(unique_observed));
    unique_client.sent(unique_client.outgoing().count());
    CHECK(unique_client.receive(view_of(greeting)));
    const u32 unique_hello = sent_call_serial(unique_client, "Hello");
    deliver_to(unique_client, dbus::MessageType::method_return, 1U, unique_hello, "org.freedesktop.DBus", nullptr,
               nullptr, ":1.42", nullptr, nullptr);
    dbus::SignalRule named{};
    named.sender = ":1.99";
    named.interface = "org.example.Request";
    CHECK(unique_client.watch(named, dbus::SignalHandler{&unique_observed, &on_signal}).succeeded());
    CHECK(sent_call_serial(unique_client, "GetNameOwner") == 0U);
    forged_or_genuine(unique_client, 2U, ":1.98");
    CHECK(unique_observed.signals == 0);
    forged_or_genuine(unique_client, 3U, ":1.99");
    CHECK(unique_observed.signals == 1);
    // Negative control: a watch that names no sender takes any peer's.
    dbus::SignalRule anyone{};
    anyone.interface = "org.example.Request";
    CHECK(unique_client.watch(anyone, dbus::SignalHandler{&unique_observed, &on_signal}).succeeded());
    forged_or_genuine(unique_client, 4U, ":1.98");
    CHECK(unique_observed.signals == 2);
}

void addresses() {
    dbus::BusAddress entries[4]{};
    const OperationResult<usize> one =
        dbus::parse_bus_address("unix:path=/run/user/1000/bus", stxlib::MutableView<dbus::BusAddress>(entries));
    CHECK(one.succeeded() && *one.value() == 1U);
    CHECK(same_text(entries[0].name(), "/run/user/1000/bus") && !entries[0].abstract_name);
    const OperationResult<usize> mixed = dbus::parse_bus_address(
        "tcp:host=localhost,port=1;unix:abstract=/tmp/dbus-Ab%2c,guid=0123;unix:path=/tmp/a%20b",
        stxlib::MutableView<dbus::BusAddress>(entries));
    CHECK(mixed.succeeded() && *mixed.value() == 2U);
    CHECK(entries[0].abstract_name && entries[0].count == 14U && entries[0].bytes[0] == 0);
    CHECK(std::memcmp(entries[0].bytes + 1, "/tmp/dbus-Ab,", 13) == 0);
    CHECK(same_text(entries[1].name(), "/tmp/a b"));
    stxlib::MutableView<dbus::BusAddress> out(entries);
    CHECK(dbus::parse_bus_address("unix", out).failed());
    CHECK(dbus::parse_bus_address("unix:path", out).failed());
    CHECK(dbus::parse_bus_address("unix:path=/a%zz", out).failed());
    CHECK(dbus::parse_bus_address("unix:path=/a,path=/b", out).failed());
    CHECK(dbus::parse_bus_address("unix:path=/a%00b", out).failed());
    const OperationResult<usize> none = dbus::parse_bus_address("tcp:host=x,port=1", out);
    CHECK(none.succeeded() && *none.value() == 0U);
}

} // namespace

int main() {
    basic_types_match_the_layout();
    containers_match_the_layout();
    dict_entries_hold_any_value();
    writer_misuse_is_refused();
    names_and_signatures();
    malformed_values_are_refused();
    messages_match_the_layout();
    every_truncation_is_refused();
    conversation_at_every_cut();
    ends_and_refusals();
    client_against_a_fake_bus();
    watched_senders_are_checked_here();
    addresses();
    return stxlib_tests::finish("stxlib_dbus_tests");
}
