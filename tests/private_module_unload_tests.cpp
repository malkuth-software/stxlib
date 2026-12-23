// Private modules' ends (include/stxlib/module_release.hpp): the class of
// leak where a module unloaded from a running program leaves its allocator's
// memory, its never-destroyed statics or its thread-exit hooks behind (the
// guest UI evidence, 2026-12-21: about 245 KB per module, after one cycle
// and after ten, under LeakSanitizer). Two separately linked copies of one
// module, each with its own private STXlib state, are loaded together, run
// a round each and are unloaded; 200 rounds. After every round:
// - the process's mappings are as many as after the first (Linux,
//   /proc/self/maps): no region, huge mapping or heap table stays;
// - a pthread key made now has the index one made after the first round
//   had (pthread_key_create takes the lowest free index): both modules'
//   thread-exit keys were deleted;
// - SIGPIPE has the disposition, and this thread the mask and the pending
//   signals, that they had before the first round, though each module wrote
//   to closed peers (a raised SIGPIPE would end this program);
// and LeakSanitizer, where the build has it, reports nothing at exit. Linux
// only (CMakeLists.txt).

#include <cstdio>
#include <cstring>

#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>

namespace {

constexpr int rounds = 200;

int count_mappings() noexcept {
    std::FILE* const maps = std::fopen("/proc/self/maps", "r");
    if (maps == nullptr) return -1;
    int lines = 0;
    char buffer[512];
    while (std::fgets(buffer, sizeof(buffer), maps) != nullptr) {
        if (std::strchr(buffer, '\n') != nullptr) lines = lines + 1;
    }
    static_cast<void>(std::fclose(maps));
    return lines;
}

// The index the next key gets, probed by making and deleting one.
long next_key_index() noexcept {
    pthread_key_t key{};
    if (::pthread_key_create(&key, nullptr) != 0) return -1;
    const long index = static_cast<long>(key);
    static_cast<void>(::pthread_key_delete(key));
    return index;
}

// SIGPIPE is at its default, unblocked and not pending.
bool pipe_signal_untouched() noexcept {
    struct sigaction action {};
    sigset_t blocked{};
    sigset_t waiting{};
    if (::sigaction(SIGPIPE, nullptr, &action) != 0 || ::pthread_sigmask(SIG_BLOCK, nullptr, &blocked) != 0 ||
        ::sigpending(&waiting) != 0) {
        return false;
    }
    return action.sa_handler == SIG_DFL && sigismember(&blocked, SIGPIPE) == 0 && sigismember(&waiting, SIGPIPE) == 0;
}

using Round = int (*)() noexcept;

bool run_round(const char* const first, const char* const second) noexcept {
    void* const one = ::dlopen(first, RTLD_NOW | RTLD_LOCAL);
    void* const two = ::dlopen(second, RTLD_NOW | RTLD_LOCAL);
    if (one == nullptr || two == nullptr) {
        std::fprintf(stderr, "dlopen: %s\n", ::dlerror());
        return false;
    }
    const Round run_one = reinterpret_cast<Round>(::dlsym(one, "stxlib_private_module_round"));
    const Round run_two = reinterpret_cast<Round>(::dlsym(two, "stxlib_private_module_round"));
    if (run_one == nullptr || run_two == nullptr) {
        std::fprintf(stderr, "dlsym: %s\n", ::dlerror());
        return false;
    }
    const int one_result = run_one();
    const int two_result = run_two();
    if (one_result != 0 || two_result != 0) {
        std::fprintf(stderr, "module rounds failed: %d %d\n", one_result, two_result);
        return false;
    }
    if (::dlclose(two) != 0 || ::dlclose(one) != 0) {
        std::fprintf(stderr, "dlclose: %s\n", ::dlerror());
        return false;
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: stxlib_private_module_unload_tests <first module> <second module>\n");
        return 2;
    }
    // The parent may have left SIGPIPE ignored: this program starts from the
    // default, under which an unheld signal ends it.
    static_cast<void>(::signal(SIGPIPE, SIG_DFL));
    if (!run_round(argv[1], argv[2])) return 1;
    const int mappings = count_mappings();
    const long key_index = next_key_index();
    for (int round = 1; round < rounds; ++round) {
        if (!run_round(argv[1], argv[2])) return 1;
        const int now = count_mappings();
        const long key_now = next_key_index();
        if (!pipe_signal_untouched()) {
            std::fprintf(stderr, "round %d: a module changed SIGPIPE's disposition, mask or pending state\n", round);
            return 1;
        }
        if (now != mappings || key_now != key_index) {
            std::fprintf(stderr, "round %d: %d mappings (first round %d), next key %ld (first round %ld)\n", round,
                         now, mappings, key_now, key_index);
            return 1;
        }
    }
    std::printf("%d rounds: %d mappings, next key %ld each round\n", rounds, mappings, key_index);
    return 0;
}
