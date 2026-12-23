// Streams: FILE and the unformatted stdio functions (C17 7.21; Learn's
// stdio pages for the Microsoft names) over the descriptor layer
// (descriptors.cpp).
//
// A stream is a descriptor, a buffer and a recursive lock. Buffering: stdin
// and files are fully buffered (4096 bytes, or setvbuf's); stdout is line
// buffered on a console and fully buffered otherwise; stderr is unbuffered.
// Before a read from stdin, stdout is flushed, so a prompt shows. Streams
// are binary, as descriptors are (descriptors.cpp): fopen's "t" and "b" are
// accepted and change nothing, and the wide functions read and write UTF-8
// (a character outside the BMP is two UTF-16 units: fgetwc returns the high
// surrogate and then the low one; fputwc holds a high surrogate until its
// low one comes).
//
// Streams are per image. Each image's open streams are flushed at that
// image's end: exit flushes the program's, and the first stream an image
// buffers registers a flush with the image's atexit (a DLL's runs at its
// DLL_PROCESS_DETACH). A process ending under way skips a stream another
// thread holds locked. fclose and freopen of a stream that is not this
// image's (another image's FILE, or not a FILE) are an invalid parameter:
// the process ends.
//
// Locks: a stream's lock, then list_lock, is the order fopen keeps (a
// thread may hold _lock_file's lock and open a stream). fflush(NULL) never
// waits for a stream's lock while it holds list_lock: it pins the listed
// streams, lets list_lock go, and flushes each; an fclose meanwhile leaves
// the freeing of its FILE to that flush.
//
// fopen's mode string (Learn, "fopen, _wfopen"): r, w, a, then + and any of
// b, t, x (C11 exclusive creation), c, n, N (not inherited), S, R, T, D
// (deleted on close); ", ccs=..." is accepted and ignored (every stream is
// UTF-8). The default sharing is _SH_DENYNO.

#include "libc_internal.hpp"

#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <string.h>
#include <sys/stat.h>

struct FILE {
    stxlib::windows_libc::RecursiveLock lock;
    int descriptor;
    unsigned flags;
    int buffer_mode;
    char* buffer;
    size_t capacity;
    // Reading: buffer[start, end) is unread. Writing: buffer[0, end) waits.
    size_t start;
    size_t end;
    unsigned char pushback[8];
    size_t pushback_count;
    wchar_t pending_low;
    wchar_t pending_high;
    wchar_t pushed_wide;
    FILE* next;
    FILE* previous;
    // Flushes of every stream holding this one (list_lock covers both), and
    // whether fclose has taken it off the list for the last of them to free.
    unsigned pins;
    bool retired;
};

