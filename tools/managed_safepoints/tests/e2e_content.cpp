// The plugin through clang (clang_profile.cmake): content compiled with
// -fpass-plugin at -O2, its IR checked for the mark, the polls, a bracket
// around the foreign call, and the boundary left alone. Uses no STXlib
// header, so the test needs nothing but the compiler.

extern "C" int foreign_sum(const int* values, unsigned long count);

// What STXLIB_MANAGED_BOUNDARY expands to, written out (no STXlib header).
[[clang::annotate("stxlib.managed.boundary")]] int boundary_total(const int* values, unsigned long count) {
    int total = 0;
    for (unsigned long index = 0; index < count; ++index) {
        total += values[index];
    }
    return total;
}

int content(int* values, unsigned long count) {
    for (unsigned long index = 0; index < count; ++index) {
        values[index] = values[index] * 3 + 1;
    }
    return foreign_sum(values, count) + boundary_total(values, count);
}
