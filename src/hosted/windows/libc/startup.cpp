// The startup seam and the end of a program: the corecrt_startup.h entries
// STXlib's startup shim calls (argv, the initial environment, the exit
// tables, the initializer walks, the application type), and exit, _exit,
// _Exit, quick_exit, abort, terminate, signal, raise, _assert and
// _set_abort_behavior.
//
// The command line is the process's UTF-16 one (GetCommandLineW), split by
// Microsoft's documented rules (Learn, "Parsing C++ command-line
// arguments"): white space separates arguments outside quotes; 2n
// backslashes before a quote give n backslashes and the quote toggles
// quoting; 2n+1 backslashes before a quote give n backslashes and a literal
// quote; other backslashes are literal; inside quotes, a quote directly
// after a closing quote is literal. The program name ends at the first
// quote when it begins with one, else at white space, and keeps its
// backslashes. Narrow arguments and the narrow environment are UTF-8 (an
// unpaired surrogate becomes U+FFFD). Wildcard expansion
// (_crt_argv_expanded_arguments) is not done: the arguments arrive as given.
//
// The exit tables are growable arrays of function pointers in the layout
// corecrt_startup.h gives. Each run takes the last entry, calls it with no
// lock held and looks again, so a function registered while the table runs
// is run too (C17 7.22.4.4; [basic.start.term]). Once the process is
// ending (ExitProcess has stopped the other threads, which may hold the
// tables' lock), a table whose lock is taken is skipped, not waited for.
//
// quick_exit runs the at_quick_exit table and ends the process without
// flushing a stream (C17 7.22.4.7).
//
// An environment or argument array that cannot be built whole is not built:
// what was made is freed and the call fails.
//
// exit from a DLL: the program's exit sequence is the program image's (its
// atexit table and streams), so a DLL's exit hands over to the program
// image's library when the program is an STXlib image, through the one
// function each image exports, stxlib_libc_program_exit; otherwise it runs
// its own image's end and ends the process. README.md lists this hand-off
// as the only one between images.

#include "libc_internal.hpp"

#include <corecrt_startup.h>
#include <eh.h>
#include <process.h>
#include <signal.h>
#include <string.h>

// Every image exports its exit for the others (program_exit below).
extern "C" __declspec(dllexport) void __cdecl stxlib_libc_program_exit(int status, int quick);

