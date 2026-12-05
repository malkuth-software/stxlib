# MSVC C++ runtime: references

The clean-room record for `src/hosted/windows/msvc_runtime/` and its conformance
suite (`tests/msvc_runtime/`, `tools/msvc_runtime/`). The runtime was written
without reading Microsoft's ehdata or vcruntime headers or sources, Wine's or
ReactOS's code. Wine and ReactOS bug lists may serve as test ideas only; none
was used in this round. Microsoft's vcruntime was used only as a binary
oracle: the conformance programs run against it and against this runtime,
and their outputs are compared.

Every source consulted, with the date it was read:

## LLVM 22.1.8 (Apache-2.0 with LLVM exceptions), tag llvmorg-22.1.8

Read 2026-11-16 from the release source archive
(`llvm-project-22.1.8.src.tar.xz`):

| File | What it gave |
| --- | --- |
| `llvm/lib/CodeGen/AsmPrinter/WinException.cpp` | FuncInfo, unwind map, try map, handler type, ip-to-state layouts (`emitCXXFrameHandler3Table`); the x64 UnwindHelp field; ParentFrameOffset; image-relative references; funclet entry and state numbering |
| `clang/lib/CodeGen/MicrosoftCXXABI.cpp` | ThrowInfo, CatchableTypeArray, CatchableType, TypeDescriptor and their flags; RTTI CompleteObjectLocator, ClassHierarchyDescriptor, BaseClassDescriptor and attribute bits; `__RTDynamicCast`, `__RTtypeid`, `__RTCastToVoid` signatures; the type_info vtable symbol; thread-safe statics (`_Init_thread_header`, `_footer`, `_abort`, `_Init_thread_epoch`, the N2325 algorithm) |
| `llvm/lib/CodeGen/WinEHPrepare.cpp` | state numbering of try, catch and cleanup regions; catch-all versus typed handlers |
| `llvm/include/llvm/CodeGen/WinEHFuncInfo.h` | the state tables' fields |
| `llvm/lib/Target/X86/X86FrameLowering.cpp` | funclet prologues (RDX homing, establisher frame), UnwindHelp initialisation to -2, `__chkstk` probe calls |
| `llvm/lib/Target/X86/X86MCInstLower.cpp` | the nop after calls in functions with Windows EH |
| `llvm/lib/Target/X86/X86ISelLowering.cpp` | catchret lowering (continuation address in RAX) |
| `libcxx/` (whole library, read for the ABI it expects) | `_LIBCPP_NO_VCRUNTIME`; std::type_info layout; `src/support/runtime/exception_msvc.ipp` and `exception_pointer_msvc.ipp` (the `__ExceptionPtr*` declarations, `__uncaught_exceptions`, `set_unexpected`, `_get_unexpected`); `src/new.cpp` and `src/new_handler.cpp` (operator new left to the platform under the vcruntime ABI); `src/CMakeLists.txt` (`LIBCXX_ENABLE_NEW_DELETE_DEFINITIONS`) |

## Microsoft Learn (public documentation)

Read 2026-11-16:

- x64 exception handling: <https://learn.microsoft.com/cpp/build/exception-handling-x64>
  (RUNTIME_FUNCTION, UNWIND_INFO, UNW_FLAG_EHANDLER and UNW_FLAG_UHANDLER,
  language handlers, DISPATCHER_CONTEXT, leaf functions)
- x64 calling convention: <https://learn.microsoft.com/cpp/build/x64-calling-convention>
- x64 prolog and epilog: <https://learn.microsoft.com/cpp/build/prolog-and-epilog> (`__chkstk`)
- RaiseException: <https://learn.microsoft.com/windows/win32/api/errhandlingapi/nf-errhandlingapi-raiseexception>
- RtlUnwindEx: <https://learn.microsoft.com/windows/win32/api/winnt/nf-winnt-rtlunwindex>
- RtlPcToFileHeader: <https://learn.microsoft.com/windows/win32/api/winnt/nf-winnt-rtlpctofileheader>
- SetUnhandledExceptionFilter: <https://learn.microsoft.com/windows/win32/api/errhandlingapi/nf-errhandlingapi-setunhandledexceptionfilter>
- Thread local storage, TlsAlloc, TlsGetValue, TlsSetValue: <https://learn.microsoft.com/windows/win32/procthread/thread-local-storage>
- Slim reader/writer locks and condition variables: <https://learn.microsoft.com/windows/win32/sync/slim-reader-writer--srw--locks>,
  <https://learn.microsoft.com/windows/win32/sync/condition-variables>
