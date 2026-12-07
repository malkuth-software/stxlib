/* stxwin_supplement.h: the Windows API macros and inline helpers that are not
 * metadata (calling-convention names, HRESULT tests, word packing, GUID
 * comparison, interlocked names, resource ordinals).
 *
 * Hand-written from Microsoft Learn documentation (references in
 * tools/windows_api_headers/REFERENCES.md); no SDK, VC, mingw-w64, Wine or
 * ReactOS header was read. Every generated header includes this file first.
 * The macro part is usable from resource scripts (RC_INVOKED); the part that
 * needs types follows the types header. Target: x86_64 msvc. */
#ifndef STXWIN_SUPPLEMENT_H
#define STXWIN_SUPPLEMENT_H

#if !defined(_WIN64) && !defined(RC_INVOKED)
#error "STXlib's Windows API headers cover x86_64 msvc only (arm64 later)"
#endif

/* The compiler intrinsics (Learn: "Compiler intrinsics", "ARM64 intrinsics",
 * "x64 (amd64) intrinsics list": header <intrin.h>). Code written against
 * windows.h calls them with no include of its own: __yield, __dmb, __isb,
 * the _Interlocked*_acq/_rel/_nf forms on arm64; _mm_pause, __cpuid and
 * _BitScanForward on x64. clang's resource <intrin.h> declares them for the
 * msvc target (arm64intr.h, arm_acle.h, x86intrin.h), so every header here
 * makes them visible through this file, on both targets alike. */
#if !defined(RC_INVOKED)
#include <intrin.h>
#endif

/* Linkage. */
#ifdef __cplusplus
#define STXWIN_EXTERN_C extern "C"
#else
#define STXWIN_EXTERN_C extern
#endif
#ifndef EXTERN_C
#define EXTERN_C STXWIN_EXTERN_C
#endif
/* A GUID definition: C linkage in C++, where a const object would otherwise
 * have internal linkage; plain in C, where extern with an initializer warns. */
#ifdef __cplusplus
#define STXWIN_GUID_DEFINITION extern "C"
#else
#define STXWIN_GUID_DEFINITION
#endif

/* DEFINE_GUID (Learn: DEFINE_GUID macro): declares a GUID, or defines it
 * (selectany) after initguid.h. */
#define STXWIN_DEFINE_GUID_DECLARATION(name, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8)     STXWIN_EXTERN_C const GUID name
#define STXWIN_DEFINE_GUID_DEFINITION(name, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8)     STXWIN_GUID_DEFINITION const GUID __declspec(selectany) name = {l, w1, w2, {b1, b2, b3, b4, b5, b6, b7, b8}}
#ifdef INITGUID
#define DEFINE_GUID STXWIN_DEFINE_GUID_DEFINITION
#else
#define DEFINE_GUID STXWIN_DEFINE_GUID_DECLARATION
#endif

/* Calling conventions (Learn: "Windows Data Types", "Argument Passing and
 * Naming Conventions"). On x64 every one is the single x64 convention; the
 * names stay for source compatibility and for x86 later. */
#define WINAPI __stdcall
#define WINAPIV __cdecl
#define APIENTRY WINAPI
#define CALLBACK __stdcall
#define NTAPI __stdcall
#define STDMETHODCALLTYPE __stdcall
#define STDMETHODVCALLTYPE __cdecl
#define STDAPICALLTYPE __stdcall
#define STDAPIVCALLTYPE __cdecl
#define STDAPI EXTERN_C HRESULT STDAPICALLTYPE
#define STDAPI_(type) EXTERN_C type STDAPICALLTYPE
#define STDMETHODIMP HRESULT STDMETHODCALLTYPE
#define STDMETHODIMP_(type) type STDMETHODCALLTYPE
#define IFACEMETHODIMP STDMETHODIMP
#define IFACEMETHODIMP_(type) STDMETHODIMP_(type)
#define DECLSPEC_IMPORT __declspec(dllimport)
#define DECLSPEC_NORETURN __declspec(noreturn)
#define DECLSPEC_NOVTABLE __declspec(novtable)
#define DECLSPEC_UUID(x) __declspec(uuid(x))
#define DECLSPEC_SELECTANY __declspec(selectany)
#define DECLSPEC_NOTHROW __declspec(nothrow)
/* A COM method that throws no C++ exception (Learn: "nothrow (C++)"); COM interface
 * implementations put it before STDMETHODIMP. */
#define COM_DECLSPEC_NOTHROW DECLSPEC_NOTHROW