namespace stxlib::windows_libc {

namespace {

// ---- arguments ------------------------------------------------------------------

constinit int argument_count = 0;
constinit char** narrow_arguments = nullptr;
constinit wchar_t** wide_arguments = nullptr;
constinit char** narrow_environment = nullptr;
constinit wchar_t** wide_environment = nullptr;
constinit char* narrow_winmain_line = nullptr;
constinit bool program_image = false;

bool is_space(const wchar_t unit) noexcept {
    const bool result = unit == L' ' || unit == L'\t';
    return result;
}

// Splits line into arguments; returns the count and, with out non-null,
// writes the arguments (each terminated) into text and their starts into out.
int split_command_line(const wchar_t* const line, wchar_t** const out, wchar_t* text) noexcept {
    int count = 0;
    const wchar_t* cursor = line;
    // The program name.
    if (out != nullptr) out[count] = text;
    if (*cursor == L'"') {
        cursor = cursor + 1;
        while (*cursor != L'\0' && *cursor != L'"') {
            if (text != nullptr) *text++ = *cursor;
            cursor = cursor + 1;
        }
        if (*cursor == L'"') cursor = cursor + 1;
    } else {
        while (*cursor != L'\0' && !is_space(*cursor)) {
            if (text != nullptr) *text++ = *cursor;
            cursor = cursor + 1;
        }
    }
    if (text != nullptr) *text++ = L'\0';
    count = 1;
    for (;;) {
        while (is_space(*cursor)) cursor = cursor + 1;
        if (*cursor == L'\0') break;
        if (out != nullptr) out[count] = text;
        bool quoted = false;
        for (;;) {
            size_t backslashes = 0;
            while (*cursor == L'\\') {
                backslashes = backslashes + 1;
                cursor = cursor + 1;
            }
            if (*cursor == L'"') {
                for (size_t index = 0; index < backslashes / 2; ++index) {
                    if (text != nullptr) *text++ = L'\\';
                }
                if (backslashes % 2 == 1) {
                    if (text != nullptr) *text++ = L'"';
                    cursor = cursor + 1;
                    continue;
                }
                if (quoted && cursor[1] == L'"') {
                    if (text != nullptr) *text++ = L'"';
                    cursor = cursor + 2;
                    continue;
                }
                quoted = !quoted;
                cursor = cursor + 1;
                continue;
            }
            for (size_t index = 0; index < backslashes; ++index) {
                if (text != nullptr) *text++ = L'\\';
            }
            if (*cursor == L'\0' || (!quoted && is_space(*cursor))) break;
            if (text != nullptr) *text++ = *cursor;
            cursor = cursor + 1;
        }
        if (text != nullptr) *text++ = L'\0';
        count = count + 1;
    }
    return count;
}

// The wide arguments in one allocation: the pointer array (with a null
// entry after the last) followed by the text.
bool build_wide_arguments() noexcept {
    if (wide_arguments != nullptr) return true;
    const wchar_t* const line = GetCommandLineW();
    const size_t length = wcslen(line);
    const int count = split_command_line(line, nullptr, nullptr);
    const size_t pointers = (static_cast<size_t>(count) + 1) * sizeof(wchar_t*);
    const size_t text_units = length + static_cast<size_t>(count) + 1;
    void* const block = own_allocate(pointers + text_units * sizeof(wchar_t));
    if (block == nullptr) return false;
    wchar_t** const array = static_cast<wchar_t**>(block);
    wchar_t* const text = reinterpret_cast<wchar_t*>(static_cast<unsigned char*>(block) + pointers);
    static_cast<void>(split_command_line(line, array, text));
    array[count] = nullptr;
    wide_arguments = array;
    argument_count = count;
    return true;
}

char* narrow_lenient(const wchar_t* const text) noexcept {
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return nullptr;
    char* const result = static_cast<char*>(own_allocate(static_cast<size_t>(bytes)));
    if (result == nullptr) return nullptr;
    static_cast<void>(WideCharToMultiByte(CP_UTF8, 0, text, -1, result, bytes, nullptr, nullptr));
    return result;
}

// Frees a null-terminated array of separately allocated strings.
template <class Text>
void free_array(Text** const array) noexcept {
    if (array == nullptr) return;
    for (size_t index = 0; array[index] != nullptr; ++index) own_release(array[index]);
    own_release(array);
}

bool build_narrow_arguments() noexcept {
    if (narrow_arguments != nullptr) return true;
    if (!build_wide_arguments()) return false;
    char** const array = static_cast<char**>(own_zeroed(static_cast<size_t>(argument_count) + 1, sizeof(char*)));
    if (array == nullptr) return false;
    for (int index = 0; index < argument_count; ++index) {
        array[index] = narrow_lenient(wide_arguments[index]);
        if (array[index] == nullptr) {
            free_array(array);
            return false;
        }
    }
    narrow_arguments = array;
    return true;
}

wchar_t** build_wide_environment() noexcept {
    wchar_t* const block = GetEnvironmentStringsW();
    if (block == nullptr) return nullptr;
    size_t count = 0;
    for (const wchar_t* entry = block; *entry != L'\0'; entry = entry + wcslen(entry) + 1) {
        if (*entry != L'=') count = count + 1;
    }
    wchar_t** array = static_cast<wchar_t**>(own_zeroed(count + 1, sizeof(wchar_t*)));
    if (array != nullptr) {
        size_t index = 0;
        for (const wchar_t* entry = block; *entry != L'\0'; entry = entry + wcslen(entry) + 1) {
            if (*entry == L'=') continue;
            const size_t bytes = (wcslen(entry) + 1) * sizeof(wchar_t);
            wchar_t* const copy = static_cast<wchar_t*>(own_allocate(bytes));
            if (copy == nullptr) {
                free_array(array);
                array = nullptr;
                break;
            }
            memcpy(copy, entry, bytes);
            array[index] = copy;
            index = index + 1;
        }
    }
    static_cast<void>(FreeEnvironmentStringsW(block));
    return array;
}

// RtlDllShutdownInProgress (ntdll, found by name: no SDK header declares
// it): true once ExitProcess has stopped the other threads and the modules
// are being detached.
bool process_ending() noexcept {
    using ShutdownQuery = BOOLEAN(NTAPI*)();
    HMODULE const ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) return false;
    const FARPROC found = GetProcAddress(ntdll, "RtlDllShutdownInProgress");
    if (found == nullptr) return false;
    const ShutdownQuery query = reinterpret_cast<ShutdownQuery>(reinterpret_cast<void*>(found));
    const bool result = query() != FALSE;
    return result;
}

// ---- exit tables -----------------------------------------------------------------

constinit Lock table_lock;
constinit _onexit_table_t program_exit_table{nullptr, nullptr, nullptr};
constinit _onexit_table_t program_quick_exit_table{nullptr, nullptr, nullptr};
constinit _tls_callback_type thread_local_exit_callback = nullptr;

int register_in(_onexit_table_t* const table, const _PVFV function) noexcept {
    Hold hold(table_lock);
    if ((*table)._last == (*table)._end) {
        const size_t used = static_cast<size_t>((*table)._last - (*table)._first);
        const size_t capacity = used == 0 ? 32 : used * 2;
        _PVFV* const grown = static_cast<_PVFV*>(own_resize((*table)._first, capacity * sizeof(_PVFV)));
        if (grown == nullptr) return -1;
        (*table)._first = grown;
        (*table)._last = grown + used;
        (*table)._end = grown + capacity;
    }
    *(*table)._last = function;
    (*table)._last = (*table)._last + 1;
    return 0;
}

void run_table(_onexit_table_t* const table) noexcept {
    const bool ending = process_ending();
    for (;;) {
        _PVFV function = nullptr;
        {
            const MaybeHold hold(table_lock, !ending);
            if (!hold.held()) return;
            if ((*table)._first == nullptr || (*table)._last == (*table)._first) {
                own_release((*table)._first);
                (*table)._first = nullptr;
                (*table)._last = nullptr;
                (*table)._end = nullptr;
                return;
            }
            (*table)._last = (*table)._last - 1;
            function = *(*table)._last;
        }
        if (function != nullptr) function();
    }
}

// ---- the end ---------------------------------------------------------------------

constinit Lock exit_lock;
constinit DWORD exiting_thread = 0;
constinit unsigned abort_behavior = _CALL_REPORTFAULT;
constinit terminate_handler terminate_function = nullptr;

using ProgramExit = decltype(&stxlib_libc_program_exit);

[[noreturn]] void end_image_and_process(const int status, const bool quick) noexcept {
    const DWORD self = GetCurrentThreadId();
    if (__atomic_load_n(&exiting_thread, __ATOMIC_ACQUIRE) == self) {
        // exit called again from an exit function: end without running more.
        if (!quick) flush_all_streams(true);
        ExitProcess(static_cast<UINT>(status));
    }
    exit_lock.acquire();  // held to the end: a second thread's exit waits here
    __atomic_store_n(&exiting_thread, self, __ATOMIC_RELEASE);
    if (quick) {
        run_table(&program_quick_exit_table);
    } else {
        if (thread_local_exit_callback != nullptr) thread_local_exit_callback(nullptr, DLL_PROCESS_DETACH, nullptr);
        run_table(&program_exit_table);
        flush_all_streams(false);
    }
    ExitProcess(static_cast<UINT>(status));
}

[[noreturn]] void program_exit(const int status, const bool quick) noexcept {
    if (!program_image) {
        HMODULE const program = GetModuleHandleW(nullptr);
        const FARPROC found = program == nullptr ? nullptr : GetProcAddress(program, "stxlib_libc_program_exit");
        if (found != nullptr) {
            const ProgramExit handover = reinterpret_cast<ProgramExit>(reinterpret_cast<void*>(found));
            // The DLL's own streams first: the program's end will not reach them
            // before its DLLs are detached. quick_exit flushes none.
            if (!quick) flush_all_streams(false);
            handover(status, quick ? 1 : 0);
        }
    }
    end_image_and_process(status, quick);
}

// ---- signals ----------------------------------------------------------------------

constexpr int signal_slots = 23;
constinit _crt_signal_t signal_handlers[signal_slots] = {};
constinit bool console_handler_installed = false;

bool accepted_signal(const int number) noexcept {
    const bool result = number == SIGINT || number == SIGILL || number == SIGABRT_COMPAT || number == SIGFPE ||
                        number == SIGSEGV || number == SIGTERM || number == SIGBREAK || number == SIGABRT;
    return result;
}

int slot_of(const int number) noexcept {
    const int slot = number == SIGABRT_COMPAT ? SIGABRT : number;
    return slot;
}

BOOL WINAPI console_control(const DWORD event) {
    const int number = event == CTRL_C_EVENT ? SIGINT : (event == CTRL_BREAK_EVENT ? SIGBREAK : 0);
    if (number == 0) return FALSE;
    const _crt_signal_t handler = __atomic_load_n(&signal_handlers[number], __ATOMIC_ACQUIRE);
    if (handler == SIG_DFL) return FALSE;
    if (handler == SIG_IGN) return TRUE;
    __atomic_store_n(&signal_handlers[number], SIG_DFL, __ATOMIC_RELEASE);
    handler(number);
    return TRUE;
}

}  // namespace