- __fastfail: <https://learn.microsoft.com/cpp/intrinsics/fastfail>
- terminate, set_terminate, _get_terminate (UCRT): <https://learn.microsoft.com/cpp/c-runtime-library/reference/set-terminate-crt>
- _initterm, _initterm_e: <https://learn.microsoft.com/cpp/c-runtime-library/initterm-initterm-e>
- CRT initialization: <https://learn.microsoft.com/cpp/c-runtime-library/crt-initialization>
- _crt_atexit, _register_onexit_function, _initialize_onexit_table, _execute_onexit_table:
  <https://learn.microsoft.com/cpp/c-runtime-library/reference/crt-atexit-crt-at-quick-exit>,
  <https://learn.microsoft.com/cpp/c-runtime-library/reference/execute-onexit-table-initialize-onexit-table-register-onexit-function>
- _aligned_malloc, _aligned_free: <https://learn.microsoft.com/cpp/c-runtime-library/reference/aligned-malloc>
- PE format (TLS section, TLS callbacks, TLS directory): <https://learn.microsoft.com/windows/win32/debug/pe-format>

## system_interim.h and the no-MinGW port (2026-11-17)

`system_interim.h` is the one include both this runtime and the startup
shim use for the C library and the Windows API, so they build with
`-nostdinc` against STXlib's own headers only. Its first form (commit
03ce670) declared every Win32 and UCRT name itself; it now includes
STXlib's C library headers (`src/hosted/windows/crt/include`: corecrt_startup.h,
stdlib.h, malloc.h, process.h, eh.h) and Windows API headers
(`src/hosted/windows/api/include`: windows.h), and declares only the three
names those lack (WinMain, wWinMain, `__fastfail`). Every declaration this
port wrote, in either form, was written from Microsoft Learn, read
2026-11-17; no SDK, UCRT, vcruntime, Wine, ReactOS or mingw-w64 header was
opened:

- Windows Data Types: <https://learn.microsoft.com/windows/win32/winprog/windows-data-types>
- EXCEPTION_RECORD, EXCEPTION_POINTERS, CONTEXT (x64):
  <https://learn.microsoft.com/windows/win32/api/winnt/ns-winnt-exception_record>,
  <https://learn.microsoft.com/windows/win32/api/winnt/ns-winnt-exception_pointers>,
  <https://learn.microsoft.com/windows/win32/api/winnt/ns-winnt-context>
- x64 exception handling (RUNTIME_FUNCTION, DISPATCHER_CONTEXT, the
  language handler and its flags):
  <https://learn.microsoft.com/cpp/build/exception-handling-x64>
- NTSTATUS values (STATUS_LONGJUMP, STATUS_UNWIND_CONSOLIDATE):
  <https://learn.microsoft.com/openspecs/windows_protocols/ms-erref/596a1078-e883-4972-9bbc-49e60bebca55>
- RaiseException, SetUnhandledExceptionFilter, RtlUnwindEx,
  RtlPcToFileHeader, RtlLookupFunctionEntry, RtlVirtualUnwind,
  RtlCaptureContext, RtlRestoreContext (their Learn reference pages under
  `windows/win32/api/errhandlingapi/` and `windows/win32/api/winnt/`)
- TlsAlloc, TlsFree, TlsGetValue, TlsSetValue; GetProcessHeap, HeapAlloc,
  HeapFree; AcquireSRWLockExclusive, ReleaseSRWLockExclusive,
  SleepConditionVariableSRW, WakeAllConditionVariable;
  QueryPerformanceCounter, LARGE_INTEGER; GetSystemTimePreciseAsFileTime,
  FILETIME; GetCurrentProcessId, GetCurrentThreadId; STARTUPINFOW,
  GetStartupInfoW; WinMain; DllMain (their Learn reference pages)
- __fastfail: <https://learn.microsoft.com/cpp/intrinsics/fastfail>
- PE format (TLS directory, load configuration layout):
  <https://learn.microsoft.com/windows/win32/debug/pe-format>
- The UCRT's startup functions (_initterm, the onexit table, _crt_atexit,
  _set_app_type, _configure_*argv, _initialize_*_environment,
  _get_initial_*_environment, __p___argc and the rest), _aligned_malloc,
  _aligned_free, _callnewh, _exit, terminate: their pages under
  <https://learn.microsoft.com/cpp/c-runtime-library/>, including
  "Internal CRT globals and functions"
