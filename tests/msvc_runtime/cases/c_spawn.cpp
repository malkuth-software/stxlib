// A child the C library starts inherits the standard streams: what it
// writes to stdout and stderr reaches the parent's, after the parent's own
// output, its stdin is the parent's, and its exit status comes back through
// _spawnv, _cwait and system. The class: a spawned process that loses its
// standard handles or its exit status. (Microsoft's documentation asks the
// caller to flush before a spawn, so the parent does.)

#include "case_support.hpp"

#include <process.h>
#include <string.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace {

int child(const char* const role) {
    const int first = fgetc(stdin);
    printf("child %s: stdin %s\n", role, first == EOF ? "at end" : "has data");
    printf("child %s: stdout reaches the parent's\n", role);
    fflush(stdout);
    return strcmp(role, "wait") == 0 ? 7 : 9;
}

} // namespace

int main(const int argc, char** const argv) {
    if (argc >= 2) return child(argv[argc - 1]);
    char self[MAX_PATH];
    const DWORD length = GetModuleFileNameA(nullptr, self, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        say("no module name");
        return 2;
    }
    printf("parent: before the children\n");
    fflush(stdout);
    const char* const wait_arguments[] = {"child", "wait", nullptr};
    const intptr_t status = _spawnv(_P_WAIT, self, wait_arguments);
    SAYF("parent: _P_WAIT child exit %d", static_cast<int>(status));
    const char* const nowait_arguments[] = {"child", "nowait", nullptr};
    const intptr_t process = _spawnv(_P_NOWAIT, self, nowait_arguments);
    int code = -1;
    const intptr_t waited = _cwait(&code, process, 0);
    SAYF("parent: _P_NOWAIT child exit %d, %s", code, waited == process ? "waited" : "not waited");
    // system runs a command through the command interpreter and returns its status.
    const int from_shell = system("exit 5");
    SAYF("parent: system exit %d", from_shell);
    SAYF("parent: system(NULL) %s", system(nullptr) != 0 ? "has an interpreter" : "has none");
    return 0;
}
