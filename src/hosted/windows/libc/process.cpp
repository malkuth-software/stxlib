// Threads and processes of process.h and stdlib.h (Learn: "_beginthread,
// _beginthreadex", "_endthread, _endthreadex", "_getpid", "system,
// _wsystem", "_spawn, _wspawn functions", "_exec, _wexec functions",
// "_cwait").
//
// Spawning follows Microsoft's runtime: the arguments are joined with single
// spaces as given (a caller quotes an argument holding spaces); a path
// without an extension tries .com, .exe, .bat and .cmd in turn. Unlike
// Microsoft's runtime, the p forms search PATH only when the name has no
// directory, as execvp does elsewhere: the current directory is not tried.
// Open streams are flushed first. The child's standard input, output and
// error are this image's descriptors 0, 1 and 2 (so _dup2 redirects them);
// other descriptors are not passed by number (Microsoft's runtime passes its
// descriptor table through STARTUPINFO's reserved fields; this library
// neither writes nor reads it), though their inheritable handles are
// inherited. _P_OVERLAY and the exec forms start the child and end this
// process with status 0. system runs %COMSPEC% /c, or the system
// directory's cmd.exe when COMSPEC is unset or empty.

#include "libc_internal.hpp"

#include <process.h>
#include <stdarg.h>
#include <string.h>

namespace stxlib::windows_libc {

namespace {

// ---- threads ---------------------------------------------------------------------

struct ThreadStart final {
    _beginthreadex_proc_type extended;
    _beginthread_proc_type plain;
    void* argument;
};

DWORD WINAPI run_thread(void* const parameter) {
    ThreadStart start = *static_cast<ThreadStart*>(parameter);
    own_release(parameter);
    if (start.extended != nullptr) {
        const unsigned code = start.extended(start.argument);
        _endthreadex(code);
    }
    start.plain(start.argument);
    _endthread();
}

// Handles of threads _beginthread made, closed by _endthread (Microsoft's
// runtime closes the handle as the thread ends).
constinit thread_local HANDLE own_thread_handle = nullptr;

DWORD WINAPI run_plain_thread(void* const parameter) {
    ThreadStart* const start = static_cast<ThreadStart*>(parameter);
    own_thread_handle = static_cast<HANDLE>(start[1].argument);
    const DWORD result = run_thread(parameter);
    return result;
}

// ---- command lines ---------------------------------------------------------------

class WideBuffer final {
public:
    WideBuffer() noexcept = default;
    WideBuffer(const WideBuffer&) = delete;
    WideBuffer& operator=(const WideBuffer&) = delete;
    ~WideBuffer() { own_release(data_); }

    [[nodiscard]] bool append(const wchar_t* const text, const size_t count) noexcept {
        if (length_ + count + 1 > capacity_) {
            size_t grown = capacity_ == 0 ? 256 : capacity_ * 2;
            while (grown < length_ + count + 1) grown = grown * 2;
            wchar_t* const larger = static_cast<wchar_t*>(own_resize(data_, grown * sizeof(wchar_t)));
            if (larger == nullptr) {
                set_errno(ENOMEM);
                return false;
            }
            data_ = larger;
            capacity_ = grown;
        }
        memcpy(data_ + length_, text, count * sizeof(wchar_t));
        length_ = length_ + count;
        data_[length_] = L'\0';
        return true;
    }
    [[nodiscard]] bool append(const wchar_t* const text) noexcept { return append(text, wcslen(text)); }

