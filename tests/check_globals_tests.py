#!/usr/bin/env python3
"""tools/check_globals.py's own tests (STXC F4): each kind is admitted (a
lock of the file's own among them: marked as a capability, with an acquire
function and only atomic state), each unsafe global is found (a lock type
without the mark, a marked one with plain state, and a marked one with no
acquire function among them), constants and functions are not globals, and
the allowance is shrink-only."""
from __future__ import annotations

import subprocess
import sys
import tempfile
from pathlib import Path

TOOL = Path(__file__).resolve().parent.parent / 'tools' / 'check_globals.py'

SAFE = r'''
#include <atomic>
namespace demo {
constexpr int limit = 4;
const char* const name = "x";
std::atomic<int> counter{0};
stxlib::Mutex lock{};
int guarded STXLIB_GUARDED_BY(lock){0};
class STXLIB_CAPABILITY("hand") HandLock final {
public:
    STXLIB_TRY_LOCK_FUNCTION bool take() noexcept { return !taken_.exchange(true); }
    STXLIB_UNLOCK_FUNCTION void give_back() noexcept { taken_.store(false); }
private:
    std::atomic<bool> taken_{false};
};
HandLock hand{};
int held STXLIB_GUARDED_BY(hand){0};
thread_local int depth{0};
thread_local void* last{nullptr};
struct Record final { int a{0}; };
static_assert(__is_trivially_destructible(Record), "trivial");
thread_local Record record{};
// globals: before threads (started)
constinit int configured{0};
int function(int (*callback)(int)) noexcept;
Thing& Thing::operator=(Thing&&) noexcept = default;
void body() {
    static constexpr int table[2] = {1, 2};
    const int local = 3;
    int x{local};
}
} // namespace demo
'''

UNSAFE = r'''
namespace demo {
int plain{0};
const char* changing = "x";
struct Big final { ~Big(); };
thread_local Big big{};
constinit int unflagged{0};
void body() {
    static int calls = 0;
}
class Holder final {
    static int shared;
};
class Unmarked final { int taken_{0}; };
Unmarked unmarked_lock{};
class STXLIB_CAPABILITY("plain") PlainState final {
public:
    STXLIB_TRY_LOCK_FUNCTION bool take() noexcept { return taken_++ == 0; }
private:
    int taken_{0};
};
PlainState plain_state{};
class STXLIB_CAPABILITY("idle") NoAcquire final {
    std::atomic<bool> taken_{false};
};
NoAcquire no_acquire{};
} // namespace demo
'''


def run(directory: Path, *extra: str) -> tuple[int, str]:
    result = subprocess.run([sys.executable, '-B', str(TOOL), '--root', str(directory), *extra, '.'],
                            capture_output=True, text=True, check=False)
    return result.returncode, result.stdout


def main() -> int:
    failures = 0

    def expect(held: bool, what: str) -> None:
        nonlocal failures
        if not held:
            print('check_globals_tests: ' + what)
            failures += 1

    with tempfile.TemporaryDirectory() as temporary:
        directory = Path(temporary)
        (directory / 'safe.cpp').write_text(SAFE, encoding='utf-8')
        status, output = run(directory)
        expect(status == 0, 'the safe kinds were refused:\n' + output)
        (directory / 'unsafe.cpp').write_text(UNSAFE, encoding='utf-8')
        status, output = run(directory)
        expect(status == 1, 'the unsafe globals passed')
        for name in ('plain', 'changing', 'big', 'unflagged', 'calls', 'shared', 'unmarked_lock', 'plain_state', 'no_acquire'):
            expect(f' {name}: ' in output, name + ' was not found:\n' + output)
        allowance = directory / 'allowance.txt'
        allowance.write_text(''.join(f'unsafe.cpp {n}\n' for n in
                                     ('plain', 'changing', 'big', 'unflagged', 'calls', 'shared', 'unmarked_lock', 'plain_state', 'no_acquire', 'gone')),
                             encoding='utf-8')
        status, output = run(directory, '--allowance', str(allowance))
        expect(status == 1 and 'STALE unsafe.cpp gone' in output, 'a stale allowance line passed:\n' + output)
        status, output = run(directory, '--allowance', str(allowance), '--write-allowance')
        status, output = run(directory, '--allowance', str(allowance))
        expect(status == 0, 'the written allowance did not pass:\n' + output)
        expect('gone' not in allowance.read_text(encoding='utf-8'), 'write-allowance kept a stale line')
    if failures:
        return 1
    print('check_globals_tests: passed')
    return 0


if __name__ == '__main__':
    sys.exit(main())
