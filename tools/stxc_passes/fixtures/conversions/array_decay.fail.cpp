// STXC array-decay, forbidden forms: an array becomes a pointer to its
// first element and its bound is lost.
namespace fixtures {

int sum_pointer(const int* const values, const unsigned long count) {
    int total = 0;
    for (unsigned long index = 0U; index < count; ++index) {
        total += values[index];
    }
    return total;
}

int passed_as_pointer() {
    const int table[4] = {1, 2, 3, 4};
    const int total = sum_pointer(table, 4U); // expect: stxc-array-decay
    return total;
}

int held_as_pointer() {
    static const int table[2] = {1, 2};
    const int* const first = table; // expect: stxc-array-decay
    return *first;
}

int pointer_arithmetic() {
    const int table[3] = {1, 2, 3};
    const int* const end = table + 3; // expect: stxc-array-decay
    return *(end - 1);
}

int sum_parameter(const int values[4]) { // expect: stxc-array-decay-parameter
    const int total = values[0] + values[3];
    return total;
}

template <typename Element, unsigned long Count>
const Element* start_of(const Element (&array)[Count]) {
    const Element* const start = array; // expect: stxc-array-decay
    return start;
}

int use_start() {
    const int table[2] = {5, 6};
    const int first = *start_of(table);
    return first;
}

#define FIXTURE_FIRST(values) sum_pointer(values, 1U)

int decayed_in_macro() {
    const int table[1] = {7};
    const int first = FIXTURE_FIRST(table); // expect: stxc-array-decay
    return first;
}

} // namespace fixtures
