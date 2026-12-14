// _callnewh (Learn, "_callnewh"): calls the C++ new-handler when one is
// installed and returns 1, else returns 0. The new-handler is libc++'s
// (std::set_new_handler); a handler may throw std::bad_alloc, so this file
// is compiled with exceptions (own_runtime/CMakeLists.txt).

#include <malloc.h>

#include <new>

extern "C" int __cdecl _callnewh(const size_t size) {
    static_cast<void>(size);
    const std::new_handler handler = std::get_new_handler();
    if (handler == nullptr) return 0;
    handler();
    return 1;
}