/* API partitions (Learn: "API partitions", winapifamily.h): a desktop
 * program sees every partition, so the test is the partition mask itself.
 * Usable in #if. */
#define WINAPI_FAMILY_PARTITION(partitions) (partitions)
#define WINAPI_FAMILY_ONE_PARTITION(family, partition) ((family) == (partition))

/* HRESULT tests and construction (Learn: "Using Macros for Error Handling",
 * SUCCEEDED, FAILED, HRESULT_FROM_WIN32, MAKE_HRESULT). */
#define SUCCEEDED(hr) (((HRESULT)(hr)) >= 0)
#define FAILED(hr) (((HRESULT)(hr)) < 0)
#define IS_ERROR(status) (((unsigned long)(status)) >> 31 == 1)
#define HRESULT_CODE(hr) ((hr) & 0xFFFF)
#define HRESULT_FACILITY(hr) (((hr) >> 16) & 0x1fff)
#define HRESULT_SEVERITY(hr) (((hr) >> 31) & 0x1)
#define MAKE_HRESULT(severity, facility, code) \
    ((HRESULT)(((unsigned long)(severity) << 31) | ((unsigned long)(facility) << 16) | ((unsigned long)(code))))
#define STXWIN_FACILITY_WIN32 7
#define HRESULT_FROM_WIN32(x)                                                                       \
    ((HRESULT)(x) <= 0 ? ((HRESULT)(x))                                                             \
                       : ((HRESULT)(((x) & 0x0000FFFF) | (STXWIN_FACILITY_WIN32 << 16) | 0x80000000)))

/* Word and byte packing (Learn: LOWORD, HIWORD, LOBYTE, HIBYTE, MAKEWORD,
 * MAKELONG, MAKEWPARAM, MAKELPARAM, MAKELRESULT). */
#define LOWORD(l) ((WORD)(((DWORD_PTR)(l)) & 0xffff))
#define HIWORD(l) ((WORD)((((DWORD_PTR)(l)) >> 16) & 0xffff))
#define LOBYTE(w) ((BYTE)(((DWORD_PTR)(w)) & 0xff))
#define HIBYTE(w) ((BYTE)((((DWORD_PTR)(w)) >> 8) & 0xff))
#define MAKEWORD(a, b) ((WORD)(((BYTE)(((DWORD_PTR)(a)) & 0xff)) | ((WORD)((BYTE)(((DWORD_PTR)(b)) & 0xff))) << 8))
#define MAKELONG(a, b) ((LONG)(((WORD)(((DWORD_PTR)(a)) & 0xffff)) | ((DWORD)((WORD)(((DWORD_PTR)(b)) & 0xffff))) << 16))
#define MAKEWPARAM(l, h) ((WPARAM)(DWORD)MAKELONG(l, h))
#define MAKELPARAM(l, h) ((LPARAM)(DWORD)MAKELONG(l, h))
#define MAKELRESULT(l, h) ((LRESULT)(DWORD)MAKELONG(l, h))

/* Language and locale identifiers (Learn: MAKELANGID, PRIMARYLANGID, SUBLANGID,
 * MAKELCID, LANGIDFROMLCID, SORTIDFROMLCID): a LANGID is the primary language in its
 * low 10 bits and the sublanguage above them; an LCID is the LANGID in its low word
 * and the sort id in bits 16 to 19. The LANG_ and SUBLANG_ values are winnt.h's. */
#define MAKELANGID(p, s) ((WORD)((((WORD)(s)) << 10) | (WORD)(p)))
#define PRIMARYLANGID(lgid) ((WORD)((WORD)(lgid) & 0x3ff))
#define SUBLANGID(lgid) ((WORD)((WORD)(lgid) >> 10))
#define MAKELCID(lgid, srtid) ((DWORD)((((DWORD)((WORD)(srtid))) << 16) | ((DWORD)((WORD)(lgid)))))
#define LANGIDFROMLCID(lcid) ((WORD)(lcid))
#define SORTIDFROMLCID(lcid) ((WORD)((((DWORD)(lcid)) >> 16) & 0xf))

/* Message parameter unpacking (Learn: GET_X_LPARAM, GET_Y_LPARAM in
 * windowsx.h; GET_WHEEL_DELTA_WPARAM, GET_KEYSTATE_WPARAM,
 * GET_XBUTTON_WPARAM, GET_APPCOMMAND_LPARAM in winuser.h). */
