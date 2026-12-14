// STXlib's names first, std's after (owner, 2026-12-13; include/stxlib/prefer.hpp):
// in a scope that writes `using namespace std;` and includes prefer.hpp, an
// unqualified name means STXlib's whenever STXlib has that name, and std's
// only when it does not. If STXlib has a function name at all, only
// STXlib's overloads count.
//
// Only compiled, never run (CMakeLists.txt, ctests stxlib_prefer_*): lookup
// is decided at compile time, so the cases are static assertions and calls
// that must or must not compile. As it stands the file must compile. Each
// STXLIB_PREFER_REFUSAL_* define adds one use that must not compile:
//   THREE_ARGUMENTS  remove(first, last, value): std has a three-argument
//                    remove (<algorithm>), STXlib only remove(path); the call
//                    is refused, never sent to std's;
//   GLOBAL_SCOPE     the second inclusion at global scope, where std's names
//                    and STXlib's would be equally visible (ambiguous);
//   FIRST_INSIDE     the first inclusion inside a namespace, which would
//                    declare STXlib inside it.
// The cases hunt the class (any name both libraries have), so they name
// several kinds: a function object (find, remove), a variable template
// (byte_view), a type (StorageFor against no std type of that name) and a
// nested namespace (hash against std::hash).

#if defined(STXLIB_PREFER_REFUSAL_FIRST_INSIDE)
namespace first_inside {
#include "stxlib/prefer.hpp"
} // namespace first_inside
#endif

#include "stxlib/prefer.hpp"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <vector>

#if defined(STXLIB_PREFER_REFUSAL_GLOBAL_SCOPE)
#include "stxlib/prefer.hpp"
#endif

namespace prefer_cases {

using namespace std;
#include "stxlib/prefer.hpp"

// A name both have means STXlib's: `find` is STXlib's function object, not
// std's function template (decltype of an overload set would not compile).
static_assert(__is_same(decltype(find), const stxlib::find_t), "find is STXlib's");
static_assert(__is_same(decltype(remove), const stxlib::remove_t), "remove is STXlib's, not std's or the C library's");
static_assert(__is_same(decltype(call_once), const stxlib::call_once_t), "call_once is STXlib's");
static_assert(find(stxlib::TextView("abcabc"), stxlib::TextView("ca")) == 2, "find calls STXlib's operator()");

// A variable template: byte_view<char> is STXlib's.
static_assert(__is_same(decltype(byte_view<char>), const stxlib::byte_view_t<char>), "byte_view is STXlib's");

// A nested namespace: `hash` is stxlib::hash (an alias), not std::hash.
static_assert(__is_same(decltype(hash::blake2s), const stxlib::hash::blake2s_t), "hash is STXlib's namespace");

// A name STXlib does not have falls through to std's.
[[nodiscard]] int smallest_after_sort() {
    vector<int> values{3, 1, 2};
    sort(values.begin(), values.end());
    const int result = min(values[0], values[1]);
    return result;
}
static_assert(max(2, 5) == 5, "max is std's: STXlib has no max");

#if defined(STXLIB_PREFER_REFUSAL_THREE_ARGUMENTS)
[[nodiscard]] vector<int>::iterator removed_twos(vector<int>& values) {
    vector<int>::iterator result = remove(values.begin(), values.end(), 2);
    return result;
}
#endif

} // namespace prefer_cases

// The second inclusion also works at block scope.
[[nodiscard]] stxlib::usize found_in_block() {
    using namespace std;
#include "stxlib/prefer.hpp"
    const usize result = find(TextView("needle in"), TextView("in"));
    return result;
}

// Without prefer.hpp nothing changes: std's names are std's.
namespace without_prefer {
using namespace std;
static_assert(max(2, 5) == 5, "std's max");
[[nodiscard]] int removed_count() {
    vector<int> values{2, 1, 2};
    const vector<int>::iterator end = remove(values.begin(), values.end(), 2);
    const int result = static_cast<int>(end - values.begin());
    return result;
}
} // namespace without_prefer