void exit_program(const int status) noexcept {
    program_exit(status, false);
}

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

// The program's end, for a DLL's library to reach (above). Exported from
// every image; only the program image's is ever looked up.
__declspec(dllexport) void __cdecl stxlib_libc_program_exit(const int status, const int quick) {
    libc::end_image_and_process(status, quick != 0);
}

void __cdecl _initterm(_PVFV* first, _PVFV* const last) {
    for (; first < last; ++first) {
        if (*first != nullptr) (*first)();
    }
}

int __cdecl _initterm_e(_PIFV* first, _PIFV* const last) {
    for (; first < last; ++first) {
        if (*first == nullptr) continue;
        const int status = (*first)();
        if (status != 0) return status;
    }
    return 0;
}

int __cdecl _initialize_onexit_table(_onexit_table_t* const table) {
    if (table == nullptr) return -1;
    if ((*table)._first != nullptr) return 0;
    (*table)._first = nullptr;
    (*table)._last = nullptr;
    (*table)._end = nullptr;
    return 0;
}

int __cdecl _register_onexit_function(_onexit_table_t* const table, const _onexit_t function) {
    if (table == nullptr) return -1;
    // corecrt_startup.h's foreign-interface note: an _onexit_t is called as a
    // _PVFV and its result is not read.
    const int status = libc::register_in(table, reinterpret_cast<_PVFV>(function));
    return status;
}

