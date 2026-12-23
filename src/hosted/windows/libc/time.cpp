// Time (C17 7.27; Learn for the Microsoft names). time_t is 64-bit seconds
// since 1970 UTC; the calendar arithmetic is llvm-libc's
// (src/time/time_utils.h: mktime_internal, update_from_seconds) and strftime
// is llvm-libc's (src/time/strftime_core) in the C locale, with %z and %Z
// from the system's time zone.
//
// Local time is the system's time zone and its daylight saving rules
// (SystemTimeToTzSpecificLocalTime and back); the TZ environment variable is
// not read. mktime takes daylight saving time from the date: tm_isdst on input
// is not consulted. As in Microsoft's runtime, the valid range is 1970-01-01
// 00:00:00 UTC to 3000-12-31 23:59:59 UTC: outside it gmtime and localtime
// return null (errno EINVAL) and mktime returns -1. asctime and ctime write
// Microsoft's form, "Wed Jan 02 02:03:55 1980\n" (a two-digit day). clock is
// wall time since the library's first use in the process, in milliseconds.

#include "libc_internal.hpp"

#include "src/__support/CPP/string_view.h"
#include "src/stdio/printf_core/writer.h"
#include "src/time/strftime_core/converter.h"
#include "src/time/strftime_core/core_structs.h"
#include "src/time/strftime_core/parser.h"
#include "src/time/time_utils.h"

#include <string.h>
#include <sys/timeb.h>
#include <time.h>