#define GET_X_LPARAM(lp) ((int)(short)LOWORD(lp))
#define GET_Y_LPARAM(lp) ((int)(short)HIWORD(lp))
#define GET_WHEEL_DELTA_WPARAM(wParam) ((short)HIWORD(wParam))
#define GET_KEYSTATE_WPARAM(wParam) (LOWORD(wParam))
#define GET_XBUTTON_WPARAM(wParam) (HIWORD(wParam))
#define GET_KEYSTATE_LPARAM(lParam) (LOWORD(lParam))
#define GET_APPCOMMAND_LPARAM(lParam) ((short)(HIWORD(lParam) & ~0xF000))
/* Learn: GET_POINTERID_WPARAM (winuser.h), the pointer id in a WM_POINTER*
 * message's wParam. */
#define GET_POINTERID_WPARAM(wParam) (LOWORD(wParam))

/* Colours (Learn: RGB, GetRValue, GetGValue, GetBValue). */
#define RGB(r, g, b) ((COLORREF)(((BYTE)(r) | ((WORD)((BYTE)(g)) << 8)) | (((DWORD)(BYTE)(b)) << 16)))
#define GetRValue(rgb) (LOBYTE(rgb))
#define GetGValue(rgb) (LOBYTE(((WORD)(rgb)) >> 8))
#define GetBValue(rgb) (LOBYTE((rgb) >> 16))

/* Resource ordinals (Learn: MAKEINTRESOURCEW, IS_INTRESOURCE, MAKEINTATOM). */
#define IS_INTRESOURCE(r) ((((ULONG_PTR)(r)) >> 16) == 0)
#define MAKEINTRESOURCEA(i) ((LPSTR)((ULONG_PTR)((WORD)(i))))
#define MAKEINTRESOURCEW(i) ((LPWSTR)((ULONG_PTR)((WORD)(i))))
#define MAKEINTATOM(i) ((LPWSTR)((ULONG_PTR)((WORD)(i))))
#ifdef UNICODE
#define MAKEINTRESOURCE MAKEINTRESOURCEW
#define TEXT(quote) L##quote
#else
#define MAKEINTRESOURCE MAKEINTRESOURCEA
#define TEXT(quote) quote
#endif
#define __TEXT(quote) TEXT(quote)

/* Typed item ID lists (Learn: ITEMIDLIST structure and SHParseDisplayName,
 * shtypes.h): without STRICT_TYPED_ITEMIDS, every PIDL alias is the plain
 * LPITEMIDLIST or LPCITEMIDLIST. */
#ifndef STRICT_TYPED_ITEMIDS
#define PIDLIST_ABSOLUTE LPITEMIDLIST
#define PCIDLIST_ABSOLUTE LPCITEMIDLIST
#define PCUIDLIST_ABSOLUTE LPCITEMIDLIST
#define PIDLIST_RELATIVE LPITEMIDLIST
#define PCIDLIST_RELATIVE LPCITEMIDLIST
#define PUIDLIST_RELATIVE LPITEMIDLIST
#define PCUIDLIST_RELATIVE LPCITEMIDLIST
#define PITEMID_CHILD LPITEMIDLIST
#define PCITEMID_CHILD LPCITEMIDLIST
#define PUITEMID_CHILD LPITEMIDLIST
#define PCUITEMID_CHILD LPCITEMIDLIST
#define PCUITEMID_CHILD_ARRAY LPCITEMIDLIST *
#define PCIDLIST_ABSOLUTE_ARRAY LPCITEMIDLIST *
#endif

/* Structured exception filter results (Learn: "try-except statement"). */
#define EXCEPTION_EXECUTE_HANDLER 1
#define EXCEPTION_CONTINUE_SEARCH 0
#define EXCEPTION_CONTINUE_EXECUTION (-1)

/* Static initializers (Learn: InitializeSRWLock, InitializeConditionVariable,
 * InitOnceInitialize: "SRWLOCK_INIT", "CONDITION_VARIABLE_INIT",
 * "INIT_ONCE_STATIC_INIT"). */
#define SRWLOCK_INIT {0}
#define CONDITION_VARIABLE_INIT {0}
#define INIT_ONCE_STATIC_INIT {0}

/* GDI's failure handle (Learn: SelectObject, "HGDI_ERROR"). */
#define HGDI_ERROR ((HANDLE)(LONG_PTR)(LONG)0xFFFFFFFF)

/* Interlocked operations and fences (Learn: InterlockedIncrement and the
 * family; "Compiler intrinsics": the _Interlocked* intrinsics, which clang
 * provides as builtins for the msvc target). */