int __cdecl _execute_onexit_table(_onexit_table_t* const table) {
    if (table == nullptr) return -1;
    libc::run_table(table);
    return 0;
}

int __cdecl _crt_atexit(const _PVFV function) {
    const int status = libc::register_in(&libc::program_exit_table, function);
    return status;
}

int __cdecl _crt_at_quick_exit(const _PVFV function) {
    const int status = libc::register_in(&libc::program_quick_exit_table, function);
    return status;
}

void __cdecl _register_thread_local_exe_atexit_callback(const _tls_callback_type callback) {
    libc::thread_local_exit_callback = callback;
}

void __cdecl _set_app_type(const _crt_app_type type) {
    static_cast<void>(type);
    libc::program_image = true;
}

errno_t __cdecl _configure_narrow_argv(const _crt_argv_mode mode) {
    if (mode < _crt_argv_no_arguments || mode > _crt_argv_expanded_arguments) {
        libc::set_errno(EINVAL);
        return EINVAL;
    }
    libc::program_image = true;
    if (!libc::build_narrow_arguments()) {
        libc::set_errno(ENOMEM);
        return ENOMEM;
    }
    return 0;
}

errno_t __cdecl _configure_wide_argv(const _crt_argv_mode mode) {
    if (mode < _crt_argv_no_arguments || mode > _crt_argv_expanded_arguments) {
        libc::set_errno(EINVAL);
        return EINVAL;
    }
    libc::program_image = true;
    if (!libc::build_wide_arguments()) {
        libc::set_errno(ENOMEM);
        return ENOMEM;
    }
    return 0;
}

