// STXC array-decay, allowed forms: indexing keeps the bound, a range for
// and sizeof read it, a string literal carries it as its terminator, and
// a named helper (fixtures::Bounded, in the test's helper list) keeps it
// beside the pointer.
namespace fixtures {

struct Bounded final {
    template <unsigned long Count>
    explicit Bounded(const int (&array)[Count]) noexcept : data(array), count(Count) {}

    const int* data = nullptr;
    unsigned long count = 0U;
};

int indexed() {
    const int table[3] = {1, 2, 3};
    const int total = table[0] + table[2];
    return total;
}

int nested_index() {
    const int grid[2][2] = {{1, 2}, {3, 4}};
    const int corner = grid[1][1];
    return corner;
}

int ranged() {
    const int table[3] = {1, 2, 3};
    int total = 0;
    for (const int value : table) {
        total += value;
    }
    return total;
}

unsigned long counted() {
    const int table[3] = {1, 2, 3};
    const unsigned long count = sizeof(table) / sizeof(table[0]);
    return count;
}

const char* literal() {
    const char* const text = "text";
    return text;
}

const char* function_name() {
    const char* const name = __func__;
    return name;
}

int through_helper() {
    const int table[2] = {1, 2};
    const Bounded bounded(table);
    const int last = bounded.data[bounded.count - 1U];
    return last;
}

int reference_parameter(const int (&values)[4]) {
    const int first = values[0];
    return first;
}

} // namespace fixtures
