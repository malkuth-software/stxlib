// The negative control of tests/web_own_malloc_link_tests.py: a web program
// that links no STXlib and keeps Emscripten's default heap (MALLOC=dlmalloc),
// whose link map must show libmalloc's members. Built, never run.

#include <cstdlib>
#include <vector>

int main() {
    std::vector<int> numbers(100, 1);
    void* const block = std::malloc(64);
    std::free(block);
    return numbers[0] - 1;
}