int __cdecl _initialize_narrow_environment(void) {
    if (libc::narrow_environment != nullptr) return 0;
    wchar_t** const wide = libc::build_wide_environment();
    if (wide == nullptr) return -1;
    size_t count = 0;
    while (wide[count] != nullptr) count = count + 1;
    char** const array = static_cast<char**>(libc::own_zeroed(count + 1, sizeof(char*)));
    if (array == nullptr) {
        libc::free_array(wide);
        return -1;
    }
    for (size_t index = 0; index < count; ++index) {
        array[index] = libc::narrow_lenient(wide[index]);
        if (array[index] == nullptr) {
            libc::free_array(array);
            libc::free_array(wide);
            return -1;
        }
    }
    libc::free_array(wide);
    libc::narrow_environment = array;
    return 0;
}

int __cdecl _initialize_wide_environment(void) {
    if (libc::wide_environment != nullptr) return 0;
    libc::wide_environment = libc::build_wide_environment();
    const int status = libc::wide_environment == nullptr ? -1 : 0;
    return status;
}

char** __cdecl _get_initial_narrow_environment(void) {
    if (libc::narrow_environment == nullptr) static_cast<void>(_initialize_narrow_environment());
    return libc::narrow_environment;
}

wchar_t** __cdecl _get_initial_wide_environment(void) {
    if (libc::wide_environment == nullptr) static_cast<void>(_initialize_wide_environment());
    return libc::wide_environment;
}

wchar_t* __cdecl _get_wide_winmain_command_line(void) {
    wchar_t* cursor = GetCommandLineW();
    if (*cursor == L'"') {
        cursor = cursor + 1;
        while (*cursor != L'\0' && *cursor != L'"') cursor = cursor + 1;
        if (*cursor == L'"') cursor = cursor + 1;
    } else {
        while (*cursor != L'\0' && !libc::is_space(*cursor)) cursor = cursor + 1;
    }
    while (libc::is_space(*cursor)) cursor = cursor + 1;
    return cursor;
}

char* __cdecl _get_narrow_winmain_command_line(void) {
    if (libc::narrow_winmain_line == nullptr) {
        libc::narrow_winmain_line = libc::narrow_lenient(_get_wide_winmain_command_line());
    }
    return libc::narrow_winmain_line;
}

int* __cdecl __p___argc(void) {
    return &libc::argument_count;
}

char*** __cdecl __p___argv(void) {
    return &libc::narrow_arguments;
}

wchar_t*** __cdecl __p___wargv(void) {
    return &libc::wide_arguments;
}

void __cdecl exit(const int status) {
    libc::program_exit(status, false);
}

void __cdecl quick_exit(const int status) {
    libc::program_exit(status, true);
}

void __cdecl _exit(const int status) {
    ExitProcess(static_cast<UINT>(status));
}

void __cdecl _Exit(const int status) {
    ExitProcess(static_cast<UINT>(status));
}

unsigned int __cdecl _set_abort_behavior(const unsigned int flags, const unsigned int mask) {
    const unsigned previous = __atomic_load_n(&libc::abort_behavior, __ATOMIC_ACQUIRE);
    const unsigned next = (previous & ~mask) | (flags & mask);
    __atomic_store_n(&libc::abort_behavior, next, __ATOMIC_RELEASE);
    return previous;
}