namespace stxlib::windows_libc {

namespace {

enum StreamFlags : unsigned {
    open_stream = 1u << 0,
    readable = 1u << 1,
    writable = 1u << 2,
    reading = 1u << 3,
    writing = 1u << 4,
    at_end = 1u << 5,
    failed = 1u << 6,
    owns_buffer = 1u << 7,
    standard_stream = 1u << 8,
    mode_chosen = 1u << 9,
};

constexpr size_t default_capacity = 4096;

constinit FILE standard_streams[3] = {
    {RecursiveLock{}, 0, open_stream | readable | standard_stream, _IOFBF, nullptr, 0, 0, 0, {}, 0, 0, 0, 0, nullptr,
     nullptr, 0, false},
    {RecursiveLock{}, 1, open_stream | writable | standard_stream, _IOFBF, nullptr, 0, 0, 0, {}, 0, 0, 0, 0, nullptr,
     nullptr, 0, false},
    {RecursiveLock{}, 2, open_stream | writable | standard_stream | mode_chosen, _IONBF, nullptr, 0, 0, 0, {}, 0, 0, 0,
     0, nullptr, nullptr, 0, false},
};

constinit Lock list_lock;
constinit FILE* open_streams = nullptr;
constinit INIT_ONCE exit_flush_once = INIT_ONCE_STATIC_INIT;

void __cdecl flush_at_image_end() {
    flush_all_streams(true);
}

BOOL CALLBACK register_exit_flush(INIT_ONCE* const once, void* const parameter, void** const context) {
    static_cast<void>(once);
    static_cast<void>(parameter);
    static_cast<void>(context);
    static_cast<void>(atexit(&flush_at_image_end));
    return TRUE;
}

void ensure_exit_flush() noexcept {
    static_cast<void>(InitOnceExecuteOnce(&exit_flush_once, &register_exit_flush, nullptr, nullptr));
}

bool is_standard(const FILE* const stream) noexcept {
    const bool result = stream >= standard_streams && stream < standard_streams + 3;
    return result;
}

void link_stream(FILE* const stream) noexcept {
    Hold hold(list_lock);
    (*stream).previous = nullptr;
    (*stream).next = open_streams;
    if (open_streams != nullptr) (*open_streams).previous = stream;
    open_streams = stream;
}

// list_lock is held.
void unlink_unlocked(FILE* const stream) noexcept {
    if ((*stream).previous != nullptr) {
        (*(*stream).previous).next = (*stream).next;
    } else if (open_streams == stream) {
        open_streams = (*stream).next;
    }
    if ((*stream).next != nullptr) (*(*stream).next).previous = (*stream).previous;
    (*stream).next = nullptr;
    (*stream).previous = nullptr;
}

// Takes a closed stream off the list and frees it; while a flush of every
// stream has it pinned, that flush frees it instead.
void retire_stream(FILE* const stream) noexcept {
    bool free_now = false;
    {
        const Hold hold(list_lock);
        unlink_unlocked(stream);
        free_now = (*stream).pins == 0;
        (*stream).retired = !free_now;
    }
    if (free_now) own_release(stream);
}

// Ends the process unless stream is one of this image's: a standard stream
// or one on its list. Checked before a stream's lock or links are touched.
void require_owned(const FILE* const stream) noexcept {
    if (is_standard(stream)) return;
    const Hold hold(list_lock);
    for (const FILE* listed = open_streams; listed != nullptr; listed = (*listed).next) {
        if (listed == stream) return;
    }
    invalid_parameter();
}

// Chooses the standard output's buffering on first use: a console is line
// buffered, anything else fully.
void choose_mode(FILE& stream) noexcept {
    if ((stream.flags & mode_chosen) != 0) return;
    stream.flags = stream.flags | mode_chosen;
    if (stream.descriptor == 1 && is_standard(&stream) && _isatty(1) != 0) stream.buffer_mode = _IOLBF;
}

// Gives a buffered stream its buffer; with no memory for one, the stream
// becomes unbuffered.
void ensure_buffer(FILE& stream) noexcept {
    choose_mode(stream);
    if (stream.buffer_mode == _IONBF || stream.capacity != 0) return;
    char* const buffer = static_cast<char*>(own_zeroed(default_capacity, 1));
    if (buffer == nullptr) {
        stream.buffer_mode = _IONBF;
        return;
    }
    stream.buffer = buffer;
    stream.capacity = default_capacity;
    stream.flags = stream.flags | owns_buffer;
    ensure_exit_flush();
}

bool flush_pending_write(FILE& stream) noexcept {
    if ((stream.flags & writing) == 0 || stream.end == 0) return true;
    size_t done = 0;
    while (done < stream.end) {
        const int written = write_descriptor(stream.descriptor, stream.buffer + done, stream.end - done);
        if (written <= 0) {
            stream.flags = stream.flags | failed;
            stream.end = 0;
            return false;
        }
        done = done + static_cast<size_t>(written);
    }
    stream.end = 0;
    return true;
}

// Unread input is given back to the descriptor's position (a seek back by
// its length) so the position stays the stream's.
void drop_unread(FILE& stream) noexcept {
    if ((stream.flags & reading) == 0) return;
    const long long unread = static_cast<long long>(stream.end - stream.start + stream.pushback_count);
    if (unread != 0) static_cast<void>(_lseeki64(stream.descriptor, -unread, SEEK_CUR));
    stream.start = 0;
    stream.end = 0;
    stream.pushback_count = 0;
    stream.pending_low = 0;
    stream.pushed_wide = 0;
    stream.flags = stream.flags & ~static_cast<unsigned>(reading);
}

bool begin_write(FILE& stream) noexcept {
    if ((stream.flags & writable) == 0) {
        stream.flags = stream.flags | failed;
        set_errno(EBADF);
        return false;
    }
    if ((stream.flags & reading) != 0) drop_unread(stream);
    stream.flags = (stream.flags | writing) & ~static_cast<unsigned>(at_end);
    ensure_buffer(stream);
    return true;
}

bool begin_read(FILE& stream) noexcept {
    if ((stream.flags & readable) == 0) {
        stream.flags = stream.flags | failed;
        set_errno(EBADF);
        return false;
    }
    if ((stream.flags & writing) != 0) {
        if (!flush_pending_write(stream)) return false;
        stream.flags = stream.flags & ~static_cast<unsigned>(writing);
    }
    if (&stream == &standard_streams[0]) {
        FILE& output = standard_streams[1];
        if (output.lock.try_acquire()) {
            static_cast<void>(flush_pending_write(output));
            output.lock.release();
        }
    }
    stream.flags = stream.flags | reading;
    ensure_buffer(stream);
    return true;
}

bool write_bytes(FILE& stream, const char* const bytes, const size_t count) noexcept {
    if (count == 0) return true;
    if (!begin_write(stream)) return false;
    if (stream.buffer_mode == _IONBF || stream.capacity == 0) {
        size_t done = 0;
        while (done < count) {
            const int written = write_descriptor(stream.descriptor, bytes + done, count - done);
            if (written <= 0) {
                stream.flags = stream.flags | failed;
                return false;
            }
            done = done + static_cast<size_t>(written);
        }
        return true;
    }
    size_t done = 0;
    while (done < count) {
        size_t room = stream.capacity - stream.end;
        if (room == 0) {
            if (!flush_pending_write(stream)) return false;
            room = stream.capacity;
        }
        const size_t chunk = count - done < room ? count - done : room;
        memcpy(stream.buffer + stream.end, bytes + done, chunk);
        stream.end = stream.end + chunk;
        done = done + chunk;
    }
    if (stream.buffer_mode == _IOLBF && memchr(bytes, '\n', count) != nullptr) {
        if (!flush_pending_write(stream)) return false;
    }
    return true;
}

// Refills the buffer; false at the end of input or on an error (flags set).
bool refill(FILE& stream) noexcept {
    if (stream.capacity == 0) return false;
    const int read = read_descriptor(stream.descriptor, stream.buffer, stream.capacity);
    if (read < 0) {
        stream.flags = stream.flags | failed;
        return false;
    }
    if (read == 0) {
        stream.flags = stream.flags | at_end;
        return false;
    }
    stream.start = 0;
    stream.end = static_cast<size_t>(read);
    return true;
}

int read_byte(FILE& stream) noexcept {
    if (stream.pushback_count > 0) {
        stream.pushback_count = stream.pushback_count - 1;
        return stream.pushback[stream.pushback_count];
    }
    if (stream.start >= stream.end) {
        if (stream.capacity == 0) {
            unsigned char single = 0;
            const int read = read_descriptor(stream.descriptor, &single, 1);
            if (read < 0) stream.flags = stream.flags | failed;
            if (read == 0) stream.flags = stream.flags | at_end;
            if (read <= 0) return EOF;
            return single;
        }
        if (!refill(stream)) return EOF;
    }
    const unsigned char byte = static_cast<unsigned char>(stream.buffer[stream.start]);
    stream.start = stream.start + 1;
    return byte;
}

size_t read_bytes(FILE& stream, char* const out, const size_t count) noexcept {
    if (count == 0 || !begin_read(stream)) return 0;
    size_t done = 0;
    while (done < count && stream.pushback_count > 0) {
        stream.pushback_count = stream.pushback_count - 1;
        out[done] = static_cast<char>(stream.pushback[stream.pushback_count]);
        done = done + 1;
    }
    while (done < count) {
        if (stream.start < stream.end) {
            const size_t available = stream.end - stream.start;
            const size_t chunk = count - done < available ? count - done : available;
            memcpy(out + done, stream.buffer + stream.start, chunk);
            stream.start = stream.start + chunk;
            done = done + chunk;
            continue;
        }
        if (stream.capacity == 0 || count - done >= stream.capacity) {
            const int read = read_descriptor(stream.descriptor, out + done, count - done);
            if (read < 0) stream.flags = stream.flags | failed;
            if (read == 0) stream.flags = stream.flags | at_end;
            if (read <= 0) break;
            done = done + static_cast<size_t>(read);
            continue;
        }
        if (!refill(stream)) break;
    }
    return done;
}

struct Mode final {
    int flags;
    bool valid;
    bool can_read;
    bool can_write;
};

Mode parse_mode(const char* const text) noexcept {
    Mode mode{0, false, false, false};
    if (text == nullptr) return mode;
    const char* cursor = text;
    while (*cursor == ' ') cursor = cursor + 1;
    switch (*cursor) {
        case 'r': mode.flags = _O_RDONLY; mode.can_read = true; break;
        case 'w': mode.flags = _O_WRONLY | _O_CREAT | _O_TRUNC; mode.can_write = true; break;
        case 'a': mode.flags = _O_WRONLY | _O_CREAT | _O_APPEND; mode.can_write = true; break;
        default: return mode;
    }
    cursor = cursor + 1;
    for (; *cursor != '\0' && *cursor != ','; ++cursor) {
        switch (*cursor) {
            case '+':
                mode.flags = (mode.flags & ~(_O_RDONLY | _O_WRONLY)) | _O_RDWR;
                mode.can_read = true;
                mode.can_write = true;
                break;
            case 'b': mode.flags = mode.flags | _O_BINARY; break;
            case 't': mode.flags = mode.flags | _O_TEXT; break;
            case 'x': mode.flags = mode.flags | _O_EXCL; break;
            case 'N': mode.flags = mode.flags | 0x0080; break;
            case 'D': mode.flags = mode.flags | _O_TEMPORARY; break;
            case 'c': case 'n': case 'S': case 'R': case 'T': case ' ': break;
            default: return mode;
        }
    }
    if ((mode.flags & _O_EXCL) != 0 && (mode.flags & _O_CREAT) == 0) return mode;
    mode.valid = true;
    return mode;
}

FILE* new_stream(const int descriptor, const Mode& mode) noexcept {
    FILE* const stream = static_cast<FILE*>(own_zeroed(1, sizeof(FILE)));
    if (stream == nullptr) {
        set_errno(ENOMEM);
        return nullptr;
    }
    (*stream).descriptor = descriptor;
    (*stream).buffer_mode = _IOFBF;
    unsigned flags = open_stream | mode_chosen;
    if (mode.can_read) flags = flags | readable;
    if (mode.can_write) flags = flags | writable;
    (*stream).flags = flags;
    link_stream(stream);
    ensure_exit_flush();
    return stream;
}

FILE* open_stream_wide(const wchar_t* const path, const char* const mode_text, const int share) noexcept {
    const Mode mode = parse_mode(mode_text);
    if (path == nullptr || !mode.valid) {
        set_errno(EINVAL);
        return nullptr;
    }
    const int descriptor = open_descriptor(path, mode.flags, share, _S_IREAD | _S_IWRITE);
    if (descriptor < 0) return nullptr;
    FILE* const stream = new_stream(descriptor, mode);
    if (stream == nullptr) static_cast<void>(_close(descriptor));
    return stream;
}

// A wide mode string as narrow (it is ASCII); false for anything else.
bool narrow_mode(const wchar_t* const wide, char* const out, const size_t size) noexcept {
    if (wide == nullptr) return false;
    size_t index = 0;
    for (; wide[index] != L'\0'; ++index) {
        if (index + 1 >= size || wide[index] > 0x7F) return false;
        out[index] = static_cast<char>(wide[index]);
    }
    out[index] = '\0';
    return true;
}

// Closes a stream's descriptor and buffer; the FILE stays (freopen reuses it).
int close_unlocked(FILE& stream) noexcept {
    int result = 0;
    if ((stream.flags & open_stream) == 0) return EOF;
    if ((stream.flags & writing) != 0 && !flush_pending_write(stream)) result = EOF;
    if (_close(stream.descriptor) != 0) result = EOF;
    if ((stream.flags & owns_buffer) != 0) own_release(stream.buffer);
    stream.buffer = nullptr;
    stream.capacity = 0;
    stream.start = 0;
    stream.end = 0;
    stream.pushback_count = 0;
    stream.flags = stream.flags & static_cast<unsigned>(standard_stream);
    return result;
}

FILE* reopen(const wchar_t* const path, const char* const mode_text, FILE* const stream) noexcept {
    if (stream == nullptr) invalid_parameter();
    require_owned(stream);
    const Mode mode = parse_mode(mode_text);
    FILE* result = nullptr;
    {
        const StreamHold hold(*stream);
        if (path == nullptr) {
            // Only the mode changes; streams are binary, so nothing does.
            return mode.valid ? stream : nullptr;
        }
        static_cast<void>(close_unlocked(*stream));
        if (mode.valid) {
            const int descriptor = open_descriptor(path, mode.flags, _SH_DENYNO, _S_IREAD | _S_IWRITE);
            if (descriptor >= 0) {
                (*stream).descriptor = descriptor;
                unsigned flags = open_stream | mode_chosen | ((*stream).flags & static_cast<unsigned>(standard_stream));
                if (mode.can_read) flags = flags | readable;
                if (mode.can_write) flags = flags | writable;
                (*stream).flags = flags;
                (*stream).buffer_mode = _IOFBF;
                result = stream;
            }
        } else {
            set_errno(EINVAL);
        }
    }
    if (result == nullptr && !is_standard(stream)) retire_stream(stream);
    return result;
}

FILE& checked(FILE* const stream) noexcept {
    if (stream == nullptr) invalid_parameter();
    return *stream;
}


int put_byte(FILE& stream, const int character) noexcept {
    const char byte = static_cast<char>(character);
    if ((stream.flags & writing) != 0 && stream.buffer_mode == _IOFBF && stream.end < stream.capacity) {
        stream.buffer[stream.end] = byte;
        stream.end = stream.end + 1;
        return static_cast<unsigned char>(byte);
    }
    if (!write_bytes(stream, &byte, 1)) return EOF;
    return static_cast<unsigned char>(byte);
}

int get_byte(FILE& stream) noexcept {
    if ((stream.flags & reading) != 0 && stream.pushback_count == 0 && stream.start < stream.end) {
        const unsigned char byte = static_cast<unsigned char>(stream.buffer[stream.start]);
        stream.start = stream.start + 1;
        return byte;
    }
    if (!begin_read(stream)) return EOF;
    const int byte = read_byte(stream);
    return byte;
}

int push_back(FILE& stream, const int character) noexcept {
    if (character == EOF || stream.pushback_count >= sizeof(stream.pushback)) return EOF;
    if ((stream.flags & readable) == 0) return EOF;
    if ((stream.flags & writing) != 0) {
        if (!flush_pending_write(stream)) return EOF;
        stream.flags = stream.flags & ~static_cast<unsigned>(writing);
    }
    stream.flags = (stream.flags | reading) & ~static_cast<unsigned>(at_end);
    stream.pushback[stream.pushback_count] = static_cast<unsigned char>(character);
    stream.pushback_count = stream.pushback_count + 1;
    return static_cast<unsigned char>(character);
}

wint_t get_wide(FILE& stream) noexcept {
    if (stream.pushed_wide != 0) {
        const wchar_t unit = stream.pushed_wide;
        stream.pushed_wide = 0;
        return unit;
    }
    if (stream.pending_low != 0) {
        const wchar_t unit = stream.pending_low;
        stream.pending_low = 0;
        return unit;
    }
    unsigned char bytes[4];
    const int lead = get_byte(stream);
    if (lead == EOF) return WEOF;
    bytes[0] = static_cast<unsigned char>(lead);
    int have = 1;
    for (;;) {
        const Decoded decoded = decode_utf8(bytes, static_cast<size_t>(have));
        if (decoded.length > 0) {
            wchar_t units[2];
            const int count = encode_utf16(decoded.point, units);
            if (count == 2) stream.pending_low = units[1];
            return units[0];
        }
        if (decoded.length < 0 || have == 4) {
            // The bytes after the lead go back; the lead is the error.
            for (int index = have - 1; index >= 1; --index) static_cast<void>(push_back(stream, bytes[index]));
            set_errno(EILSEQ);
            stream.flags = stream.flags | failed;
            return WEOF;
        }
        const int next = get_byte(stream);
        if (next == EOF) {
            set_errno(EILSEQ);
            stream.flags = stream.flags | failed;
            return WEOF;
        }
        bytes[have] = static_cast<unsigned char>(next);
        have = have + 1;
    }
}

wint_t put_wide(FILE& stream, const wchar_t unit) noexcept {
    char bytes[4];
    int count = 0;
    if (unit >= 0xD800 && unit <= 0xDBFF) {
        if (stream.pending_high != 0) {
            set_errno(EILSEQ);
            stream.flags = stream.flags | failed;
            return WEOF;
        }
        stream.pending_high = unit;
        return unit;
    }
    if (unit >= 0xDC00 && unit <= 0xDFFF) {
        if (stream.pending_high == 0) {
            set_errno(EILSEQ);
            stream.flags = stream.flags | failed;
            return WEOF;
        }
        const char32_t point =
            0x10000 + ((static_cast<char32_t>(stream.pending_high) - 0xD800) << 10) + (static_cast<char32_t>(unit) - 0xDC00);
        stream.pending_high = 0;
        count = encode_utf8(point, bytes);
    } else {
        if (stream.pending_high != 0) {
            stream.pending_high = 0;
            set_errno(EILSEQ);
            stream.flags = stream.flags | failed;
            return WEOF;
        }
        count = encode_utf8(unit, bytes);
    }
    if (!write_bytes(stream, bytes, static_cast<size_t>(count))) return WEOF;
    return unit;
}

}  // namespace

void lock_stream(FILE* const stream) noexcept {
    (*stream).lock.acquire();
}

void unlock_stream(FILE* const stream) noexcept {
    (*stream).lock.release();
}

bool write_stream_unlocked(FILE* const stream, const char* const bytes, const size_t count) noexcept {
    const bool written = write_bytes(*stream, bytes, count);
    return written;
}

int getc_stream_unlocked(FILE* const stream) noexcept {
    const int byte = get_byte(*stream);
    return byte;
}

void ungetc_stream_unlocked(FILE* const stream, const int character) noexcept {
    static_cast<void>(push_back(*stream, character));
}

bool stream_failed_unlocked(FILE* const stream) noexcept {
    const bool result = ((*stream).flags & failed) != 0;
    return result;
}

namespace {

// Flushes each stream on the list whose lock is free now; list_lock is held.
void flush_listed_free_unlocked() noexcept {
    for (FILE* stream = open_streams; stream != nullptr; stream = (*stream).next) {
        if (!(*stream).lock.try_acquire()) continue;
        static_cast<void>(flush_pending_write(*stream));
        (*stream).lock.release();
    }
}

// Flushes every stream on the list, waiting for each one's lock with
// list_lock let go (the lock order above); the streams stay pinned until
// then. Without memory for the pins, only the streams free now are flushed.
void flush_listed() noexcept {
    FILE** pinned = nullptr;
    size_t count = 0;
    {
        const Hold hold(list_lock);
        for (FILE* stream = open_streams; stream != nullptr; stream = (*stream).next) count = count + 1;
        if (count == 0) return;
        pinned = static_cast<FILE**>(own_allocate(count * sizeof(FILE*)));
        if (pinned == nullptr) {
            flush_listed_free_unlocked();
            return;
        }
        size_t index = 0;
        for (FILE* stream = open_streams; stream != nullptr; stream = (*stream).next) {
            (*stream).pins = (*stream).pins + 1;
            pinned[index] = stream;
            index = index + 1;
        }
    }
    for (size_t index = 0; index < count; ++index) {
        const StreamHold hold(*pinned[index]);
        static_cast<void>(flush_pending_write(*pinned[index]));
    }
    {
        const Hold hold(list_lock);
        for (size_t index = 0; index < count; ++index) {
            FILE* const stream = pinned[index];
            (*stream).pins = (*stream).pins - 1;
            // Kept in the array only when this flush is the one to free it.
            if ((*stream).pins != 0 || !(*stream).retired) pinned[index] = nullptr;
        }
    }
    for (size_t index = 0; index < count; ++index) own_release(pinned[index]);
    own_release(pinned);
}

}  // namespace

void flush_all_streams(const bool ending) noexcept {
    for (FILE& stream : standard_streams) {
        const bool taken = ending ? stream.lock.try_acquire() : (stream.lock.acquire(), true);
        if (!taken) continue;
        static_cast<void>(flush_pending_write(stream));
        stream.lock.release();
    }
    if (!ending) {
        flush_listed();
        return;
    }
    const MaybeHold hold(list_lock, false);
    if (hold.held()) flush_listed_free_unlocked();
}

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

FILE* __cdecl __acrt_iob_func(const unsigned index) {
    if (index > 2) libc::invalid_parameter();
    return &libc::standard_streams[index];
}

FILE* __cdecl _wfsopen(const wchar_t* const path, const wchar_t* const mode, const int share) {
    char narrow_mode_text[32];
    if (path == nullptr || !libc::narrow_mode(mode, narrow_mode_text, sizeof(narrow_mode_text))) {
        libc::set_errno(EINVAL);
        return nullptr;
    }
    FILE* const stream = libc::open_stream_wide(path, narrow_mode_text, share);
    return stream;
}

FILE* __cdecl _fsopen(const char* const path, const char* const mode, const int share) {
    const libc::WideText wide(path);
    if (wide.get() == nullptr) return nullptr;
    FILE* const stream = libc::open_stream_wide(wide.get(), mode, share);
    return stream;
}

FILE* __cdecl fopen(const char* const path, const char* const mode) {
    FILE* const stream = _fsopen(path, mode, _SH_DENYNO);
    return stream;
}

FILE* __cdecl _wfopen(const wchar_t* const path, const wchar_t* const mode) {
    FILE* const stream = _wfsopen(path, mode, _SH_DENYNO);
    return stream;
}

errno_t __cdecl fopen_s(FILE** const stream, const char* const path, const char* const mode) {
    if (stream == nullptr || path == nullptr || mode == nullptr) libc::invalid_parameter();
    *stream = fopen(path, mode);
    const errno_t status = *stream == nullptr ? errno : 0;
    return status;
}

errno_t __cdecl _wfopen_s(FILE** const stream, const wchar_t* const path, const wchar_t* const mode) {
    if (stream == nullptr || path == nullptr || mode == nullptr) libc::invalid_parameter();
    *stream = _wfopen(path, mode);
    const errno_t status = *stream == nullptr ? errno : 0;
    return status;
}

FILE* __cdecl freopen(const char* const path, const char* const mode, FILE* const stream) {
    if (path == nullptr) {
        FILE* const result = libc::reopen(nullptr, mode, stream);
        return result;
    }
    const libc::WideText wide(path);
    if (wide.get() == nullptr) return nullptr;
    FILE* const result = libc::reopen(wide.get(), mode, stream);
    return result;
}

FILE* __cdecl _wfreopen(const wchar_t* const path, const wchar_t* const mode, FILE* const stream) {
    char narrow_mode_text[32];
    if (!libc::narrow_mode(mode, narrow_mode_text, sizeof(narrow_mode_text))) {
        libc::set_errno(EINVAL);
        return nullptr;
    }
    FILE* const result = libc::reopen(path, narrow_mode_text, stream);
    return result;
}

errno_t __cdecl freopen_s(FILE** const result, const char* const path, const char* const mode, FILE* const stream) {
    if (result == nullptr || mode == nullptr || stream == nullptr) libc::invalid_parameter();
    *result = freopen(path, mode, stream);
    const errno_t status = *result == nullptr ? errno : 0;
    return status;
}

errno_t __cdecl _wfreopen_s(FILE** const result, const wchar_t* const path, const wchar_t* const mode,
                            FILE* const stream) {
    if (result == nullptr || mode == nullptr || stream == nullptr) libc::invalid_parameter();
    *result = _wfreopen(path, mode, stream);
    const errno_t status = *result == nullptr ? errno : 0;
    return status;
}

FILE* __cdecl _fdopen(const int descriptor, const char* const mode) {
    const libc::Mode parsed = libc::parse_mode(mode);
    if (!parsed.valid) {
        libc::set_errno(EINVAL);
        return nullptr;
    }
    if (libc::HandleHold(descriptor).handle() == INVALID_HANDLE_VALUE) return nullptr;
    FILE* const stream = libc::new_stream(descriptor, parsed);
    return stream;
}

FILE* __cdecl _wfdopen(const int descriptor, const wchar_t* const mode) {
    char narrow_mode_text[32];
    if (!libc::narrow_mode(mode, narrow_mode_text, sizeof(narrow_mode_text))) {
        libc::set_errno(EINVAL);
        return nullptr;
    }
    FILE* const stream = _fdopen(descriptor, narrow_mode_text);
    return stream;
}

int __cdecl _fileno(FILE* const stream) {
    const int descriptor = libc::checked(stream).descriptor;
    return descriptor;
}

int __cdecl fclose(FILE* const stream) {
    FILE& file = libc::checked(stream);
    libc::require_owned(stream);
    int result = 0;
    {
        const libc::StreamHold hold(file);
        result = libc::close_unlocked(file);
    }
    if (!libc::is_standard(stream)) libc::retire_stream(stream);
    return result;
}

int __cdecl fflush(FILE* const stream) {
    if (stream == nullptr) {
        libc::flush_all_streams(false);
        return 0;
    }
    const libc::StreamHold hold(*stream);
    if (((*stream).flags & libc::writing) != 0) {
        const int result = libc::flush_pending_write(*stream) ? 0 : EOF;
        return result;
    }
    libc::drop_unread(*stream);
    return 0;
}

int __cdecl _flushall(void) {
    libc::flush_all_streams(false);
    int count = 3;
    libc::Hold hold(libc::list_lock);
    for (FILE* stream = libc::open_streams; stream != nullptr; stream = (*stream).next) count = count + 1;
    return count;
}

int __cdecl _fcloseall(void) {
    int count = 0;
    for (;;) {
        FILE* stream = nullptr;
        {
            libc::Hold hold(libc::list_lock);
            stream = libc::open_streams;
        }
        if (stream == nullptr) break;
        static_cast<void>(fclose(stream));
        count = count + 1;
    }
    return count;
}

int __cdecl setvbuf(FILE* const stream, char* const buffer, const int mode, const size_t size) {
    FILE& file = libc::checked(stream);
    if (mode != _IOFBF && mode != _IOLBF && mode != _IONBF) {
        libc::set_errno(EINVAL);
        return -1;
    }
    if (mode != _IONBF && (size < 2 || size > 0x7FFFFFFF)) {
        libc::set_errno(EINVAL);
        return -1;
    }
    const libc::StreamHold hold(file);
    static_cast<void>(libc::flush_pending_write(file));
    if ((file.flags & libc::owns_buffer) != 0) libc::own_release(file.buffer);
    file.flags = (file.flags & ~static_cast<unsigned>(libc::owns_buffer)) | libc::mode_chosen;
    file.buffer = nullptr;
    file.capacity = 0;
    file.start = 0;
    file.end = 0;
    file.buffer_mode = mode;
    if (mode == _IONBF) return 0;
    if (buffer != nullptr) {
        file.buffer = buffer;
        file.capacity = size;
    } else {
        char* const allocated = static_cast<char*>(libc::own_zeroed(size, 1));
        if (allocated == nullptr) {
            file.buffer_mode = _IONBF;
            return 0;
        }
        file.buffer = allocated;
        file.capacity = size;
        file.flags = file.flags | libc::owns_buffer;
    }
    libc::ensure_exit_flush();
    return 0;
}

void __cdecl setbuf(FILE* const stream, char* const buffer) {
    static_cast<void>(setvbuf(stream, buffer, buffer == nullptr ? _IONBF : _IOFBF, BUFSIZ));
}

FILE* __cdecl tmpfile(void) {
    char name[L_tmpnam];
    if (tmpnam_s(name, sizeof(name)) != 0) return nullptr;
    const libc::WideText wide(name);
    if (wide.get() == nullptr) return nullptr;
    const int descriptor = libc::open_descriptor(
        wide.get(), _O_RDWR | _O_CREAT | _O_EXCL | _O_TEMPORARY | _O_BINARY, _SH_DENYNO, _S_IREAD | _S_IWRITE);
    if (descriptor < 0) return nullptr;
    const libc::Mode mode{_O_RDWR, true, true, true};
    FILE* const stream = libc::new_stream(descriptor, mode);
    if (stream == nullptr) static_cast<void>(_close(descriptor));
    return stream;
}

errno_t __cdecl tmpfile_s(FILE** const stream) {
    if (stream == nullptr) libc::invalid_parameter();
    *stream = tmpfile();
    const errno_t status = *stream == nullptr ? errno : 0;
    return status;
}

int __cdecl fgetc(FILE* const stream) {
    FILE& file = libc::checked(stream);
    const libc::StreamHold hold(file);
    const int byte = libc::get_byte(file);
    return byte;
}

int __cdecl getc(FILE* const stream) {
    const int byte = fgetc(stream);
    return byte;
}

int __cdecl getchar(void) {
    const int byte = fgetc(stdin);
    return byte;
}

int __cdecl _fgetchar(void) {
    const int byte = fgetc(stdin);
    return byte;
}

char* __cdecl fgets(char* const buffer, const int count, FILE* const stream) {
    FILE& file = libc::checked(stream);
    if (buffer == nullptr || count <= 0) libc::invalid_parameter();
    const libc::StreamHold hold(file);
    int used = 0;
    while (used + 1 < count) {
        const int byte = libc::get_byte(file);
        if (byte == EOF) break;
        buffer[used] = static_cast<char>(byte);
        used = used + 1;
        if (byte == '\n') break;
    }
    if (used == 0 && count > 1) return nullptr;
    if ((file.flags & libc::failed) != 0 && used == 0) return nullptr;
    buffer[used] = '\0';
    return buffer;
}

char* __cdecl gets_s(char* const buffer, const rsize_t size) {
    if (buffer == nullptr || size == 0) libc::invalid_parameter();
    FILE& file = *stdin;
    const libc::StreamHold hold(file);
    size_t used = 0;
    bool any = false;
    for (;;) {
        const int byte = libc::get_byte(file);
        if (byte == EOF) break;
        any = true;
        if (byte == '\n') break;
        if (used + 1 >= size) {
            buffer[0] = '\0';
            libc::invalid_parameter();
        }
        buffer[used] = static_cast<char>(byte);
        used = used + 1;
    }
    if (!any) return nullptr;
    buffer[used] = '\0';
    return buffer;
}

int __cdecl fputc(const int character, FILE* const stream) {
    FILE& file = libc::checked(stream);
    const libc::StreamHold hold(file);
    const int result = libc::put_byte(file, character);
    return result;
}

int __cdecl putc(const int character, FILE* const stream) {
    const int result = fputc(character, stream);
    return result;
}

int __cdecl putchar(const int character) {
    const int result = fputc(character, stdout);
    return result;
}

int __cdecl _fputchar(const int character) {
    const int result = fputc(character, stdout);
    return result;
}

int __cdecl fputs(const char* const text, FILE* const stream) {
    FILE& file = libc::checked(stream);
    if (text == nullptr) libc::invalid_parameter();
    const libc::StreamHold hold(file);
    const int result = libc::write_bytes(file, text, strlen(text)) ? 0 : EOF;
    return result;
}

int __cdecl puts(const char* const text) {
    if (text == nullptr) libc::invalid_parameter();
    FILE& file = *stdout;
    const libc::StreamHold hold(file);
    const bool written = libc::write_bytes(file, text, strlen(text)) && libc::write_bytes(file, "\n", 1);
    const int result = written ? 0 : EOF;
    return result;
}

int __cdecl ungetc(const int character, FILE* const stream) {
    FILE& file = libc::checked(stream);
    const libc::StreamHold hold(file);
    const int result = libc::push_back(file, character);
    return result;
}

size_t __cdecl fread(void* const buffer, const size_t size, const size_t count, FILE* const stream) {
    if (size == 0 || count == 0) return 0;
    FILE& file = libc::checked(stream);
    if (buffer == nullptr || count > static_cast<size_t>(-1) / size) libc::invalid_parameter();
    const libc::StreamHold hold(file);
    const size_t bytes = libc::read_bytes(file, static_cast<char*>(buffer), size * count);
    return bytes / size;
}

size_t __cdecl fread_s(void* const buffer, const size_t buffer_size, const size_t element_size, const size_t count,
                       FILE* const stream) {
    if (element_size == 0 || count == 0) return 0;
    if (count > buffer_size / element_size) libc::invalid_parameter();
    const size_t result = fread(buffer, element_size, count, stream);
    return result;
}

size_t __cdecl fwrite(const void* const buffer, const size_t size, const size_t count, FILE* const stream) {
    if (size == 0 || count == 0) return 0;
    FILE& file = libc::checked(stream);
    if (buffer == nullptr || count > static_cast<size_t>(-1) / size) libc::invalid_parameter();
    const libc::StreamHold hold(file);
    const bool written = libc::write_bytes(file, static_cast<const char*>(buffer), size * count);
    const size_t result = written ? count : 0;
    return result;
}

int __cdecl _fseeki64(FILE* const stream, const long long offset, const int origin) {
    FILE& file = libc::checked(stream);
    if (origin != SEEK_SET && origin != SEEK_CUR && origin != SEEK_END) {
        libc::set_errno(EINVAL);
        return -1;
    }
    const libc::StreamHold hold(file);
    if ((file.flags & libc::writing) != 0 && !libc::flush_pending_write(file)) return -1;
    long long adjusted = offset;
    if (origin == SEEK_CUR && (file.flags & libc::reading) != 0) {
        adjusted = adjusted - static_cast<long long>(file.end - file.start + file.pushback_count);
    }
    file.start = 0;
    file.end = 0;
    file.pushback_count = 0;
    file.pending_low = 0;
    file.pushed_wide = 0;
    file.flags = file.flags & ~static_cast<unsigned>(libc::reading | libc::writing | libc::at_end);
    const long long position = _lseeki64(file.descriptor, adjusted, origin);
    const int result = position < 0 ? -1 : 0;
    return result;
}

int __cdecl fseek(FILE* const stream, const long offset, const int origin) {
    const int result = _fseeki64(stream, offset, origin);
    return result;
}

long long __cdecl _ftelli64(FILE* const stream) {
    FILE& file = libc::checked(stream);
    const libc::StreamHold hold(file);
    long long position = _lseeki64(file.descriptor, 0, SEEK_CUR);
    if (position < 0) return -1;
    if ((file.flags & libc::reading) != 0) {
        position = position - static_cast<long long>(file.end - file.start + file.pushback_count);
    }
    if ((file.flags & libc::writing) != 0) position = position + static_cast<long long>(file.end);
    return position;
}

long __cdecl ftell(FILE* const stream) {
    const long long position = _ftelli64(stream);
    if (position > 0x7FFFFFFF) {
        libc::set_errno(EINVAL);
        return -1;
    }
    return static_cast<long>(position);
}

void __cdecl rewind(FILE* const stream) {
    static_cast<void>(_fseeki64(stream, 0, SEEK_SET));
    FILE& file = libc::checked(stream);
    const libc::StreamHold hold(file);
    file.flags = file.flags & ~static_cast<unsigned>(libc::failed | libc::at_end);
}

int __cdecl fgetpos(FILE* const stream, fpos_t* const position) {
    if (position == nullptr) libc::invalid_parameter();
    const long long current = _ftelli64(stream);
    if (current < 0) return -1;
    *position = current;
    return 0;
}

int __cdecl fsetpos(FILE* const stream, const fpos_t* const position) {
    if (position == nullptr) libc::invalid_parameter();
    const int result = _fseeki64(stream, *position, SEEK_SET);
    return result;
}

void __cdecl clearerr(FILE* const stream) {
    FILE& file = libc::checked(stream);
    const libc::StreamHold hold(file);
    file.flags = file.flags & ~static_cast<unsigned>(libc::failed | libc::at_end);
}

errno_t __cdecl clearerr_s(FILE* const stream) {
    clearerr(stream);
    return 0;
}

int __cdecl feof(FILE* const stream) {
    const int result = (libc::checked(stream).flags & libc::at_end) != 0 ? 1 : 0;
    return result;
}

int __cdecl ferror(FILE* const stream) {
    const int result = (libc::checked(stream).flags & libc::failed) != 0 ? 1 : 0;
    return result;
}

void __cdecl perror(const char* const message) {
    const char* const text = strerror(errno);
    FILE& file = *stderr;
    const libc::StreamHold hold(file);
    if (message != nullptr && message[0] != '\0') {
        static_cast<void>(libc::write_bytes(file, message, strlen(message)));
        static_cast<void>(libc::write_bytes(file, ": ", 2));
    }
    static_cast<void>(libc::write_bytes(file, text, strlen(text)));
    static_cast<void>(libc::write_bytes(file, "\n", 1));
}

void __cdecl _lock_file(FILE* const stream) {
    libc::checked(stream).lock.acquire();
}

void __cdecl _unlock_file(FILE* const stream) {
    libc::checked(stream).lock.release();
}

wint_t __cdecl fgetwc(FILE* const stream) {
    FILE& file = libc::checked(stream);
    const libc::StreamHold hold(file);
    const wint_t unit = libc::get_wide(file);
    return unit;
}

wint_t __cdecl getwc(FILE* const stream) {
    const wint_t unit = fgetwc(stream);
    return unit;
}

wint_t __cdecl getwchar(void) {
    const wint_t unit = fgetwc(stdin);
    return unit;
}

wint_t __cdecl _fgetwchar(void) {
    const wint_t unit = fgetwc(stdin);
    return unit;
}

wint_t __cdecl fputwc(const wchar_t wide, FILE* const stream) {
    FILE& file = libc::checked(stream);
    const libc::StreamHold hold(file);
    const wint_t result = libc::put_wide(file, wide);
    return result;
}

wint_t __cdecl putwc(const wchar_t wide, FILE* const stream) {
    const wint_t result = fputwc(wide, stream);
    return result;
}

wint_t __cdecl putwchar(const wchar_t wide) {
    const wint_t result = fputwc(wide, stdout);
    return result;
}

wint_t __cdecl _fputwchar(const wchar_t wide) {
    const wint_t result = fputwc(wide, stdout);
    return result;
}

wint_t __cdecl ungetwc(const wint_t wide, FILE* const stream) {
    if (wide == WEOF) return WEOF;
    FILE& file = libc::checked(stream);
    const libc::StreamHold hold(file);
    if (wide < 0x80) {
        const int result = libc::push_back(file, static_cast<int>(wide));
        const wint_t returned = result == EOF ? WEOF : wide;
        return returned;
    }
    if (file.pushed_wide != 0) return WEOF;
    file.pushed_wide = static_cast<wchar_t>(wide);
    file.flags = file.flags & ~static_cast<unsigned>(libc::at_end);
    return wide;
}

wchar_t* __cdecl fgetws(wchar_t* const buffer, const int count, FILE* const stream) {
    FILE& file = libc::checked(stream);
    if (buffer == nullptr || count <= 0) libc::invalid_parameter();
    const libc::StreamHold hold(file);
    int used = 0;
    while (used + 1 < count) {
        const wint_t unit = libc::get_wide(file);
        if (unit == WEOF) break;
        buffer[used] = static_cast<wchar_t>(unit);
        used = used + 1;
        if (unit == L'\n') break;
    }
    if (used == 0 && count > 1) return nullptr;
    buffer[used] = L'\0';
    return buffer;
}

wchar_t* __cdecl _getws_s(wchar_t* const buffer, const size_t size) {
    if (buffer == nullptr || size == 0) libc::invalid_parameter();
    FILE& file = *stdin;
    const libc::StreamHold hold(file);
    size_t used = 0;
    bool any = false;
    for (;;) {
        const wint_t unit = libc::get_wide(file);
        if (unit == WEOF) break;
        any = true;
        if (unit == L'\n') break;
        if (used + 1 >= size) {
            buffer[0] = L'\0';
            libc::invalid_parameter();
        }
        buffer[used] = static_cast<wchar_t>(unit);
        used = used + 1;
    }
    if (!any) return nullptr;
    buffer[used] = L'\0';
    return buffer;
}

int __cdecl fputws(const wchar_t* const text, FILE* const stream) {
    FILE& file = libc::checked(stream);
    if (text == nullptr) libc::invalid_parameter();
    const libc::StreamHold hold(file);
    for (size_t index = 0; text[index] != L'\0'; ++index) {
        if (libc::put_wide(file, text[index]) == WEOF) return EOF;
    }
    return 0;
}

int __cdecl _putws(const wchar_t* const text) {
    if (text == nullptr) libc::invalid_parameter();
    FILE& file = *stdout;
    const libc::StreamHold hold(file);
    for (size_t index = 0; text[index] != L'\0'; ++index) {
        if (libc::put_wide(file, text[index]) == WEOF) return EOF;
    }
    if (libc::put_wide(file, L'\n') == WEOF) return EOF;
    return 0;
}

}  // extern "C"
