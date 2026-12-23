/* What entries_arm64.S and entries_x64.S share.
 *
 * Each entry saves the registers its caller expects kept, with the stack and
 * the return address, as a Context (runtime.hpp), and calls its C++ body
 * with it as the fourth argument. A body that does not return leaves through
 * stxlib_exception_restore, which loads a Context. The entries do not change
 * a kept register, so their own unwind data only says where the return
 * address is. */

#include "hosted/exceptions/selection.hpp"

#if defined(__APPLE__)
#define STXLIB_NAME(name) _##name
#else
#define STXLIB_NAME(name) name
#endif

/* Private to the image unless its images share one runtime; Windows' exports
 * are listed in stxlib_msvc_runtime_stx.def. */
#if defined(_WIN32) || defined(STXLIB_STATE_SHARED)
#define STXLIB_ENTRY_VISIBILITY(name)
#elif defined(__APPLE__)
#define STXLIB_ENTRY_VISIBILITY(name) .private_extern STXLIB_NAME(name)
#else
#define STXLIB_ENTRY_VISIBILITY(name) .hidden name
#endif