// abort (Learn, "abort"): raises SIGABRT; when its handler returns, or there
// is none, the process ends by __fastfail(FAST_FAIL_FATAL_APP_EXIT) while
// _CALL_REPORTFAULT is set (the release default) and with status 3
// otherwise. Streams are not flushed.
void __cdecl abort(void) {
    const _crt_signal_t handler = __atomic_load_n(&libc::signal_handlers[SIGABRT], __ATOMIC_ACQUIRE);
    if (handler != SIG_DFL && handler != SIG_IGN) {
        __atomic_store_n(&libc::signal_handlers[SIGABRT], SIG_DFL, __ATOMIC_RELEASE);
        handler(SIGABRT);
    }
    if ((__atomic_load_n(&libc::abort_behavior, __ATOMIC_ACQUIRE) & _CALL_REPORTFAULT) != 0) {
        __fastfail(FAST_FAIL_FATAL_APP_EXIT);
    }
    ExitProcess(3);
}

void __cdecl terminate() noexcept {
    const terminate_handler handler = __atomic_load_n(&libc::terminate_function, __ATOMIC_ACQUIRE);
    if (handler != nullptr) handler();
    abort();
}

terminate_handler __cdecl set_terminate(const terminate_handler handler) noexcept {
    const terminate_handler previous = __atomic_exchange_n(&libc::terminate_function, handler, __ATOMIC_ACQ_REL);
    return previous;
}

terminate_handler __cdecl _get_terminate() {
    const terminate_handler current = __atomic_load_n(&libc::terminate_function, __ATOMIC_ACQUIRE);
    return current;
}

// signal and raise (C17 7.14; Learn, "signal", "raise"): one handler per
// signal and image. SIGINT and SIGBREAK arrive from the console's control
// handler; SIGABRT from abort; the others only from raise (hardware faults
// are not turned into SIGFPE, SIGILL or SIGSEGV). A handler is reset to
// SIG_DFL before it is called. SIG_DFL ends the process with status 3.
_crt_signal_t __cdecl signal(const int number, const _crt_signal_t handler) {
    if (!libc::accepted_signal(number)) {
        libc::set_errno(EINVAL);
        return SIG_ERR;
    }
    const int slot = libc::slot_of(number);
    const _crt_signal_t previous = __atomic_exchange_n(&libc::signal_handlers[slot], handler, __ATOMIC_ACQ_REL);
    if ((slot == SIGINT || slot == SIGBREAK) && handler != SIG_DFL &&
        !__atomic_load_n(&libc::console_handler_installed, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&libc::console_handler_installed, true, __ATOMIC_RELEASE);
        static_cast<void>(SetConsoleCtrlHandler(&libc::console_control, TRUE));
    }
    return previous;
}

int __cdecl raise(const int number) {
    if (!libc::accepted_signal(number)) {
        libc::set_errno(EINVAL);
        return -1;
    }
    const int slot = libc::slot_of(number);
    const _crt_signal_t handler = __atomic_load_n(&libc::signal_handlers[slot], __ATOMIC_ACQUIRE);
    if (handler == SIG_IGN) return 0;
    if (handler == SIG_DFL) {
        if (slot == SIGABRT) abort();
        ExitProcess(3);
    }
    __atomic_store_n(&libc::signal_handlers[slot], SIG_DFL, __ATOMIC_RELEASE);
    handler(number);
    return 0;
}

// _assert and _wassert (Learn, "_assert, _wassert"): the message on
// standard error, then abort.
void __cdecl _assert(const char* const message, const char* const file, const unsigned line) {
    char number[16];
    int length = 0;
    unsigned value = line;
    char reversed[16];
    do {
        reversed[length] = static_cast<char>('0' + value % 10);
        length = length + 1;
        value = value / 10;
    } while (value != 0);
    for (int index = 0; index < length; ++index) number[index] = reversed[length - 1 - index];
    number[length] = '\0';
    const char* const parts[] = {"Assertion failed: ", message, ", file ", file, ", line ", number, "\n"};
    for (const char* const part : parts) {
        if (part != nullptr) static_cast<void>(libc::write_descriptor(2, part, strlen(part)));
    }
    abort();
}

void __cdecl _wassert(const wchar_t* const message, const wchar_t* const file, const unsigned line) {
    char* const narrow_message = message == nullptr ? nullptr : libc::narrow_lenient(message);
    char* const narrow_file = file == nullptr ? nullptr : libc::narrow_lenient(file);
    _assert(narrow_message, narrow_file, line);
}

}  // extern "C"