namespace stxlib::windows_libc {

namespace {

namespace printf_core = LIBC_NAMESPACE::printf_core;
namespace strftime_core = LIBC_NAMESPACE::strftime_core;
namespace time_utils = LIBC_NAMESPACE::time_utils;
using printf_core::WriteMode;

constexpr WriteMode drop_mode = printf_core::Mode<WriteMode::FILL_BUFF_AND_DROP_OVERFLOW>::value;

// 1601-01-01 to 1970-01-01 in 100-nanosecond ticks.
constexpr int64_t epoch_ticks = 116444736000000000;
constexpr int64_t ticks_per_second = 10000000;
// 3000-12-31 23:59:59 UTC.
constexpr int64_t latest_time = 32535215999;

// ---- the time zone ---------------------------------------------------------------

struct Zone final {
    int32_t standard_bias_seconds;
    int32_t daylight_bias_seconds;
    int has_daylight;
    // A zone name is at most 32 UTF-16 units, three UTF-8 bytes each, and
    // its terminator.
    char standard_name[97];
    char daylight_name[97];
};

constinit Zone zone = {};
constinit int zone_daylight = 0;
constinit long zone_timezone = 0;
constinit long zone_dstbias = 0;
constinit char* zone_names[2] = {nullptr, nullptr};
constinit Lock zone_lock;
constinit INIT_ONCE zone_once = INIT_ONCE_STATIC_INIT;

void read_zone() noexcept {
    TIME_ZONE_INFORMATION information{};
    const DWORD result = GetTimeZoneInformation(&information);
    Zone fresh{};
    if (result != TIME_ZONE_ID_INVALID) {
        fresh.standard_bias_seconds = (information.Bias + information.StandardBias) * 60;
        fresh.daylight_bias_seconds = information.DaylightBias * 60;
        fresh.has_daylight = information.DaylightDate.wMonth != 0 ? 1 : 0;
        // A name that does not convert is empty, never unterminated.
        if (WideCharToMultiByte(CP_UTF8, 0, information.StandardName, -1, fresh.standard_name,
                                sizeof(fresh.standard_name), nullptr, nullptr) <= 0) {
            fresh.standard_name[0] = '\0';
        }
        if (WideCharToMultiByte(CP_UTF8, 0, information.DaylightName, -1, fresh.daylight_name,
                                sizeof(fresh.daylight_name), nullptr, nullptr) <= 0) {
            fresh.daylight_name[0] = '\0';
        }
    }
    Hold hold(zone_lock);
    zone = fresh;
    zone_timezone = fresh.standard_bias_seconds;
    zone_daylight = fresh.has_daylight;
    zone_dstbias = fresh.daylight_bias_seconds;
    zone_names[0] = zone.standard_name;
    zone_names[1] = zone.daylight_name;
}

BOOL CALLBACK first_zone(INIT_ONCE* const once, void* const parameter, void** const context) {
    static_cast<void>(once);
    static_cast<void>(parameter);
    static_cast<void>(context);
    read_zone();
    return TRUE;
}

void ensure_zone() noexcept {
    static_cast<void>(InitOnceExecuteOnce(&zone_once, &first_zone, nullptr, nullptr));
}

// ---- conversions -----------------------------------------------------------------

FILETIME filetime_of(const int64_t ticks) noexcept {
    FILETIME time{};
    time.dwLowDateTime = static_cast<DWORD>(static_cast<uint64_t>(ticks) & 0xFFFFFFFFu);
    time.dwHighDateTime = static_cast<DWORD>(static_cast<uint64_t>(ticks) >> 32);
    return time;
}

int64_t ticks_of(const FILETIME& time) noexcept {
    const int64_t ticks =
        static_cast<int64_t>((static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime);
    return ticks;
}

bool in_range(const int64_t seconds) noexcept {
    const bool result = seconds >= 0 && seconds <= latest_time;
    return result;
}

// UTC seconds to local seconds; dst set when daylight saving time applies.
bool local_of(const int64_t utc, int64_t& local, bool& dst) noexcept {
    ensure_zone();
    const FILETIME utc_file = filetime_of(utc * ticks_per_second + epoch_ticks);
    SYSTEMTIME utc_system{};
    SYSTEMTIME local_system{};
    FILETIME local_file{};
    if (FileTimeToSystemTime(&utc_file, &utc_system) == FALSE ||
        SystemTimeToTzSpecificLocalTime(nullptr, &utc_system, &local_system) == FALSE ||
        SystemTimeToFileTime(&local_system, &local_file) == FALSE) {
        set_errno_from_last_error();
        return false;
    }
    local = (ticks_of(local_file) - epoch_ticks) / ticks_per_second;
    int32_t standard = 0;
    {
        Hold hold(zone_lock);
        standard = zone.standard_bias_seconds;
    }
    dst = (utc - local) != standard;
    return true;
}

// Local seconds to UTC seconds.
bool utc_of(const int64_t local, int64_t& utc) noexcept {
    ensure_zone();
    if (local < -86400 * 2 || local > latest_time + 86400 * 2) return false;
    const FILETIME local_file = filetime_of(local * ticks_per_second + epoch_ticks);
    SYSTEMTIME local_system{};
    SYSTEMTIME utc_system{};
    FILETIME utc_file{};
    if (FileTimeToSystemTime(&local_file, &local_system) == FALSE ||
        TzSpecificLocalTimeToSystemTime(nullptr, &local_system, &utc_system) == FALSE ||
        SystemTimeToFileTime(&utc_system, &utc_file) == FALSE) {
        set_errno_from_last_error();
        return false;
    }
    utc = (ticks_of(utc_file) - epoch_ticks) / ticks_per_second;
    return true;
}

errno_t broken_down(const int64_t seconds, tm* const result, const bool local) noexcept {
    if (result == nullptr) invalid_parameter();
    memset(result, 0xFF, sizeof(*result));
    if (!in_range(seconds)) return EINVAL;
    int64_t shown = seconds;
    bool dst = false;
    if (local && !local_of(seconds, shown, dst)) return EINVAL;
    const LIBC_NAMESPACE::ErrorOr<int> status = time_utils::update_from_seconds(shown, result);
    if (!status) return EINVAL;
    (*result).tm_isdst = dst ? 1 : 0;
    return 0;
}

int64_t make_time(tm* const time, const bool local) noexcept {
    if (time == nullptr) invalid_parameter();
    const LIBC_NAMESPACE::cpp::optional<time_t> seconds = time_utils::mktime_internal(time);
    if (!seconds) {
        set_errno(EINVAL);
        return -1;
    }
    int64_t utc = *seconds;
    if (local && !utc_of(*seconds, utc)) {
        set_errno(EINVAL);
        return -1;
    }
    if (!in_range(utc)) {
        set_errno(EINVAL);
        return -1;
    }
    tm normalized{};
    if (broken_down(utc, &normalized, local) != 0) {
        set_errno(EINVAL);
        return -1;
    }
    *time = normalized;
    return utc;
}

constinit thread_local tm shared_tm = {};
constinit thread_local char shared_text[26] = {};

constexpr const char* day_names[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
constexpr const char* month_names[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

void two_digits(char* const out, const int value) noexcept {
    out[0] = static_cast<char>('0' + value / 10 % 10);
    out[1] = static_cast<char>('0' + value % 10);
}

errno_t format_asctime(char* const buffer, const size_t size, const tm* const time) noexcept {
    if (buffer == nullptr || size == 0) invalid_parameter();
    buffer[0] = '\0';
    if (time == nullptr || size < 26) invalid_parameter();
    const tm& value = *time;
    const int year = value.tm_year + 1900;
    if (value.tm_wday < 0 || value.tm_wday > 6 || value.tm_mon < 0 || value.tm_mon > 11 || value.tm_mday < 1 ||
        value.tm_mday > 31 || value.tm_hour < 0 || value.tm_hour > 23 || value.tm_min < 0 || value.tm_min > 59 ||
        value.tm_sec < 0 || value.tm_sec > 60 || year < 1000 || year > 9999) {
        invalid_parameter();
    }
    char* out = buffer;
    memcpy(out, day_names[value.tm_wday], 3);
    out[3] = ' ';
    memcpy(out + 4, month_names[value.tm_mon], 3);
    out[7] = ' ';
    two_digits(out + 8, value.tm_mday);
    out[10] = ' ';
    two_digits(out + 11, value.tm_hour);
    out[13] = ':';
    two_digits(out + 14, value.tm_min);
    out[16] = ':';
    two_digits(out + 17, value.tm_sec);
    out[19] = ' ';
    two_digits(out + 20, year / 100);
    two_digits(out + 22, year % 100);
    out[24] = '\n';
    out[25] = '\0';
    return 0;
}

// %z and %Z: the zone's offset and name for the time's daylight state.
template <WriteMode mode>
int convert_zone(printf_core::Writer<mode>& writer, const strftime_core::FormatSection& section,
                 const tm* const time) noexcept {
    ensure_zone();
    Zone current{};
    {
        Hold hold(zone_lock);
        current = zone;
    }
    const bool dst = (*time).tm_isdst > 0;
    if (section.conv_name == 'Z') {
        if ((*time).tm_isdst < 0) return 0;
        const char* const name = dst ? current.daylight_name : current.standard_name;
        const int result = writer.write(LIBC_NAMESPACE::cpp::string_view(name, strlen(name)));
        return result;
    }
    if ((*time).tm_isdst < 0) return 0;
    int32_t bias = current.standard_bias_seconds;
    if (dst) bias = bias + current.daylight_bias_seconds;
    const int32_t offset = -bias / 60;
    const int32_t magnitude = offset < 0 ? -offset : offset;
    char text[5];
    text[0] = offset < 0 ? '-' : '+';
    two_digits(text + 1, static_cast<int>(magnitude / 60));
    two_digits(text + 3, static_cast<int>(magnitude % 60));
    const int result = writer.write(LIBC_NAMESPACE::cpp::string_view(text, 5));
    return result;
}

// strftime into at most size bytes with the terminator; 0 when it does not
// fit (C17 7.27.3.5).
size_t format_time(char* const buffer, const size_t size, const char* const text, const tm* const time) noexcept {
    if (buffer == nullptr || text == nullptr || time == nullptr) invalid_parameter();
    if (size == 0) return 0;
    printf_core::DropOverflowBuffer sink(buffer, size);
    printf_core::Writer<drop_mode> writer(sink);
    strftime_core::Parser parser(text);
    for (strftime_core::FormatSection section = parser.get_next_section(); !section.raw_string.empty();
         section = parser.get_next_section()) {
        int result = 0;
        if (!section.has_conv) {
            result = writer.write(section.raw_string);
        } else if (section.conv_name == 'z' || section.conv_name == 'Z') {
            result = convert_zone(writer, section, time);
        } else {
            result = strftime_core::convert(&writer, section, time);
        }
        if (result < 0) {
            buffer[0] = '\0';
            set_errno(EINVAL);
            return 0;
        }
    }
    const size_t length = writer.get_chars_written();
    if (length >= size) {
        buffer[0] = '\0';
        set_errno(ERANGE);
        return 0;
    }
    buffer[length] = '\0';
    return length;
}

constinit int64_t clock_start = 0;
constinit INIT_ONCE clock_once = INIT_ONCE_STATIC_INIT;

int64_t now_ticks() noexcept {
    FILETIME now{};
    GetSystemTimePreciseAsFileTime(&now);
    return ticks_of(now);
}

BOOL CALLBACK start_clock(INIT_ONCE* const once, void* const parameter, void** const context) {
    static_cast<void>(once);
    static_cast<void>(parameter);
    static_cast<void>(context);
    clock_start = now_ticks();
    return TRUE;
}

}  // namespace

int64_t seconds_from_filetime(const FILETIME& time) noexcept {
    const int64_t seconds = (ticks_of(time) - epoch_ticks) / ticks_per_second;
    return seconds;
}

FILETIME filetime_from_seconds(const int64_t seconds) noexcept {
    const FILETIME time = filetime_of(seconds * ticks_per_second + epoch_ticks);
    return time;
}

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

clock_t __cdecl clock(void) {
    static_cast<void>(InitOnceExecuteOnce(&libc::clock_once, &libc::start_clock, nullptr, nullptr));
    const int64_t elapsed = (libc::now_ticks() - libc::clock_start) / 10000;
    if (elapsed > 0x7FFFFFFF) return static_cast<clock_t>(-1);
    return static_cast<clock_t>(elapsed);
}

__time64_t __cdecl _time64(__time64_t* const result) {
    const __time64_t now = (libc::now_ticks() - libc::epoch_ticks) / libc::ticks_per_second;
    if (result != nullptr) *result = now;
    return now;
}

double __cdecl _difftime64(const __time64_t later, const __time64_t earlier) {
    const double difference = static_cast<double>(later - earlier);
    return difference;
}

__time64_t __cdecl _mktime64(struct tm* const time) {
    const __time64_t result = libc::make_time(time, true);
    return result;
}

__time64_t __cdecl _mkgmtime64(struct tm* const time) {
    const __time64_t result = libc::make_time(time, false);
    return result;
}

errno_t __cdecl _gmtime64_s(struct tm* const result, const __time64_t* const time) {
    if (result == nullptr || time == nullptr) libc::invalid_parameter();
    const errno_t status = libc::broken_down(*time, result, false);
    if (status != 0) libc::set_errno(status);
    return status;
}

errno_t __cdecl _localtime64_s(struct tm* const result, const __time64_t* const time) {
    if (result == nullptr || time == nullptr) libc::invalid_parameter();
    const errno_t status = libc::broken_down(*time, result, true);
    if (status != 0) libc::set_errno(status);
    return status;
}

struct tm* __cdecl _gmtime64(const __time64_t* const time) {
    if (_gmtime64_s(&libc::shared_tm, time) != 0) return nullptr;
    return &libc::shared_tm;
}

struct tm* __cdecl _localtime64(const __time64_t* const time) {
    if (_localtime64_s(&libc::shared_tm, time) != 0) return nullptr;
    return &libc::shared_tm;
}

errno_t __cdecl asctime_s(char* const buffer, const size_t size, const struct tm* const time) {
    const errno_t status = libc::format_asctime(buffer, size, time);
    return status;
}

char* __cdecl asctime(const struct tm* const time) {
    static_cast<void>(libc::format_asctime(libc::shared_text, sizeof(libc::shared_text), time));
    return libc::shared_text;
}

char* __cdecl _ctime64(const __time64_t* const time) {
    struct tm* const local = _localtime64(time);
    if (local == nullptr) return nullptr;
    char* const text = asctime(local);
    return text;
}

int __cdecl _timespec64_get(struct timespec* const result, const int base) {
    if (result == nullptr) libc::invalid_parameter();
    if (base != TIME_UTC) return 0;
    const int64_t ticks = libc::now_ticks() - libc::epoch_ticks;
    (*result).tv_sec = ticks / libc::ticks_per_second;
    (*result).tv_nsec = static_cast<long>(ticks % libc::ticks_per_second * 100);
    return base;
}

size_t __cdecl strftime(char* const buffer, const size_t size, const char* const format, const struct tm* const time) {
    const size_t length = libc::format_time(buffer, size, format, time);
    return length;
}

size_t __cdecl _strftime_l(char* const buffer, const size_t size, const char* const format,
                           const struct tm* const time, const _locale_t locale) {
    static_cast<void>(locale);
    const size_t length = libc::format_time(buffer, size, format, time);
    return length;
}

size_t __cdecl wcsftime(wchar_t* const buffer, const size_t size, const wchar_t* const format,
                        const struct tm* const time) {
    if (buffer == nullptr || format == nullptr || time == nullptr) libc::invalid_parameter();
    if (size == 0) return 0;
    char* const narrow_format = libc::narrow(format);
    if (narrow_format == nullptr) {
        buffer[0] = L'\0';
        return 0;
    }
    // A UTF-8 result needs at most three bytes per UTF-16 unit; the room
    // is capped where the byte count would leave int's range.
    constexpr size_t largest_room = (0x7FFFFFFF - 1) / 3;
    const size_t room = size > largest_room ? largest_room : size;
    const size_t bytes = room * 3 + 1;
    char* const narrow_result = static_cast<char*>(libc::own_allocate(bytes));
    size_t units = 0;
    if (narrow_result != nullptr) {
        const size_t length = libc::format_time(narrow_result, bytes, narrow_format, time);
        if (length > 0) {
            const int converted = MultiByteToWideChar(CP_UTF8, 0, narrow_result, static_cast<int>(length) + 1,
                                                      buffer, static_cast<int>(room));
            units = converted > 0 ? static_cast<size_t>(converted) - 1 : 0;
        }
    } else {
        libc::set_errno(ENOMEM);
    }
    if (units == 0) buffer[0] = L'\0';
    libc::own_release(narrow_result);
    libc::own_release(narrow_format);
    return units;
}

void __cdecl _tzset(void) {
    libc::ensure_zone();
    libc::read_zone();
}

int* __cdecl __daylight(void) {
    libc::ensure_zone();
    return &libc::zone_daylight;
}

long* __cdecl __dstbias(void) {
    libc::ensure_zone();
    return &libc::zone_dstbias;
}

long* __cdecl __timezone(void) {
    libc::ensure_zone();
    return &libc::zone_timezone;
}

char** __cdecl __tzname(void) {
    libc::ensure_zone();
    return libc::zone_names;
}

errno_t __cdecl _get_daylight(int* const hours) {
    if (hours == nullptr) libc::invalid_parameter();
    *hours = *__daylight();
    return 0;
}

errno_t __cdecl _get_dstbias(long* const seconds) {
    if (seconds == nullptr) libc::invalid_parameter();
    *seconds = *__dstbias();
    return 0;
}

errno_t __cdecl _get_timezone(long* const seconds) {
    if (seconds == nullptr) libc::invalid_parameter();
    *seconds = *__timezone();
    return 0;
}

errno_t __cdecl _get_tzname(size_t* const length, char* const buffer, const size_t size, const int index) {
    if (length == nullptr || index < 0 || index > 1 || (buffer == nullptr && size != 0)) libc::invalid_parameter();
    const char* const name = __tzname()[index];
    const size_t needed = strlen(name) + 1;
    *length = needed;
    if (buffer == nullptr) return 0;
    if (needed > size) return ERANGE;
    memcpy(buffer, name, needed);
    return 0;
}

errno_t __cdecl _ftime64_s(struct __timeb64* const now) {
    if (now == nullptr) libc::invalid_parameter();
    libc::ensure_zone();
    const int64_t ticks = libc::now_ticks() - libc::epoch_ticks;
    const int64_t seconds = ticks / libc::ticks_per_second;
    (*now).time = seconds;
    (*now).millitm = static_cast<unsigned short>(ticks % libc::ticks_per_second / 10000);
    (*now).timezone = static_cast<short>(*__timezone() / 60);
    int64_t local = 0;
    bool dst = false;
    (*now).dstflag = static_cast<short>(libc::local_of(seconds, local, dst) && dst ? 1 : 0);
    return 0;
}

void __cdecl _ftime64(struct __timeb64* const now) {
    static_cast<void>(_ftime64_s(now));
}

}  // extern "C"
