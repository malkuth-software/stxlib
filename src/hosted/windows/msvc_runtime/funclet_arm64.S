// The arm64 thunk structured_handler.cpp runs a __finally funclet through.
// Apart from thunks_arm64.S, which goes with the C++ funclets.

#include "funclet_thunk_arm64.h"

    .text

// void stxlib_msvc_call_funclet(funclet, first, second, nonvolatiles):
// the same without the guard, for an SEH __finally funclet (x0 = abnormal
// termination, x1 = the parent's frame pointer), whose exceptions the
// system dispatches as nested exceptions. No language handler: an
// exception passes through this frame.
STXLIB_FUNCLET_THUNK stxlib_msvc_call_funclet
