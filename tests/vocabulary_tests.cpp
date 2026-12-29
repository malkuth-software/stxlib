// Tests of the owned vocabulary: views, text, buffers, identities, handles,
// results and the error record (identities: include/stxlib/identity.hpp;
// handles: include/stxlib/handle.hpp). Tested, not proved (proofs/REPORT.md).

#include "stxlib/boundary.hpp"

#include "test_support.hpp"

#include <cstring>

namespace {

using stxlib::usize;

void views_borrow_and_bound() {
    int numbers[4] = {1, 2, 3, 4};
    const stxlib::View<int> all(numbers);
    CHECK(all.count() == 4);
    CHECK(all[2] == 3);
    const stxlib::View<int> tail = all.from(1);
    CHECK(tail.count() == 3 && tail[0] == 2);
    CHECK(all.from(4).empty());
    CHECK(all.first(0).empty());
    const stxlib::MutableView<int> writable(numbers);
    writable[0] = 10;
    CHECK(numbers[0] == 10);
    CHECK(writable.read_only()[0] == 10);
    const stxlib::View<int> none;
    CHECK(none.empty() && none.data() == nullptr);
}

void literals_and_validation() {
    const stxlib::TextView greeting = "grüße";
    CHECK(greeting.count() == 7);
    CHECK(greeting == stxlib::TextView("grüße"));
    CHECK(greeting != stxlib::TextView("gruesse"));
    static_assert(stxlib::detail::utf8_well_formed("\xe2\x82\xac", 3), "the euro sign");
    static_assert(!stxlib::detail::utf8_well_formed("\xc0\x80", 2), "an overlong NUL");
    static_assert(!stxlib::detail::utf8_well_formed("\xed\xa0\x80", 3), "a surrogate");
    static_assert(!stxlib::detail::utf8_well_formed("\xf4\x90\x80\x80", 4), "above U+10FFFF");

    const char valid[] = {'a', static_cast<char>(0xc3), static_cast<char>(0xa9)};
    const stxlib::OperationResult<stxlib::TextView> accepted = stxlib::validate_utf8(valid, sizeof(valid));
    CHECK(accepted.succeeded());
    CHECK((*accepted.value()).count() == 3);

    const char invalid[] = {'a', 'b', static_cast<char>(0xff), 'c'};
    const stxlib::OperationResult<stxlib::TextView> refused = stxlib::validate_utf8(invalid, sizeof(invalid));
    CHECK(refused.failed());
    CHECK((*refused.error()).kind() == stxlib::ErrorKind::invalid_argument);
    CHECK((*refused.error()).code() == 2);

    const char cut[] = {'a', static_cast<char>(0xe2), static_cast<char>(0x82)};
    const stxlib::OperationResult<stxlib::TextView> cut_off = stxlib::validate_utf8(cut, sizeof(cut));
    CHECK(cut_off.failed() && (*cut_off.error()).code() == 1);

    CHECK(stxlib::validate_utf8(nullptr, 0).succeeded());
}

// TextView equality against a byte-by-byte reference, at every length up to three blocks and
// a difference at every position, as a low and as a high bit, in the second view or the first:
// the class is a block, word or tail boundary that skips or over-reads a byte
// (detail::bytes_equal's 16-byte blocks and overlapping-word tail). The views sit at odd
// offsets of their buffers, so no length is aligned. Equality in constant evaluation is the
// byte loop, checked by the static_asserts.
static_assert(stxlib::TextView("abc") == stxlib::TextView("abc"));
static_assert(stxlib::TextView("abc") != stxlib::TextView("abd"));
static_assert(stxlib::TextView("") == stxlib::TextView(""));

void text_equality_at_every_boundary() {
    constexpr usize longest = 49;
    char left[longest + 3]{};
    char right[longest + 3]{};
    for (usize index = 0; index < longest + 3; ++index) {
        left[index] = static_cast<char>('a' + index % 23);
        right[index] = left[index];
    }
    usize wrong = 0;
    for (usize count = 0; count <= longest; ++count) {
        const stxlib::TextView same_left = stxlib::detail::TextViewAccess::adopt_validated(left + 1, count);
        const stxlib::TextView same_right = stxlib::detail::TextViewAccess::adopt_validated(right + 1, count);
        if (!(same_left == same_right)) ++wrong;
        for (usize at = 0; at < count; ++at) {
            const unsigned char flips[2] = {0x01, 0x40};
            for (const unsigned char flip : flips) {
                right[1 + at] = static_cast<char>(static_cast<unsigned char>(right[1 + at]) ^ flip);
                if (same_left == same_right) ++wrong;
                if (same_right == same_left) ++wrong;
                right[1 + at] = left[1 + at];
            }
        }
        // A difference just outside the views is not read.
        right[0] = 'Z';
        right[1 + count] = 'Z';
        if (!(same_left == same_right)) ++wrong;
        right[0] = left[0];
        right[1 + count] = left[1 + count];
    }
    CHECK(wrong == 0);
}

void strings_own_their_bytes() {
    char source[] = "copy me";
    const stxlib::OperationResult<stxlib::TextView> view = stxlib::validate_utf8(source, 7);
    CHECK(view.succeeded());
    stxlib::OperationResult<stxlib::Utf8String> copied = stxlib::Utf8String::copy_of(*view.value());
    CHECK(copied.succeeded());
    source[0] = 'X';
    const stxlib::Utf8String owned = static_cast<stxlib::OperationResult<stxlib::Utf8String>&&>(copied).take_value();
    CHECK(owned.view() == stxlib::TextView("copy me"));
    stxlib::OperationResult<stxlib::Utf8String> empty = stxlib::Utf8String::copy_of(stxlib::TextView());
    CHECK(empty.succeeded() && (*empty.value()).empty());
}

void buffers_zero_and_refuse() {
    stxlib::OperationResult<stxlib::Buffer<stxlib::u32>> made = stxlib::Buffer<stxlib::u32>::allocate_zeroed(100);
    CHECK(made.succeeded());
    stxlib::Buffer<stxlib::u32> buffer =
        static_cast<stxlib::OperationResult<stxlib::Buffer<stxlib::u32>>&&>(made).take_value();
    CHECK(buffer.count() == 100);
    bool all_zero = true;
    for (usize index = 0; index < buffer.count(); ++index) {
        if (buffer[index] != 0) all_zero = false;
    }
    CHECK(all_zero);
    buffer[99] = 7;
    stxlib::Buffer<stxlib::u32> moved(static_cast<stxlib::Buffer<stxlib::u32>&&>(buffer));
    CHECK(buffer.empty() && moved.count() == 100 && moved[99] == 7);
    moved.release();
    CHECK(moved.empty());

    stxlib::OperationResult<stxlib::Buffer<stxlib::u32>> none = stxlib::Buffer<stxlib::u32>::allocate_zeroed(0);
    CHECK(none.succeeded() && (*none.value()).empty());

    const stxlib::OperationResult<stxlib::Buffer<stxlib::u64>> huge =
        stxlib::Buffer<stxlib::u64>::allocate_zeroed(stxlib::usize_max / 4);
    CHECK(huge.failed() && (*huge.error()).kind() == stxlib::ErrorKind::limit_exceeded);
}

struct WidgetTag final {};

void identities_never_wrap() {
    stxlib::IdentityIssuer<WidgetTag> issuer;
    stxlib::OperationResult<stxlib::Identity<WidgetTag>> first = issuer.issue();
    stxlib::OperationResult<stxlib::Identity<WidgetTag>> second = issuer.issue();
    CHECK(first.succeeded() && (*first.value()).value() == 1);
    CHECK(second.succeeded() && (*second.value()).value() == 2);
    CHECK(!stxlib::Identity<WidgetTag>().present());

    stxlib::IdentityIssuer<WidgetTag> nearly = stxlib::IdentityIssuer<WidgetTag>::resume(stxlib::u64_max - 1);
    stxlib::OperationResult<stxlib::Identity<WidgetTag>> last = nearly.issue();
    CHECK(last.succeeded() && (*last.value()).value() == stxlib::u64_max);
    const stxlib::OperationResult<stxlib::Identity<WidgetTag>> refused = nearly.issue();
    CHECK(refused.failed() && (*refused.error()).kind() == stxlib::ErrorKind::limit_exceeded);
    CHECK(nearly.last_issued() == stxlib::u64_max);
}

int released_handles = 0;

struct TestHandleTraits final {
    static constexpr bool stxlib_handle_traits = true;
    using Value = int;
    static constexpr Value empty_value() noexcept { return -1; }
    static constexpr bool is_empty(const Value value) noexcept { return value < 0; }
    static void release(const Value) noexcept { released_handles = released_handles + 1; }
};

void handles_release_once() {
    released_handles = 0;
    {
        stxlib::UniqueHandle<TestHandleTraits> owner = stxlib::UniqueHandle<TestHandleTraits>::adopt(3);
        CHECK(owner.owns() && owner.get() == 3);
        const stxlib::UniqueHandle<TestHandleTraits> second(static_cast<stxlib::UniqueHandle<TestHandleTraits>&&>(owner));
        CHECK(!owner.owns() && second.owns());
    }
    CHECK(released_handles == 1);
    stxlib::UniqueHandle<TestHandleTraits> given = stxlib::UniqueHandle<TestHandleTraits>::adopt(5);
    const int value = given.relinquish();
    CHECK(value == 5 && !given.owns());
    CHECK(released_handles == 1);
}

void records_cut_at_whole_sequences() {
    // 199 ASCII bytes then a two-byte sequence: the sequence does not fit
    // in 200 bytes and is dropped whole.
    char text[201]{};
    std::memset(text, 'a', 199);
    text[199] = static_cast<char>(0xc3);
    text[200] = static_cast<char>(0xa9);
    const stxlib::OperationResult<stxlib::TextView> long_text = stxlib::validate_utf8(text, 201);
    CHECK(long_text.succeeded());
    const stxlib::ErrorRecord record = stxlib::ErrorRecord::make(
        stxlib::ErrorKind::io_failure, "stxlib.tests.record",
        stxlib::ErrorDetail{.code = 9,
                            .foreign = stxlib::ForeignCode::of(stxlib::ForeignFamily::posix_errno, 5),
                            .message = *long_text.value()});
    CHECK(record.kind() == stxlib::ErrorKind::io_failure);
    CHECK(record.code() == 9);
    CHECK(record.foreign().present() && record.foreign().value() == 5);
    CHECK(record.message().count() == 199);
    CHECK(record.message_truncated());
    CHECK(record.operation().name() == stxlib::TextView("stxlib.tests.record"));
    CHECK(record.exception_type().empty());
    CHECK(!record.shadow().present());

    const stxlib::OperationResult<stxlib::TextView> exact = stxlib::validate_utf8(text, 200 - 1);
    const stxlib::ErrorRecord fits = stxlib::ErrorRecord::make(stxlib::ErrorKind::io_failure, "stxlib.tests.record",
                                                               stxlib::ErrorDetail{.message = *exact.value()});
    CHECK(fits.message().count() == 199 && !fits.message_truncated());
    CHECK(fits.sequence() == record.sequence() + 1);
}

void kind_names_are_stable() {
    CHECK(stxlib::error_kind_name(stxlib::ErrorKind::invalid_argument) == stxlib::TextView("invalid_argument"));
    CHECK(stxlib::error_kind_name(stxlib::ErrorKind::internal_failure) == stxlib::TextView("internal_failure"));
    CHECK(stxlib::error_kind_name(static_cast<stxlib::ErrorKind>(999)) == stxlib::TextView("unknown"));
}

void results_hold_one_alternative() {
    const stxlib::OperationStatus good = stxlib::OperationStatus::success();
    CHECK(good.succeeded() && good.error() == nullptr);
    const stxlib::ErrorRecord record = stxlib::ErrorRecord::make(stxlib::ErrorKind::not_found, "stxlib.tests.result");
    const stxlib::OperationStatus bad = stxlib::OperationStatus::failure(record);
    CHECK(bad.failed() && (*bad.error()).kind() == stxlib::ErrorKind::not_found);

    stxlib::OperationResult<int> number = stxlib::OperationResult<int>::success(42);
    CHECK(number.succeeded() && *number.value() == 42 && number.error() == nullptr);
    CHECK(number.status().succeeded());
    stxlib::OperationResult<int> failed = stxlib::OperationResult<int>::failure(record);
    CHECK(failed.value() == nullptr && failed.status().failed());
    const stxlib::OperationResult<int> moved(static_cast<stxlib::OperationResult<int>&&>(failed));
    CHECK(moved.failed() && (*moved.error()).kind() == stxlib::ErrorKind::not_found);
}

} // namespace

int main() {
    views_borrow_and_bound();
    literals_and_validation();
    text_equality_at_every_boundary();
    strings_own_their_bytes();
    buffers_zero_and_refuse();
    identities_never_wrap();
    handles_release_once();
    records_cut_at_whole_sequences();
    kind_names_are_stable();
    results_hold_one_alternative();
    const int status = stxlib_tests::finish("stxlib vocabulary");
    return status;
}