    [[nodiscard]] wchar_t* data() noexcept { return data_; }
    [[nodiscard]] size_t length() const noexcept { return length_; }
    void truncate(const size_t length) noexcept {
        if (data_ != nullptr && length < length_) {
            length_ = length;
            data_[length_] = L'\0';
        }
    }

private:
    wchar_t* data_ = nullptr;
    size_t capacity_ = 0;
    size_t length_ = 0;
};

bool has_directory(const wchar_t* const path) noexcept {
    const bool result = wcschr(path, L'\\') != nullptr || wcschr(path, L'/') != nullptr || wcschr(path, L':') != nullptr;
    return result;
}

bool has_extension(const wchar_t* const path) noexcept {
    const wchar_t* const dot = wcsrchr(path, L'.');
    if (dot == nullptr) return false;
    const bool result = wcschr(dot, L'\\') == nullptr && wcschr(dot, L'/') == nullptr;
    return result;
}

bool file_exists(const wchar_t* const path) noexcept {
    const DWORD attributes = GetFileAttributesW(path);
    const bool result = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
    return result;
}

// candidate holds a path; tries it as is (with an extension) or with each of
// Microsoft's extensions. true leaves the found path in candidate.
bool try_extensions(WideBuffer& candidate) noexcept {
    if (has_extension(candidate.data())) return file_exists(candidate.data());
    const size_t base = candidate.length();
    const wchar_t* const extensions[] = {L".com", L".exe", L".bat", L".cmd"};
    for (const wchar_t* const extension : extensions) {
        candidate.truncate(base);
        if (!candidate.append(extension)) return false;
        if (file_exists(candidate.data())) return true;
    }
    candidate.truncate(base);
    return false;
}

// A path with a directory, or any path when not searching, is taken as
// written (relative to the current directory). A bare name with search is
// looked for in PATH only, as execvp does on every other host: the current
// directory is not tried first, so a program file planted there is never
// picked over the one PATH names.
bool resolve(const wchar_t* const path, const bool search, WideBuffer& found) noexcept {
    if (!search || has_directory(path)) {
        if (!found.append(path)) return false;
        if (try_extensions(found)) return true;
        set_errno(ENOENT);
        return false;
    }
    // read_variable asks again while PATH grows between its calls.
    wchar_t* const list = read_variable(L"PATH");
    if (list == nullptr) {
        // Not set: nothing to search. Otherwise read_variable set ENOMEM.
        if (GetLastError() == ERROR_ENVVAR_NOT_FOUND) set_errno(ENOENT);
        return false;
    }
    bool located = false;
    wchar_t* cursor = list;
    while (!located && *cursor != L'\0') {
        wchar_t* end = wcschr(cursor, L';');
        const size_t length = end != nullptr ? static_cast<size_t>(end - cursor) : wcslen(cursor);
        if (length > 0) {
            WideBuffer candidate;
            const bool built = candidate.append(cursor, length) &&
                               (cursor[length - 1] == L'\\' || cursor[length - 1] == L'/' || candidate.append(L"\\")) &&
                               candidate.append(path);
            if (built && try_extensions(candidate)) {
                found.truncate(0);
                located = found.append(candidate.data());
            }
        }
        cursor = end != nullptr ? end + 1 : cursor + length;
    }
    own_release(list);
    if (!located) set_errno(ENOENT);
    return located;
}

bool join_arguments(const wchar_t* const* const arguments, WideBuffer& line) noexcept {
    for (size_t index = 0; arguments[index] != nullptr; ++index) {
        if (index > 0 && !line.append(L" ", 1)) return false;
        if (!line.append(arguments[index])) return false;
    }
    if (line.data() == nullptr && !line.append(L"", 0)) return false;
    return true;
}

// The standard handles the child receives: this image's descriptors 0 to 2.
// held is the descriptor's hold, kept until the child has its handles.
HANDLE standard_handle(const HandleHold& held, const DWORD which) noexcept {
    HANDLE handle = held.handle();
    if (handle == INVALID_HANDLE_VALUE) handle = GetStdHandle(which);
    return handle;
}

intptr_t start_process(const int mode, const wchar_t* const path, const bool search,
                       const wchar_t* const* const arguments, const wchar_t* const environment) noexcept {
    if (path == nullptr || arguments == nullptr) invalid_parameter();
    if (mode < _P_WAIT || mode > _P_DETACH) {
        set_errno(EINVAL);
        return -1;
    }
    WideBuffer program;
    WideBuffer line;
    if (!resolve(path, search, program) || !join_arguments(arguments, line)) return -1;
    flush_all_streams(false);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    DWORD flags = CREATE_UNICODE_ENVIRONMENT;
    if (mode == _P_DETACH) flags = flags | DETACHED_PROCESS;
    PROCESS_INFORMATION started{};
    BOOL created = FALSE;
    {
        // Descriptors 0 to 2 stay held, in order, until CreateProcessW has
        // given the child their handles: a close on another thread waits.
        // A descriptor that is not open is no error here (the console's
        // standard handle goes instead), so errno is kept.
        const int saved = errno;
        const HandleHold input(0);
        const HandleHold output(1);
        const HandleHold error(2);
        set_errno(saved);
        startup.hStdInput = standard_handle(input, STD_INPUT_HANDLE);
        startup.hStdOutput = standard_handle(output, STD_OUTPUT_HANDLE);
        startup.hStdError = standard_handle(error, STD_ERROR_HANDLE);
        created = CreateProcessW(program.data(), line.data(), nullptr, nullptr, TRUE, flags,
                                 const_cast<wchar_t*>(environment), nullptr, &startup, &started);
    }
    if (created == FALSE) {
        set_errno_from_last_error();
        return -1;
    }
    static_cast<void>(CloseHandle(started.hThread));
    if (mode == _P_OVERLAY) {
        static_cast<void>(CloseHandle(started.hProcess));
        _exit(0);
    }
    if (mode == _P_WAIT) {
        // stxc-wait: runtime _spawn with _P_WAIT: waiting for the child is the call's definition
        static_cast<void>(WaitForSingleObject(started.hProcess, INFINITE));
        DWORD code = 0;
        static_cast<void>(GetExitCodeProcess(started.hProcess, &code));
        static_cast<void>(CloseHandle(started.hProcess));
        return static_cast<intptr_t>(static_cast<int>(code));
    }
    if (mode == _P_DETACH || mode == _P_NOWAITO) {
        static_cast<void>(CloseHandle(started.hProcess));
        return 0;
    }
    return reinterpret_cast<intptr_t>(started.hProcess);
}

// The narrow forms: every string as UTF-16, then the wide form.
class WideList final {
public:
    WideList() noexcept = default;
    WideList(const WideList&) = delete;
    WideList& operator=(const WideList&) = delete;
    ~WideList() {
        if (items_ == nullptr) return;
        for (size_t index = 0; index < count_; ++index) own_release(items_[index]);
        own_release(items_);
    }