- longjmp (unwinding semantics): <https://learn.microsoft.com/cpp/c-runtime-library/reference/longjmp>
- try-except and try-finally statements:
  <https://learn.microsoft.com/cpp/cpp/try-except-statement>,
  <https://learn.microsoft.com/cpp/cpp/try-finally-statement>

LLVM 22.1.8, read 2026-11-17: `clang/lib/CodeGen/CGBuiltin.cpp`
(EmitMSVCRTSetJmp: `_setjmp(buffer, frameaddress)` on x86-64),
`clang/lib/CodeGen/CGException.cpp` (the `__C_specific_handler`
personality), `llvm/lib/CodeGen/AsmPrinter/WinException.cpp`
(emitCSpecificHandlerTable, emitSEHActionsForRange: the scope table),
`clang/lib/Headers/intrin.h` (how clang declares `__fastfail` and
`_setjmp`).

Binary observation, 2026-11-17: `llvm-readobj --coff-exports` names of
vcruntime140.dll, ucrtbase.dll, kernel32.dll and ntdll.dll, to see which
of `__C_specific_handler`, `_setjmp`, `longjmp` and the Rtl unwind
functions each exports (the Rtl functions are kernel32 exports;
`_setjmp` is exported by none of the C runtime DLLs).

General knowledge, marked in the sources and confirmed by tests: the
numeric values of the unwind flags, `_crt_app_type` and `_crt_argv_mode`,
the `FAST_FAIL_*` codes; STATUS_LONGJUMP's restore from the jump buffer
(jump.cpp) and the buffer layout it implies.

## Windows SDK public headers (10.0.28000)

Read 2026-11-16 for declarations only: `winnt.h` (EXCEPTION_RECORD,
CONTEXT, DISPATCHER_CONTEXT, RUNTIME_FUNCTION, EXCEPTION_UNWINDING and the
other ExceptionFlags bits, STATUS_UNWIND_CONSOLIDATE, NT_TIB,
IMAGE_TLS_DIRECTORY64), `errhandlingapi.h`, the UCRT's `corecrt_startup.h`
and `corecrt_terminate.h` (declarations of `_initterm`, the onexit table,
`terminate`, `set_terminate`). The tools' `ehdata*.h`, `vcruntime*.h` and the
vcruntime sources were not opened.

## Standards and papers

- ISO C++ ([except], [except.handle], [except.terminate], [new.delete],
  [replacement.functions], [expr.dynamic.cast], [expr.typeid]), working draft.
