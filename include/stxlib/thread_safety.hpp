#pragma once

// Clang's thread-safety analysis (STXC F1): the marks that let the compiler
// prove which lock guards which data, and that every access holds it.
// Under Clang the marks expand to its capability attributes; elsewhere to
// nothing. A build with STXLIB_THREAD_SAFETY on (CMakeLists.txt; the
// default under Clang) compiles with -Wthread-safety -Werror=thread-safety,
// so an access to guarded data without its lock does not compile.
//
// The vocabulary (clang.llvm.org/docs/ThreadSafetyAnalysis.html):
//   STXLIB_CAPABILITY(name)   a type that is a lock, or a role such as a
//                             thread (on the class head);
//   STXLIB_SCOPED_CAPABILITY  a type that holds a lock for its lifetime;
//   STXLIB_GUARDED_BY(lock)   a field read or written only with `lock` held;
//   STXLIB_PT_GUARDED_BY(lock) a pointer whose target is guarded so;
//   STXLIB_REQUIRES(...)      a function its caller calls with the locks held;
//   STXLIB_EXCLUDES(...)      a function its caller calls without them;
//   STXLIB_ACQUIRE(...), STXLIB_RELEASE(...), STXLIB_TRY_ACQUIRE(result, ...)
//                             a function that takes, lets go of, or tries to
//                             take the locks;
//   STXLIB_ASSERT_CAPABILITY(lock) a function that returns only when `lock`
//                             (or the role) is held, checking it at run time;
//   STXLIB_RETURN_CAPABILITY(lock) a function that returns a reference to
//                             `lock`;
//   STXLIB_NO_THREAD_SAFETY_ANALYSIS a function whose body the analysis
//                             skips: only the lock primitives themselves,
//                             whose bodies are the host's calls.
// These go after the declarator (the GNU spelling: the only one guarded_by
// has, and the one whose arguments may name the function's parameters).
//
// The lock primitives' own members carry one leading mark on the line
// before them instead, so the declaration line itself stays as the IC
// declarations name it (include/stxlib/*.ic.toml):
//   STXLIB_LOCK_FUNCTION      takes the object's own capability;
//   STXLIB_TRY_LOCK_FUNCTION  takes it when it returns true;
//   STXLIB_UNLOCK_FUNCTION    lets go of it;
//   STXLIB_LOCK_STATE_FUNCTION changes a lock object's state in a way the
//                             analysis does not follow (moves, release).
// Each also skips the member's body. The class marks go on a forward
// declaration before the class (the attributes are inherited by the
// definition), for the same reason.

#if defined(__clang__) && defined(__has_attribute)
#if __has_attribute(capability) && __has_attribute(guarded_by)
#define STXLIB_THREAD_SAFETY_ATTRIBUTES 1
#endif
#endif

#if defined(STXLIB_THREAD_SAFETY_ATTRIBUTES)
#define STXLIB_CAPABILITY(name) [[clang::capability(name)]]
#define STXLIB_SCOPED_CAPABILITY [[clang::scoped_lockable]]
#define STXLIB_GUARDED_BY(lock) __attribute__((guarded_by(lock)))
#define STXLIB_PT_GUARDED_BY(lock) __attribute__((pt_guarded_by(lock)))
#define STXLIB_REQUIRES(...) __attribute__((requires_capability(__VA_ARGS__)))
#define STXLIB_EXCLUDES(...) __attribute__((locks_excluded(__VA_ARGS__)))
#define STXLIB_ACQUIRE(...) __attribute__((acquire_capability(__VA_ARGS__)))
#define STXLIB_RELEASE(...) __attribute__((release_capability(__VA_ARGS__)))
#define STXLIB_TRY_ACQUIRE(...) __attribute__((try_acquire_capability(__VA_ARGS__)))
#define STXLIB_ASSERT_CAPABILITY(lock) __attribute__((assert_capability(lock)))
#define STXLIB_RETURN_CAPABILITY(lock) __attribute__((lock_returned(lock)))
#define STXLIB_NO_THREAD_SAFETY_ANALYSIS __attribute__((no_thread_safety_analysis))
#define STXLIB_LOCK_FUNCTION [[clang::acquire_capability, clang::no_thread_safety_analysis]]
#define STXLIB_TRY_LOCK_FUNCTION [[clang::try_acquire_capability(true), clang::no_thread_safety_analysis]]
#define STXLIB_UNLOCK_FUNCTION [[clang::release_capability, clang::no_thread_safety_analysis]]
#define STXLIB_LOCK_STATE_FUNCTION [[clang::no_thread_safety_analysis]]
#else
#define STXLIB_CAPABILITY(name)
#define STXLIB_SCOPED_CAPABILITY
#define STXLIB_GUARDED_BY(lock)
#define STXLIB_PT_GUARDED_BY(lock)
#define STXLIB_REQUIRES(...)
#define STXLIB_EXCLUDES(...)
#define STXLIB_ACQUIRE(...)
#define STXLIB_RELEASE(...)
#define STXLIB_TRY_ACQUIRE(...)
#define STXLIB_ASSERT_CAPABILITY(lock)
#define STXLIB_RETURN_CAPABILITY(lock)
#define STXLIB_NO_THREAD_SAFETY_ANALYSIS
#define STXLIB_LOCK_FUNCTION
#define STXLIB_TRY_LOCK_FUNCTION
#define STXLIB_UNLOCK_FUNCTION
#define STXLIB_LOCK_STATE_FUNCTION
#endif