    [[nodiscard]] bool fill(const char* const* const strings) noexcept {
        size_t count = 0;
        while (strings[count] != nullptr) count = count + 1;
        items_ = static_cast<wchar_t**>(own_zeroed(count + 1, sizeof(wchar_t*)));
        if (items_ == nullptr) {
            set_errno(ENOMEM);
            return false;
        }
        for (size_t index = 0; index < count; ++index) {
            items_[index] = widen(strings[index]);
            if (items_[index] == nullptr) return false;
            count_ = index + 1;
        }
        return true;
    }
    [[nodiscard]] const wchar_t* const* get() const noexcept { return items_; }

private:
    wchar_t** items_ = nullptr;
    size_t count_ = 0;
};

intptr_t start_narrow(const int mode, const char* const path, const bool search, const char* const* const arguments,
                      const char* const* const environment) noexcept {
    if (path == nullptr || arguments == nullptr) invalid_parameter();
    const WideText wide_path(path);
    WideList wide_arguments;
    if (wide_path.get() == nullptr || !wide_arguments.fill(arguments)) return -1;
    wchar_t* block = nullptr;
    if (environment != nullptr) {
        block = environment_block_from(environment);
        if (block == nullptr) return -1;
    }
    const intptr_t result = start_process(mode, wide_path.get(), search, wide_arguments.get(), block);
    own_release(block);
    return result;
}

intptr_t start_wide(const int mode, const wchar_t* const path, const bool search,
                    const wchar_t* const* const arguments, const wchar_t* const* const environment) noexcept {
    wchar_t* block = nullptr;
    if (environment != nullptr) {
        block = environment_block_from(environment);
        if (block == nullptr) return -1;
    }
    const intptr_t result = start_process(mode, path, search, arguments, block);
    own_release(block);
    return result;
}

// The l forms collect their arguments up to the null one; the le forms take
// the environment after it.
template <class Unit>
struct Collected final {
    const Unit** arguments;
    const Unit* const* environment;
};

template <class Unit>
bool collect(const Unit* const first, va_list list, const bool with_environment, Collected<Unit>& out) noexcept {
    va_list counting;
    va_copy(counting, list);
    size_t count = first != nullptr ? 1 : 0;
    if (first != nullptr) {
        while (va_arg(counting, const Unit*) != nullptr) count = count + 1;
    }
    va_end(counting);
    out.arguments = static_cast<const Unit**>(own_zeroed(count + 1, sizeof(const Unit*)));
    if (out.arguments == nullptr) {
        set_errno(ENOMEM);
        return false;
    }
    if (first != nullptr) {
        out.arguments[0] = first;
        for (size_t index = 1; index < count; ++index) out.arguments[index] = va_arg(list, const Unit*);
        static_cast<void>(va_arg(list, const Unit*));
    }
    out.environment = with_environment ? va_arg(list, const Unit* const*) : nullptr;
    return true;
}

intptr_t spawn_listed(const int mode, const char* const path, const bool search, const bool with_environment,
                      const char* const first, va_list list) noexcept {
    Collected<char> collected{nullptr, nullptr};
    if (!collect(first, list, with_environment, collected)) return -1;
    const intptr_t result = start_narrow(mode, path, search, collected.arguments, collected.environment);
    own_release(collected.arguments);
    return result;
}

intptr_t spawn_listed(const int mode, const wchar_t* const path, const bool search, const bool with_environment,
                      const wchar_t* const first, va_list list) noexcept {
    Collected<wchar_t> collected{nullptr, nullptr};
    if (!collect(first, list, with_environment, collected)) return -1;
    const intptr_t result = start_wide(mode, path, search, collected.arguments, collected.environment);
    own_release(collected.arguments);
    return result;
}

// The system's own command processor, by its full path in the system
// directory, for when COMSPEC names none: a bare "cmd.exe" would be
// searched for like any program name.
bool system_interpreter(WideBuffer& interpreter) noexcept {
    wchar_t directory[MAX_PATH + 1]{};
    const UINT length = GetSystemDirectoryW(directory, MAX_PATH + 1);
    if (length == 0 || length > MAX_PATH) {
        set_errno(ENOENT);
        return false;
    }
    const bool built = interpreter.append(directory, length) && interpreter.append(L"\\cmd.exe");
    return built;
}

int run_command(const wchar_t* const command) noexcept {
    WideBuffer interpreter;
    bool named = false;
    wchar_t* const value = read_variable(L"COMSPEC");
    if (value != nullptr) {
        named = value[0] != L'\0' && interpreter.append(value);
        own_release(value);
    }
    if (!named && !system_interpreter(interpreter)) return -1;
    if (command == nullptr) {
        // C17 7.22.4.8: nonzero when a command processor is available.
        WideBuffer found;
        const int saved = errno;
        const bool present = resolve(interpreter.data(), true, found);
        set_errno(saved);
        return present ? 1 : 0;
    }
    const wchar_t* const arguments[] = {interpreter.data(), L"/c", command, nullptr};
    const intptr_t result = start_process(_P_WAIT, interpreter.data(), true, arguments, nullptr);
    return static_cast<int>(result);
}

}  // namespace

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

uintptr_t __cdecl _beginthreadex(void* const security, const unsigned stack_size,
                                 const _beginthreadex_proc_type start_address, void* const argument,
                                 const unsigned initial_flags, unsigned* const thread_identifier) {
    if (start_address == nullptr) libc::invalid_parameter();
    libc::ThreadStart* const start = static_cast<libc::ThreadStart*>(libc::own_zeroed(1, sizeof(libc::ThreadStart)));
    if (start == nullptr) {
        libc::set_errno(ENOMEM);
        return 0;
    }
    *start = libc::ThreadStart{start_address, nullptr, argument};
    DWORD identifier = 0;
    HANDLE const thread = CreateThread(static_cast<SECURITY_ATTRIBUTES*>(security), stack_size, &libc::run_thread,
                                       start, initial_flags, &identifier);
    if (thread == nullptr) {
        libc::own_release(start);
        libc::set_errno_from_last_error();
        return 0;
    }
    if (thread_identifier != nullptr) *thread_identifier = identifier;
    return reinterpret_cast<uintptr_t>(thread);
}

uintptr_t __cdecl _beginthread(const _beginthread_proc_type start_address, const unsigned stack_size,
                               void* const argument) {
    if (start_address == nullptr) libc::invalid_parameter();
    // Two records: the start, and the thread's own handle (filled before it
    // runs: the thread is created suspended).
    libc::ThreadStart* const start = static_cast<libc::ThreadStart*>(libc::own_zeroed(2, sizeof(libc::ThreadStart)));
    if (start == nullptr) {
        libc::set_errno(ENOMEM);
        return static_cast<uintptr_t>(-1);
    }
    start[0] = libc::ThreadStart{nullptr, start_address, argument};
    HANDLE const thread =
        CreateThread(nullptr, stack_size, &libc::run_plain_thread, start, CREATE_SUSPENDED, nullptr);
    if (thread == nullptr) {
        libc::own_release(start);
        libc::set_errno_from_last_error();
        return static_cast<uintptr_t>(-1);
    }
    start[1].argument = thread;
    static_cast<void>(ResumeThread(thread));
    return reinterpret_cast<uintptr_t>(thread);
}

void __cdecl _endthreadex(const unsigned exit_code) {
    ExitThread(exit_code);
}

void __cdecl _endthread(void) {
    HANDLE const handle = libc::own_thread_handle;
    libc::own_thread_handle = nullptr;
    if (handle != nullptr) static_cast<void>(CloseHandle(handle));
    ExitThread(0);
}

int __cdecl _getpid(void) {
    return static_cast<int>(GetCurrentProcessId());
}

int __cdecl _wsystem(const wchar_t* const command) {
    const int result = libc::run_command(command);
    return result;
}

int __cdecl system(const char* const command) {
    if (command == nullptr) return libc::run_command(nullptr);
    const libc::WideText wide(command);
    if (wide.get() == nullptr) return -1;
    const int result = libc::run_command(wide.get());
    return result;
}

intptr_t __cdecl _cwait(int* const status, const intptr_t process, const int action) {
    static_cast<void>(action);
    HANDLE const handle = reinterpret_cast<HANDLE>(process);
    // stxc-wait: runtime _cwait: waiting for the child is the call's definition
    if (WaitForSingleObject(handle, INFINITE) != WAIT_OBJECT_0) {
        libc::set_errno(ECHILD);
        return -1;
    }
    DWORD code = 0;
    const BOOL read = GetExitCodeProcess(handle, &code);
    static_cast<void>(CloseHandle(handle));
    if (read == FALSE) {
        libc::set_errno(ECHILD);
        return -1;
    }
    if (status != nullptr) *status = static_cast<int>(code);
    return process;
}

intptr_t __cdecl _spawnv(const int mode, const char* const path, const char* const* const arguments) {
    return libc::start_narrow(mode, path, false, arguments, nullptr);
}

intptr_t __cdecl _spawnve(const int mode, const char* const path, const char* const* const arguments,
                          const char* const* const environment) {
    return libc::start_narrow(mode, path, false, arguments, environment);
}

intptr_t __cdecl _spawnvp(const int mode, const char* const path, const char* const* const arguments) {
    return libc::start_narrow(mode, path, true, arguments, nullptr);
}

intptr_t __cdecl _spawnvpe(const int mode, const char* const path, const char* const* const arguments,
                           const char* const* const environment) {
    return libc::start_narrow(mode, path, true, arguments, environment);
}

intptr_t __cdecl _wspawnv(const int mode, const wchar_t* const path, const wchar_t* const* const arguments) {
    return libc::start_wide(mode, path, false, arguments, nullptr);
}

intptr_t __cdecl _wspawnve(const int mode, const wchar_t* const path, const wchar_t* const* const arguments,
                           const wchar_t* const* const environment) {
    return libc::start_wide(mode, path, false, arguments, environment);
}

intptr_t __cdecl _wspawnvp(const int mode, const wchar_t* const path, const wchar_t* const* const arguments) {
    return libc::start_wide(mode, path, true, arguments, nullptr);
}

intptr_t __cdecl _wspawnvpe(const int mode, const wchar_t* const path, const wchar_t* const* const arguments,
                            const wchar_t* const* const environment) {
    return libc::start_wide(mode, path, true, arguments, environment);
}

intptr_t __cdecl _spawnl(const int mode, const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(mode, path, false, false, argument, list);
    va_end(list);
    return result;
}

intptr_t __cdecl _spawnle(const int mode, const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(mode, path, false, true, argument, list);
    va_end(list);
    return result;
}

intptr_t __cdecl _spawnlp(const int mode, const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(mode, path, true, false, argument, list);
    va_end(list);
    return result;
}

intptr_t __cdecl _spawnlpe(const int mode, const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(mode, path, true, true, argument, list);
    va_end(list);
    return result;
}

intptr_t __cdecl _wspawnl(const int mode, const wchar_t* const path, const wchar_t* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(mode, path, false, false, argument, list);
    va_end(list);
    return result;
}

intptr_t __cdecl _wspawnle(const int mode, const wchar_t* const path, const wchar_t* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(mode, path, false, true, argument, list);
    va_end(list);
    return result;
}

intptr_t __cdecl _wspawnlp(const int mode, const wchar_t* const path, const wchar_t* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(mode, path, true, false, argument, list);
    va_end(list);
    return result;
}

intptr_t __cdecl _wspawnlpe(const int mode, const wchar_t* const path, const wchar_t* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(mode, path, true, true, argument, list);
    va_end(list);
    return result;
}

intptr_t __cdecl _execv(const char* const path, const char* const* const arguments) {
    return libc::start_narrow(_P_OVERLAY, path, false, arguments, nullptr);
}

intptr_t __cdecl _execve(const char* const path, const char* const* const arguments,
                         const char* const* const environment) {
    return libc::start_narrow(_P_OVERLAY, path, false, arguments, environment);
}

intptr_t __cdecl _execvp(const char* const path, const char* const* const arguments) {
    return libc::start_narrow(_P_OVERLAY, path, true, arguments, nullptr);
}

intptr_t __cdecl _execvpe(const char* const path, const char* const* const arguments,
                          const char* const* const environment) {
    return libc::start_narrow(_P_OVERLAY, path, true, arguments, environment);
}

intptr_t __cdecl _wexecv(const wchar_t* const path, const wchar_t* const* const arguments) {
    return libc::start_wide(_P_OVERLAY, path, false, arguments, nullptr);
}

intptr_t __cdecl _wexecve(const wchar_t* const path, const wchar_t* const* const arguments,
                          const wchar_t* const* const environment) {
    return libc::start_wide(_P_OVERLAY, path, false, arguments, environment);
}

intptr_t __cdecl _wexecvp(const wchar_t* const path, const wchar_t* const* const arguments) {
    return libc::start_wide(_P_OVERLAY, path, true, arguments, nullptr);
}

intptr_t __cdecl _wexecvpe(const wchar_t* const path, const wchar_t* const* const arguments,
                           const wchar_t* const* const environment) {
    return libc::start_wide(_P_OVERLAY, path, true, arguments, environment);
}

intptr_t __cdecl _execl(const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(_P_OVERLAY, path, false, false, argument, list);
    va_end(list);
    return result;
}

intptr_t __cdecl _execle(const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(_P_OVERLAY, path, false, true, argument, list);
    va_end(list);
    return result;
}

intptr_t __cdecl _execlp(const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(_P_OVERLAY, path, true, false, argument, list);
    va_end(list);
    return result;
}

intptr_t __cdecl _execlpe(const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(_P_OVERLAY, path, true, true, argument, list);
    va_end(list);
    return result;
}

intptr_t __cdecl _wexecl(const wchar_t* const path, const wchar_t* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(_P_OVERLAY, path, false, false, argument, list);
    va_end(list);
    return result;
}

intptr_t __cdecl _wexecle(const wchar_t* const path, const wchar_t* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(_P_OVERLAY, path, false, true, argument, list);
    va_end(list);
    return result;
}

intptr_t __cdecl _wexeclp(const wchar_t* const path, const wchar_t* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(_P_OVERLAY, path, true, false, argument, list);
    va_end(list);
    return result;
}

intptr_t __cdecl _wexeclpe(const wchar_t* const path, const wchar_t* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(_P_OVERLAY, path, true, true, argument, list);
    va_end(list);
    return result;
}

// POSIX name (posix_names.cpp has the others).
intptr_t __cdecl execl(const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(_P_OVERLAY, path, false, false, argument, list);
    va_end(list);
    return result;
}

// POSIX name (posix_names.cpp has the others).
intptr_t __cdecl execle(const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(_P_OVERLAY, path, false, true, argument, list);
    va_end(list);
    return result;
}

// POSIX name (posix_names.cpp has the others).
intptr_t __cdecl execlp(const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(_P_OVERLAY, path, true, false, argument, list);
    va_end(list);
    return result;
}

// POSIX name (posix_names.cpp has the others).
intptr_t __cdecl execlpe(const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(_P_OVERLAY, path, true, true, argument, list);
    va_end(list);
    return result;
}

// POSIX name (posix_names.cpp has the others).
intptr_t __cdecl spawnl(const int mode, const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(mode, path, false, false, argument, list);
    va_end(list);
    return result;
}

// POSIX name (posix_names.cpp has the others).
intptr_t __cdecl spawnle(const int mode, const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(mode, path, false, true, argument, list);
    va_end(list);
    return result;
}

// POSIX name (posix_names.cpp has the others).
intptr_t __cdecl spawnlp(const int mode, const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(mode, path, true, false, argument, list);
    va_end(list);
    return result;
}

// POSIX name (posix_names.cpp has the others).
intptr_t __cdecl spawnlpe(const int mode, const char* const path, const char* const argument, ...) {
    va_list list;
    va_start(list, argument);
    const intptr_t result = libc::spawn_listed(mode, path, true, true, argument, list);
    va_end(list);
    return result;
}

}  // extern "C"
