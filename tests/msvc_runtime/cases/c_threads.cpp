// The C library's per-thread state on threads it did not start
// (CreateThread, as a foreign library's threads are): errno, strtok's
// position and rand's sequence belong to the thread that set them, while
// the heap is one for all threads. The class: per-thread state shared by
// accident, or per-thread records missing on a thread the library never saw
// begin.

#include "case_support.hpp"

#include <errno.h>
#include <string.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace {

constexpr int thread_count = 8;
constexpr int rounds = 20000;

struct Work {
    int index;
    int wrong_errno;
    int wrong_token;
    int wrong_heap;
};

DWORD WINAPI run(void* const argument) {
    Work& work = *static_cast<Work*>(argument);
    char line[64];
    for (int round = 0; round < rounds; ++round) {
        // Each thread leaves its own errno: ERANGE on even threads, EINVAL-free success on odd ones.
        errno = 0;
        if (work.index % 2 == 0) {
            static_cast<void>(strtol("99999999999999999999", nullptr, 10));
        } else {
            static_cast<void>(strtol("12", nullptr, 10));
        }
        Sleep(0);
        const int expected = work.index % 2 == 0 ? ERANGE : 0;
        if (errno != expected) work.wrong_errno = work.wrong_errno + 1;
        // strtok keeps its position per thread.
        snprintf(line, sizeof line, "t%d a%d b%d", work.index, round, round + 1);
        const char* const first = strtok(line, " ");
        Sleep(0);
        const char* const second = strtok(nullptr, " ");
        char expected_second[16];
        snprintf(expected_second, sizeof expected_second, "a%d", round);
        if (first == nullptr || second == nullptr || strcmp(second, expected_second) != 0) work.wrong_token = work.wrong_token + 1;
        // Blocks move between threads' allocations and releases.
        char* const block = static_cast<char*>(malloc(64 + static_cast<size_t>(round % 512)));
        if (block == nullptr) {
            work.wrong_heap = work.wrong_heap + 1;
        } else {
            memset(block, work.index, 64);
            char* const grown = static_cast<char*>(realloc(block, 4096));
            if (grown == nullptr || grown[63] != static_cast<char>(work.index)) work.wrong_heap = work.wrong_heap + 1;
            free(grown == nullptr ? block : grown);
        }
    }
    return 0;
}

} // namespace

int main() {
    Work works[thread_count];
    HANDLE threads[thread_count];
    for (int index = 0; index < thread_count; ++index) {
        works[index] = Work{index, 0, 0, 0};
        threads[index] = CreateThread(nullptr, 0, run, &works[index], 0, nullptr);
        if (threads[index] == nullptr) {
            say("CreateThread failed");
            return 2;
        }
    }
    WaitForMultipleObjects(thread_count, threads, TRUE, INFINITE);
    int wrong = 0;
    for (int index = 0; index < thread_count; ++index) {
        CloseHandle(threads[index]);
        SAYF("thread %d: errno wrong %d, strtok wrong %d, heap wrong %d", index, works[index].wrong_errno, works[index].wrong_token,
             works[index].wrong_heap);
        wrong = wrong + works[index].wrong_errno + works[index].wrong_token + works[index].wrong_heap;
    }
    // The main thread's errno is its own.
    errno = EDOM;
    HANDLE const other = CreateThread(nullptr, 0, run, &works[1], 0, nullptr);
    WaitForSingleObject(other, INFINITE);
    CloseHandle(other);
    SAYF("main errno after another thread ran: %s", errno == EDOM ? "EDOM" : "changed");
    return wrong == 0 ? 0 : 1;
}