#define InterlockedIncrement _InterlockedIncrement
#define InterlockedDecrement _InterlockedDecrement
#define InterlockedExchange _InterlockedExchange
#define InterlockedExchangeAdd _InterlockedExchangeAdd
#define InterlockedCompareExchange _InterlockedCompareExchange
#define InterlockedIncrement64 _InterlockedIncrement64
#define InterlockedDecrement64 _InterlockedDecrement64
#define InterlockedExchange64 _InterlockedExchange64
#define InterlockedExchangeAdd64 _InterlockedExchangeAdd64
#define InterlockedCompareExchange64 _InterlockedCompareExchange64
#define InterlockedExchangePointer _InterlockedExchangePointer
#define InterlockedCompareExchangePointer _InterlockedCompareExchangePointer
/* The spin hint and the full barrier: x86's pause and store fence, arm64's
 * yield and full-system data memory barrier (dmb sy). */
#if defined(__aarch64__) || defined(_M_ARM64)
#define YieldProcessor __builtin_arm_yield
#define MemoryBarrier() __builtin_arm_dmb(0xF)
#else
#define YieldProcessor __builtin_ia32_pause
#define MemoryBarrier __faststorefence
#endif

/* Memory helpers (Learn: ZeroMemory, CopyMemory, MoveMemory, FillMemory,
 * SecureZeroMemory). The builtins need no C library header. */
#define ZeroMemory(destination, length) __builtin_memset((destination), 0, (length))
#define FillMemory(destination, length, fill) __builtin_memset((destination), (fill), (length))
#define CopyMemory(destination, source, length) __builtin_memcpy((destination), (source), (length))
#define MoveMemory(destination, source, length) __builtin_memmove((destination), (source), (length))

#ifndef RC_INVOKED
#include "stxwin_types.h"

/* GUID references and comparison (Learn: REFIID, REFCLSID, REFGUID,
 * IsEqualGUID, IsEqualIID, IsEqualCLSID; in C++ the references are C++
 * references and GUIDs compare with == and !=). */
#ifdef __cplusplus
typedef const GUID &REFGUID;
typedef const IID &REFIID;
typedef const CLSID &REFCLSID;
typedef const GUID &REFFMTID;
typedef const PROPERTYKEY &REFPROPERTYKEY;
inline int IsEqualGUID(REFGUID first, REFGUID second)
{
    return __builtin_memcmp(&first, &second, sizeof(GUID)) == 0;
}
inline bool operator==(REFGUID first, REFGUID second)
{
    return IsEqualGUID(first, second) != 0;
}
inline bool operator!=(REFGUID first, REFGUID second)
{
    return IsEqualGUID(first, second) == 0;
}
#define IsEqualIID(first, second) IsEqualGUID(first, second)
#define IsEqualCLSID(first, second) IsEqualGUID(first, second)
#define InlineIsEqualGUID(first, second) IsEqualGUID(first, second)

/* IID_PPV_ARGS (Learn): the interface's IID from its __declspec(uuid) and
 * the pointer as void **. The pointer must name a COM interface. */
template <typename Interface>
void **STXWIN_IID_PPV_ARGS_Helper(Interface **pointer)
{
    return reinterpret_cast<void **>(pointer);
}
#define IID_PPV_ARGS(pointer) __uuidof(**(pointer)), STXWIN_IID_PPV_ARGS_Helper(pointer)
#else
typedef const GUID *REFGUID;
typedef const IID *REFIID;
typedef const CLSID *REFCLSID;
typedef const GUID *REFFMTID;
typedef const PROPERTYKEY *REFPROPERTYKEY;
#define IsEqualGUID(first, second) (__builtin_memcmp((first), (second), sizeof(GUID)) == 0)
#define IsEqualIID(first, second) IsEqualGUID(first, second)
#define IsEqualCLSID(first, second) IsEqualGUID(first, second)
#endif

/* SecureZeroMemory (Learn): a fill the compiler may not remove. */
static __inline void *STXWIN_SecureZeroMemory(void *destination, unsigned long long length)
{
    volatile unsigned char *bytes = (volatile unsigned char *)destination;
    while (length != 0) {
        *bytes = 0;
        bytes = bytes + 1;
        length = length - 1;
    }
    return destination;
}
#define SecureZeroMemory(destination, length) STXWIN_SecureZeroMemory((destination), (length))
#endif /* RC_INVOKED */

#endif /* STXWIN_SUPPLEMENT_H */