- WG21 N2325, "Dynamic Initialization and Destruction with Concurrency"
  (the epoch algorithm, as clang's comment names it).

## Binary observation (no source read)

2026-11-16: `llvm-nm` over the libc++ archives built for this target (which
symbols libc++ leaves undefined, and their decorated names); `llvm-readobj
--coff-imports` over the conformance programs; the export list of
`vcruntime140.dll` (names only, `llvm-readobj --coff-exports`), to know which
functions a replacement has to supply.

## General knowledge, to be confirmed by the conformance suite

- STATUS_UNWIND_CONSOLIDATE's dispatch: RtlUnwindEx with that code calls
  ExceptionInformation[0] on the target frame's stack with the exception
  record and continues at the address it returns. Confirmed when the catch
  cases match the oracle.
- The x64 magic numbers 0x19930520 (exception parameters) and 0x19930522
  (FuncInfo) appear in LLVM's emitter; the exception code 0xE06D7363 likewise
  (`MicrosoftCXXABI.cpp`, `WinException.cpp`).
- The Old New Thing, "Decoding the parameters of a thrown C++ exception
  (0xE06D7363)", 2010-07-30:
  <https://devblogs.microsoft.com/oldnewthing/20100730-00/?p=13273>, read
  2026-11-16 (the four exception parameters on x64).

## arm64 (windows-arm64 study, owner 2026-12-05)

Read 2026-12-05 for the aarch64-pc-windows-msvc port (thunks_arm64.S,
setjmp_arm64.S, the `_M_ARM64` blocks of frame_handler.cpp,
structured_handler.cpp and jump.cpp, and the startup's chkstk.cpp and
load_config.cpp). Clean room as for x64: no Microsoft CRT, vcruntime or
MinGW source was read.

Microsoft Learn:
- ARM64 exception handling (.pdata and .xdata, unwind codes, the exception
  handler flag, epilogue scopes, leaf functions without .pdata, the
  establisher frame): <https://learn.microsoft.com/cpp/build/arm64-exception-handling>
- Overview of ARM64 ABI conventions (argument and result registers, x16 and
  x17 as scratch, x19-x28, x29, x30 and d8-d15 nonvolatile, FPCR, the stack
  and `__chkstk` with the size / 16 in x15):
  <https://learn.microsoft.com/cpp/build/arm64-windows-abi-conventions>
- `_control87`, `_controlfp`, `__control87_2` (the ARM rows of the mask table).

Windows API metadata (windows-rs, the pin in
tools/windows_api_headers/PIN.json, projected for Arm64):
DISPATCHER_CONTEXT_ARM64 (ControlPc, TargetPc, ControlPcIsUnwound,
NonVolatileRegisters), DISPATCHER_CONTEXT_NONVOLREG_ARM64 (GpNvRegs[11] =
x19..x29, FpNvRegs[8] = d8..d15), ARM64_NT_CONTEXT,
IMAGE_ARM64_RUNTIME_FUNCTION_ENTRY.

LLVM 22.1.8 (tag llvmorg-22.1.8), read 2026-12-05:
- `llvm/lib/CodeGen/AsmPrinter/WinException.cpp`: the same FuncInfo, unwind
  map, try map, handler type and scope tables on AArch64; IP-to-state and
  scope labels with no +1 (computeIP2StateTable, emitSEHActionsForRange);
  ParentFrameOffset from getWinEHParentFrameOffset.
- `llvm/lib/Target/AArch64/AArch64FrameLowering.cpp`:
  getWinEHParentFrameOffset returns 0; getFrameIndexReferencePreferSP
  ("the offset to the Unwind object is from the SP before the update"), so
  UnwindHelp and catch object offsets are negative offsets from the
  establisher frame, the sp at entry.
- `llvm/lib/Target/AArch64/AArch64PrologueEpilogue.cpp`: "SEH funclets are
  passed the frame pointer in X1. If the parent function uses the base
  register, then the base register is used directly"; C++ funclets keep the
  parent's x29.
- `llvm/lib/Target/AArch64/AArch64CallingConvention.td`:
  CC_AArch64_Win64_CFGuard_Check (the target in X15) and
  CSR_Win_AArch64_CFGuard_Check (x0-x8 and q0-q7 preserved besides the
  usual callee-saved set).
- `llvm/lib/Transforms/CFGuard/CFGuard.cpp`: AArch64 uses the check
  mechanism, never the dispatch.
- `clang/lib/CodeGen/CGBuiltin.cpp`, EmitMSVCRTSetJmp: `_setjmpex(buffer,
  llvm.sponentry)` on AArch64.
- `llvm/lib/Target/AArch64/AsmParser/AArch64AsmParser.cpp`: the `.seh_*`
  directive names and operands the thunks use.
- Tests `llvm/test/CodeGen/AArch64/wineh-try-catch.ll`,
  `win-catchpad-nested-cxx.ll` and `seh-finally.ll`: UnwindHelp at -16;
  catch funclets reaching the parent through x29 and x19; the catch
  continuation returned in x0 (adrp/add x0 before the funclet's ret);
  __finally funclets reading [x1 + escape offset].

General knowledge, to be confirmed on windows-arm64 by the conformance
suite (the open points of the port; each is also written in the commit
that made it):
1. The nonvolatile block. DISPATCHER_CONTEXT.NonVolatileRegisters holds the
   dispatched frame's x19..x29 in both the search and the unwind pass; the
   catch funclet gets the search pass's copy (CatchContext), a cleanup the
   unwind pass's.
2. ControlPcIsUnwound. The state is looked up at ControlPc - 4 when it is
   set, and longjmp's TargetPc likewise; an __except's JumpTarget is
   compared with TargetPc unadjusted.
3. The SEH frame argument. Filters and __finally funclets get the frame's
   x29 in x1. A parent that realigns its stack uses x19 as its base
   pointer; its __finally funclets read x19 directly (the thunk loads it),
   but a filter of such a parent gets x29 too, as LLVM leaves open.
4. STATUS_LONGJUMP. The system's restore reads the arm64 jump buffer in
   the order Frame, Reserved, X19-X28, Fp, Lr, Sp, Fpcr, Fpsr, D8-D15, and
   resumes at Lr with the ReturnValue in x0.
5. The catch thunk's frame. The funclet's establisher frame is the sp at
   the thunk's call, so the record lies at +0/+8/+16 from it; the thunk's
   own establisher frame is 128 bytes above.
6. ucrtbase.dll on arm64 exports every name crt/ucrtbase.def lists (the CI
   job on windows-11-arm checks it, tools/windows_libcxx/check_crt_headers.py
   --exports).
