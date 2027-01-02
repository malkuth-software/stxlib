#!/usr/bin/env python3
"""Emits STXlib's own macOS API declarations and install-name table, the Go method.

Usage (on a Mac we own, the M4, with the SDK installed; never elsewhere):
  python3 -I tools/macos_api/generate.py [--root <stxlib checkout>] [--work <dir>] [--sdk <path>]
  python3 -I tools/macos_api/generate.py --check     # regenerates and compares with the tree

Inputs: `PIN.json` (minimum macOS, architectures, the compiler, the frameworks
the probes link), `roots.txt` (scan.py: the headers our sources include and
the identifiers they use), and the SDK on this Mac, which only the probes
read (probes.py). Outputs, under `src/hosted/macos/api/`:

- `include/stxmac/sdk/<header>`: one fragment per SDK header that declares
  something our sources use (fragments.py): that header's declarations, in
  its order, and the fragments of the headers it includes, at the lines it
  includes them. `include/` for usr/include, `frameworks/<Name>/` for a
  framework's Headers;
- `include/<header>`: one header per SDK header name our sources include
  (`unistd.h`, `AppKit/AppKit.h`, ...), each including the fragment of the
  SDK file it names, so a unit sees exactly the names the SDK's header
  declares and the sources compile unchanged;
- `include/stxmac/system.h`, `include/stxmac/frameworks.h`: umbrellas that
  include every public header's fragment (the C library, POSIX, Mach, dyld,
  libdispatch, Blocks and the Objective-C runtime; the frameworks), for the
  checks and for code of ours that wants them all;
- `install_names.json`: each symbol's library install name per architecture,
  and each library's versions (link by name: tools/macos_api/link_by_name.py);
- `frameworks/<Name>.framework/INSTALL_NAME`: the framework's install name, a
  directory CMake's find_library accepts;
- `check/layout_check.{c,m,cpp,mm}`: static assertions of every observed size,
  alignment and offset, per architecture, as C, Objective-C, C++ and
  Objective-C++; generate compiles each, and facts_check.mm, syntax-only
  against the tree for every architecture, and every public header by
  itself in each language that reads it alone, and fails on any error
  (compile_tree);
- `check/facts_check.mm`: a program that prints every fact; built on a Mac
  against the SDK and on Linux against these headers, its two outputs match;
- `facts.json`: the observations themselves (values, spellings, install
  names, method encodings);
- `GENERATION.json`: the generation record (SDK version, generator commit,
  command, triples, minimum macOS, the feature macros per variant, input and
  output hashes);
- `README.md`: the configuration the tree holds for (the feature macros at
  our pinned values) and that any other is outside it;
- `generated_report.txt`: what was asked for and not emitted.

`include/stxmac/supplement.h` is hand-written: compiler glue (nil, YES and NO
through clang's keywords, the nullability pragmas, the Blocks ABI's
Block_copy), no Apple fact. Everything else is generated: the text is ours
(our declarations, order and comments); the content is facts the probes
observed. Deterministic: sorted, LF, no timestamps.
"""

import argparse
import hashlib
import json
import os
import pathlib
import platform
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager
from typing import Iterable, Optional

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import ast_stream  # noqa: E402
import emit  # noqa: E402
import fragments  # noqa: E402
import marker  # noqa: E402
import model as model_module  # noqa: E402
import probes  # noqa: E402
import scan  # noqa: E402

# Headers clang's resource directory owns: never generated, so the compiler's own definitions of
# size_t, the fixed-width integers, va_list and the limits stay the only ones.
RESOURCE_HEADERS = {
    'stddef.h', 'stdint.h', 'stdarg.h', 'stdbool.h', 'float.h', 'stdalign.h', 'stdnoreturn.h', 'iso646.h',
    'stdatomic.h', 'tgmath.h', 'varargs.h', 'unwind.h', 'ptrauth.h', 'cpuid.h', 'mm_malloc.h', 'arm_neon.h',
    'arm_acle.h', 'arm_fp16.h', 'arm_bf16.h', 'arm_sve.h', 'arm_sme.h', 'immintrin.h', 'x86intrin.h',
    'emmintrin.h', 'xmmintrin.h', 'pmmintrin.h', 'tmmintrin.h', 'smmintrin.h', 'nmmintrin.h', 'wmmintrin.h',
    'avxintrin.h', 'avx2intrin.h', 'intrin.h', 'stdckdint.h', '__stddef_max_align_t.h',
    # The runtimes' own, built from LLVM's source with the target's libc++ (tools/macos_runtimes).
    'libunwind.h', '__libunwind_config.h', 'unwind_itanium.h', 'unwind_arm_ehabi.h',
    'mach-o/compact_unwind_encoding.h',
}
# What the compiler emits calls or references to without any header naming them (ARC, blocks,
# literals, message sends, stack protection, thread-local variables, @available): their
# install names are observed with the rest, for the consumer request.
RUNTIME_SYMBOLS = [
    '_objc_retain', '_objc_release', '_objc_autorelease', '_objc_autoreleaseReturnValue',
    '_objc_retainAutoreleasedReturnValue', '_objc_claimAutoreleasedReturnValue',
    '_objc_unsafeClaimAutoreleasedReturnValue', '_objc_retainAutoreleaseReturnValue', '_objc_retainAutorelease',
    '_objc_storeStrong', '_objc_storeWeak', '_objc_loadWeakRetained', '_objc_loadWeak', '_objc_initWeak',
    '_objc_destroyWeak', '_objc_copyWeak', '_objc_moveWeak', '_objc_autoreleasePoolPush',
    '_objc_autoreleasePoolPop', '_objc_msgSend', '_objc_msgSendSuper', '_objc_msgSendSuper2', '_objc_alloc',
    '_objc_alloc_init', '_objc_allocWithZone', '_objc_opt_new', '_objc_opt_self', '_objc_opt_class',
    '_objc_opt_isKindOfClass', '_objc_opt_respondsToSelector', '_objc_retainBlock', '_objc_getProperty',
    '_objc_setProperty', '_objc_setProperty_nonatomic', '_objc_setProperty_nonatomic_copy',
    '_objc_setProperty_atomic', '_objc_setProperty_atomic_copy', '_objc_copyStruct', '_objc_sync_enter',
    '_objc_sync_exit', '_objc_begin_catch', '_objc_end_catch', '_objc_exception_throw',
    '_objc_exception_rethrow', '___objc_personality_v0', '__objc_empty_cache', '_objc_enumerationMutation',
    '_objc_terminate', '__NSConcreteStackBlock', '__NSConcreteGlobalBlock', '__Block_object_assign',
    '__Block_object_dispose', '__Block_copy', '__Block_release', '___CFConstantStringClassReference',
    '___stack_chk_fail', '___stack_chk_guard', 'dyld_stub_binder', '__tlv_bootstrap', '__tlv_atexit',
    '___cxa_atexit', '___cxa_thread_atexit', '___cxa_finalize', '_bzero', '___bzero', '_memset_pattern16',
    '_memset_pattern8', '_memset_pattern4', '____chkstk_darwin', '___sincos_stret', '___sincosf_stret',
    '___exp10', '___exp10f', '_abort', '_exit', '_atexit', '_memcpy', '_memmove', '_memset', '_memcmp',
    '_strlen', '_free', '_malloc', '_realloc', '_calloc', '_posix_memalign', '_aligned_alloc',
    '__dyld_get_image_header', '__dyld_image_count', '__dyld_get_image_vmaddr_slide', '__dyld_find_unwind_sections',
    '___error', '_dladdr', '_dlsym', '_dlopen', '_dlclose', '_dlerror', '__availability_version_check',
    '_dispatch_once', '_dispatch_once_f',
    # Constant collections and numbers, and what an Objective-C type is caught by.
    '___kCFBooleanTrue', '___kCFBooleanFalse', '___NSArray0__struct', '___NSDictionary0__struct',
    '_OBJC_CLASS_$_NSConstantArray', '_OBJC_CLASS_$_NSConstantDictionary',
    '_OBJC_CLASS_$_NSConstantIntegerNumber', '_OBJC_CLASS_$_NSConstantFloatNumber',
    '_OBJC_CLASS_$_NSConstantDoubleNumber', '_objc_ehtype_vtable', '_OBJC_EHTYPE_id',
    # libSystem's, which no SDK header declares; STXlib declares them itself (atomic_wait_macos.cpp).
    '___ulock_wait', '___ulock_wake',
    # libSystem's too, declared by the program that reads it (environ(7)).
    '_environ',
]
RUNTIME_SYMBOLS_X86_64 = ['_objc_msgSend_stret', '_objc_msgSend_fpret', '_objc_msgSend_fp2ret',
                          '_objc_msgSendSuper2_stret']
# Our definitions of SDK inline functions that no library exports. The signature comes from the
# model; the body is ours, in terms of the record fields the probes observed. facts_check.mm
# compares each with the SDK's on sample inputs.
MEMBER_MACRO = re.compile(r'[a-z]{1,6}_[a-z][a-z0-9_]*')
HELPERS = {
    'NSMakeRect': {'body': '{result} r; r.origin.x = {0}; r.origin.y = {1}; r.size.width = {2}; r.size.height = {3}; return r;'},
    'CGRectMake': {'body': '{result} r; r.origin.x = {0}; r.origin.y = {1}; r.size.width = {2}; r.size.height = {3}; return r;'},
    'NSEdgeInsetsMake': {'body': '{result} e; e.top = {0}; e.left = {1}; e.bottom = {2}; e.right = {3}; return e;'},
    'NSRectToCGRect': {'body': 'return {0};'},
    'NSMakePoint': {'body': '{result} p; p.x = {0}; p.y = {1}; return p;'},
    'CGPointMake': {'body': '{result} p; p.x = {0}; p.y = {1}; return p;'},
    'NSMakeSize': {'body': '{result} s; s.width = {0}; s.height = {1}; return s;'},
    'CGSizeMake': {'body': '{result} s; s.width = {0}; s.height = {1}; return s;'},
    'NSMakeRange': {'body': '{result} r; r.location = {0}; r.length = {1}; return r;'},
    'CFRangeMake': {'body': '{result} r; r.location = {0}; r.length = {1}; return r;'},
    'NSMaxRange': {'body': 'return {0}.location + {0}.length;'},
    'NSLocationInRange': {'body': 'return {0} >= {1}.location && {0} - {1}.location < {1}.length;'},
    'NSEqualRanges': {'body': 'return {0}.location == {1}.location && {0}.length == {1}.length;'},
    'NSMinX': {'body': 'return {0}.origin.x;'},
    'NSMinY': {'body': 'return {0}.origin.y;'},
    'NSMaxX': {'body': 'return {0}.origin.x + {0}.size.width;'},
    'NSMaxY': {'body': 'return {0}.origin.y + {0}.size.height;'},
    'NSMidX': {'body': 'return {0}.origin.x + {0}.size.width / 2;'},
    'NSMidY': {'body': 'return {0}.origin.y + {0}.size.height / 2;'},
    'NSWidth': {'body': 'return {0}.size.width;'},
    'NSHeight': {'body': 'return {0}.size.height;'},
    'NSIsEmptyRect': {'body': 'return ({result})!({0}.size.width > 0 && {0}.size.height > 0);'},
    'CFBridgingRetain': {'body': 'return (__bridge_retained CFTypeRef){0};', 'languages': ('objc', 'objc-c'),
                         'condition': '__has_feature(objc_arc)'},
    'CFBridgingRelease': {'body': 'return (__bridge_transfer id){0};', 'languages': ('objc', 'objc-c'),
                          'condition': '__has_feature(objc_arc)'},
    'dispatch_get_main_queue': {'address': 'helper:dispatch_get_main_queue'},
}
# Function-like macros we write ourselves, each solved from the SDK macro's observed behaviour:
# `bits` and `predicate` over every 16-bit input of the argument type, `filler` by sentinels per
# argument, `lvalue0` by the address its expansion designates, `initializer` by the bytes of an
# object it initializes, `field` by which word of a numbered record it reads; `call` names a library function of the SDK, and the facts program compares
# what the two calls return; `bitset` by the bit each index sets, clears or reads; `classify` by the
# answers on CLASSIFY_SAMPLES, which the compiler's own builtin must give too; `label` (a symbol
# macro: `f(void) M(f)`) by the symbol a declaration it labels gets, which our definition spells as
# an asm label of the same name and suffix; `linkage` (a pair that opens and closes C linkage) by
# the unmangled symbol of a function declared between them in C++; `shift` (a tag packed into a
# word) by the word each single-bit argument becomes; `oslog` (a unified-logging macro) by the
# functions its expansion calls, the arguments definitions of ours of those two functions record
# when the program runs, and the section its format string lands in; `signpost` (a signpost macro:
# a log, an id and a name, then an optional format) the same way, by the gate and the emitting
# function its expansion calls, which argument of the emitting function is which and the signpost
# type it passes (both read from what our definitions record), the ids it passes on without a call
# (OS_SIGNPOST_ID_NULL and OS_SIGNPOST_ID_INVALID) and the sections its name and format land in; `cleanup` (a push/pop pair of
# a thread's cleanup handlers) by what a push and a pop do to the record pthread_self() names.
FORMS = {
    'WIFEXITED': {'family': 'predicate', 'argument': 'int'},
    'WEXITSTATUS': {'family': 'bits', 'argument': 'int'},
    'WIFSIGNALED': {'family': 'predicate', 'argument': 'int'},
    'WTERMSIG': {'family': 'bits', 'argument': 'int'},
    'WSTOPSIG': {'family': 'bits', 'argument': 'int'},
    'S_ISDIR': {'family': 'predicate', 'argument': 'mode_t'},
    'S_ISREG': {'family': 'predicate', 'argument': 'mode_t'},
    'S_ISLNK': {'family': 'predicate', 'argument': 'mode_t'},
    'S_ISCHR': {'family': 'predicate', 'argument': 'mode_t'},
    'S_ISBLK': {'family': 'predicate', 'argument': 'mode_t'},
    'S_ISFIFO': {'family': 'predicate', 'argument': 'mode_t'},
    'S_ISSOCK': {'family': 'predicate', 'argument': 'mode_t'},
    'EV_SET': {'family': 'filler', 'record': 'struct kevent',
               'arguments': ['uintptr_t', 'short', 'unsigned short', 'unsigned int', 'intptr_t', 'void *']},
    'mach_task_self': {'family': 'lvalue0'},
    'PTHREAD_MUTEX_INITIALIZER': {'family': 'initializer', 'type': 'pthread_mutex_t'},
    'PTHREAD_RECURSIVE_MUTEX_INITIALIZER': {'family': 'initializer', 'type': 'pthread_mutex_t'},
    'PTHREAD_COND_INITIALIZER': {'family': 'initializer', 'type': 'pthread_cond_t'},
    'PTHREAD_RWLOCK_INITIALIZER': {'family': 'initializer', 'type': 'pthread_rwlock_t'},
    'PTHREAD_ONCE_INIT': {'family': 'initializer', 'type': 'pthread_once_t'},
    'MB_CUR_MAX': {'family': 'call', 'function': '___mb_cur_max', 'parameters': (), 'result': 'size_t'},
    'MB_CUR_MAX_L': {'family': 'call', 'function': '___mb_cur_max_l', 'parameters': ('locale',), 'result': 'size_t'},
    '__darwin_arm_thread_state64_get_pc': {'family': 'field', 'record': 'struct __darwin_arm_thread_state64'},
    '__darwin_arm_thread_state64_get_sp': {'family': 'field', 'record': 'struct __darwin_arm_thread_state64'},
    '__darwin_arm_thread_state64_get_fp': {'family': 'field', 'record': 'struct __darwin_arm_thread_state64'},
    'assert': {'family': 'assert', 'function': '__assert_rtn'},
    'FD_ZERO': {'family': 'bitset', 'operation': 'zero', 'record': 'struct fd_set'},
    'FD_SET': {'family': 'bitset', 'operation': 'set', 'record': 'struct fd_set'},
    'FD_CLR': {'family': 'bitset', 'operation': 'clear', 'record': 'struct fd_set'},
    'FD_ISSET': {'family': 'bitset', 'operation': 'test', 'record': 'struct fd_set'},
    'isnan': {'family': 'classify', 'builtin': '__builtin_isnan'},
    'isinf': {'family': 'classify', 'builtin': '__builtin_isinf'},
    'isfinite': {'family': 'classify', 'builtin': '__builtin_isfinite'},
    'isnormal': {'family': 'classify', 'builtin': '__builtin_isnormal'},
    'signbit': {'family': 'classify', 'builtin': '__builtin_signbit'},
    # compiler-rt's interceptors name the libc symbol a declaration binds to (interception.h).
    '__DARWIN_ALIAS': {'family': 'label'},
    '__DARWIN_ALIAS_C': {'family': 'label'},
    '__DARWIN_ALIAS_I': {'family': 'label'},
    '__DARWIN_NOCANCEL': {'family': 'label'},
    '__DARWIN_INODE64': {'family': 'label'},
    '__DARWIN_EXTSN': {'family': 'label'},
    '__DARWIN_EXTSN_C': {'family': 'label'},
    '__BEGIN_DECLS': {'family': 'linkage', 'close': '__END_DECLS'},
    # compiler-rt's sanitizer_common (sanitizer_mac.cpp) and tsan (tsan_platform_mac.cpp).
    'VM_MAKE_TAG': {'family': 'shift', 'bits': 8},
    # The gate and the logging function are each macro's own, read from its listing (log_functions).
    'os_log': {'family': 'oslog', 'handle': '__dso_handle', 'log': 'OS_LOG_DEFAULT'},
    'os_log_error': {'family': 'oslog', 'handle': '__dso_handle', 'log': 'OS_LOG_DEFAULT'},
    # The gate, the emitting function and the signpost type are each macro's own, read as os_log's are.
    'os_signpost_interval_begin': {'family': 'signpost', 'handle': '__dso_handle', 'log': 'OS_LOG_DEFAULT'},
    'os_signpost_interval_end': {'family': 'signpost', 'handle': '__dso_handle', 'log': 'OS_LOG_DEFAULT'},
    'os_signpost_event_emit': {'family': 'signpost', 'handle': '__dso_handle', 'log': 'OS_LOG_DEFAULT'},
    'pthread_cleanup_push': {'family': 'cleanup', 'close': 'pthread_cleanup_pop', 'function': 'pthread_self',
                             'record': 'struct __darwin_pthread_handler_rec'},
    # Written with pthread_cleanup_push, whose block holds both.
    'pthread_cleanup_pop': {'family': 'cleanup-close'},
    # Beyond roots.txt (Q9): written wherever an emitted SDK header defines them. `minmax` by the
    # order its result keeps and how often it evaluates the argument it yields, at each site as that
    # site's own header read alone has it (sys/param.h's twice, Foundation's once), so which one is
    # in force follows the include order as the SDK's does; `null` by the null
    # pointer its value is and, in C++, whether its type is nullptr's.
    'MIN': {'family': 'minmax', 'operator': '<', 'beyond_roots': True},
    'MAX': {'family': 'minmax', 'operator': '>', 'beyond_roots': True},
    'nil': {'family': 'null', 'beyond_roots': True},
    'Nil': {'family': 'null', 'beyond_roots': True},
    # The C library's null pointer, which NULL is defined as (sys/_types/_null.h): __null in C++,
    # whose type is long, so the facts (read in Objective-C++) would class it an integer, and
    # ((void *)0) in C, as the SDK's sys/_types.h has.
    '__DARWIN_NULL': {'family': 'null', 'beyond_roots': True},
}
# The SDK macros reached from a root that are deliberately not written, each with its reason
# (unwritten_macros): every other one the SDK defines in a variant is written there, or the run
# fails.
UNWRITTEN = {
}
# The format and argument every oslog probe logs with, and the format the section probe logs.
LOG_SAMPLE = ('"stxmac %d"', '7')
LOG_SECTION_SAMPLE = 'stxmac section probe'
# The name, format and argument every signpost probe emits with, the id it passes, and the name the
# format's section probe uses.
SIGNPOST_SAMPLE = ('"stxmac name"', '"stxmac %d"', '7')
SIGNPOST_ID = 0x5157
SIGNPOST_SECTION_NAME = 'stxmac signpost'
# What the cleanup probe sees when every step does what the family says (cleanup_statement).
CLEANUP_ALL = 0x7f
# The function each label or linkage probe declares; its C symbol is '_' + this name.
PROBE_FUNCTION = 'stxmac_declared_%d'


def label_suffix(symbol: str, function: str) -> str | None:
    """What a label macro adds after the C symbol of function ('' for none), or None when the
    symbol is not the function's name with a suffix (the macro is not a label of the family)."""
    plain = '_' + function
    if not symbol.startswith(plain):
        return None
    return symbol[len(plain):]


def label_text(name: str, suffix: str) -> str:
    """Our definition of a label macro: an asm label of the argument's C symbol and the suffix."""
    tail = (' ' + emit.string_literal(suffix.encode('ascii'))) if suffix else ''
    return '#define %s(stxmac_symbol) __asm("_" #stxmac_symbol%s)' % (name, tail)


def linkage_text(name: str, close: str) -> str:
    """Our definition of a C linkage pair: extern "C" in C++, nothing in C."""
    return '\n'.join(['#ifdef __cplusplus', '#define %s extern "C" {' % name, '#define %s }' % close,
                      '#else', '#define %s' % name, '#define %s' % close, '#endif'])


def shift_statement(name: str, form: dict) -> str:
    """The shift probe: the word of zero, of each single bit of the argument, and of a mixed sample."""
    count = form['bits']
    return ('{ __UINT64_TYPE__ t[%d]; t[0] = (__UINT64_TYPE__)(unsigned int)(%s(0)); '
            'for (int i = 0; i < %d; ++i) { t[i + 1] = (__UINT64_TYPE__)(unsigned int)(%s(1 << i)); } '
            't[%d] = (__UINT64_TYPE__)(unsigned int)(%s(0x5a)); stxmac_b("form:%s", t, sizeof t); }'
            % (count + 2, name, count, name, count + 1, name, name))


def shift_text(name: str, form: dict, observed: bytes):
    """`((x) << s)` when every single bit came out s places up, zero stayed zero and the mixed sample
    is the sum of its bits; None otherwise."""
    count = form['bits']
    words = [int.from_bytes(observed[index:index + 8], 'little') for index in range(0, len(observed), 8)]
    if len(words) != count + 2 or words[0] != 0 or words[1] == 0 or words[1] & (words[1] - 1):
        return None
    shift = words[1].bit_length() - 1
    if any(words[index + 1] != ((1 << (index + shift)) & 0xffffffff) for index in range(count)) or \
            words[count + 1] != ((0x5a << shift) & 0xffffffff):
        return None
    return '#define %s(stxmac_x) ((stxmac_x) << %d)' % (name, shift)


def parameter_spellings(spelling: str) -> tuple:
    """(result, [parameter spellings]) of a function type `R (P1, P2)`; ('', []) for another shape."""
    text = spelling.strip()
    open_index = text.find('(')
    if open_index <= 0:
        return '', []
    close_index = emit.matching_paren(text, open_index)
    inner = text[open_index + 1:close_index].strip()
    parameters = [] if inner in ('', 'void') else [item.strip() for item in emit.split_top(inner)]
    return text[:open_index].strip(), parameters


def log_functions(called: list):
    """(gate, logging function) as C names, from the symbols an oslog expansion calls in order: the
    two of them, less the stack protector's check; None for another sequence."""
    symbols = [symbol for symbol in called if not symbol.startswith('___stack_chk')]
    if len(symbols) != 2 or not all(symbol.startswith('_') for symbol in symbols):
        return None
    return symbols[0][1:], symbols[1][1:]


def recorder_definition(name: str, spelling: str, slot: str) -> str:
    """A definition of ours of the function `name`, which copies each argument's first eight bytes
    into stxmac_<slot>_words, counts its calls and returns one (the logging probe's program)."""
    result, parameters = parameter_spellings(spelling)
    arguments = ', '.join(emit.declarator(item, 'stxmac_a%d' % index) for index, item in enumerate(parameters))
    copies = ''.join(' memcpy(&stxmac_%s_words[%d], &stxmac_a%d, sizeof stxmac_a%d < 8 ? sizeof stxmac_a%d : 8);'
                     % (slot, index, index, index, index) for index in range(len(parameters)))
    back = '' if result == 'void' else ' return (%s)1;' % result
    return ('static __UINT64_TYPE__ stxmac_%s_words[%d]; static __UINT64_TYPE__ stxmac_%s_calls;\n'
            'extern "C" %s %s(%s) { ++stxmac_%s_calls;%s%s }'
            % (slot, max(1, len(parameters)), slot, result, name, arguments or 'void', slot, copies, back))


def log_roles(gate: list, impl: list) -> dict:
    """Which parameter of the logging function is which, by type: the log and the level are the
    gate's two, the format a C string, the buffer the other pointer, the size the other integer,
    the image handle the untyped pointer. {} when the shape is another."""
    if len(gate) != 2 or len(impl) != 6:
        return {}
    roles = {}
    for index, spelling in enumerate(impl):
        if spelling == gate[0] and 'log' not in roles:
            roles['log'] = index
        elif spelling == gate[1] and 'type' not in roles:
            roles['type'] = index
        elif spelling.replace(' ', '') in ('constchar*', 'char*') and 'format' not in roles:
            roles['format'] = index
        elif spelling.replace(' ', '') == 'void*' and 'handle' not in roles:
            roles['handle'] = index
        elif spelling.endswith('*') and 'buffer' not in roles:
            roles['buffer'] = index
        elif '*' not in spelling and 'size' not in roles:
            roles['size'] = index
    return roles if len(roles) == 6 else {}


def log_verdict(observed: dict, roles: dict):
    """The level the logging function was called with, when the run shows the expansion called the
    gate once and the function once with the gate's log and level, the image handle, the format and
    the buffer and size the builtin makes; None otherwise."""
    impl, gate = observed.get('impl', []), observed.get('gate', [])
    if observed.get('impl_calls') != 1 or observed.get('gate_calls') != 1 or len(impl) != 6 or len(gate) < 2:
        return None
    if impl[roles['handle']] != observed.get('handle') or impl[roles['log']] != observed.get('log') or \
            gate[0] != observed.get('log') or impl[roles['type']] != gate[1]:
        return None
    if observed.get('format') != eval(LOG_SAMPLE[0]).encode('ascii') + b'\0':
        return None
    if observed.get('buffer') != observed.get('expected') or impl[roles['size']] != len(observed.get('expected', b'')):
        return None
    return gate[1]


def log_text(name: str, form: dict, gate: tuple, impl: tuple, roles: dict, level: int, section: str) -> str:
    """Our logging macro: the gate on the log and level, then the logging function with the image
    handle, the format placed in the observed section, and the builtin's buffer."""
    _, gate_parameters = gate
    _, parameters = impl
    arguments = [''] * 6
    arguments[roles['handle']] = '(%s)&%s' % (parameters[roles['handle']], form['handle'])
    arguments[roles['log']] = 'stxmac_l'
    arguments[roles['type']] = '(%s)%s' % (parameters[roles['type']], emit.int_literal(level))
    arguments[roles['format']] = 'stxmac_s'
    arguments[roles['buffer']] = '(%s)__builtin_os_log_format(stxmac_b, stxmac_format, ##__VA_ARGS__)' % \
        parameters[roles['buffer']]
    arguments[roles['size']] = '(%s)sizeof stxmac_b' % parameters[roles['size']]
    return ('#define %s(stxmac_log, stxmac_format, ...) __extension__({ %s stxmac_l = (stxmac_log); '
            'if (%s(stxmac_l, (%s)%s)) { __attribute__((section("%s"))) static const char stxmac_s[] = stxmac_format; '
            'unsigned char stxmac_b[__builtin_os_log_format_buffer_size(stxmac_format, ##__VA_ARGS__)]; %s(%s); } })'
            % (name, emit.declarator(gate_parameters[0], '').strip(), form['gate'], gate_parameters[1],
               emit.int_literal(level), section, form['function'], ', '.join(arguments)))


def signpost_listing_body(name: str, form: dict) -> str:
    """The statement whose -O1 listing shows a signpost macro's gate and emitting function."""
    return '%s(%s, %s, %s, %s, %s);' % ((name, form['log'], emit.int_literal(SIGNPOST_ID)) + SIGNPOST_SAMPLE)


def signpost_roles(gate: list, impl: list, observed: dict) -> dict:
    """Which parameter of the emitting function is which, from what its definition of ours recorded:
    the image handle the untyped pointer holding the handle, the log the gate's type holding the log,
    the name and the format the C strings holding the samples, the buffer the other pointer, the id
    the integer holding SIGNPOST_ID, the size the integer holding the builtin buffer's size, the
    type the one integer left. {} when the shape or the recorded words are another."""
    words, texts = observed.get('impl', []), observed.get('texts', {})
    if len(gate) != 1 or len(impl) != 8 or len(words) != 8:
        return {}
    name, format_text = (eval(SIGNPOST_SAMPLE[0]).encode('ascii') + b'\0', eval(SIGNPOST_SAMPLE[1]).encode('ascii') + b'\0')
    roles = {}
    integers = []
    for index, spelling in enumerate(impl):
        flat = spelling.replace(' ', '')
        if flat == 'void*' and words[index] == observed.get('handle') and 'handle' not in roles:
            roles['handle'] = index
        elif spelling == gate[0] and words[index] == observed.get('log') and 'log' not in roles:
            roles['log'] = index
        elif flat in ('constchar*', 'char*'):
            if texts.get(index) == name and 'name' not in roles:
                roles['name'] = index
            elif texts.get(index) == format_text and 'format' not in roles:
                roles['format'] = index
            else:
                return {}
        elif flat.endswith('*') and 'buffer' not in roles:
            roles['buffer'] = index
        elif '*' not in flat:
            integers.append(index)
        else:
            return {}
    for index in integers:
        if words[index] == SIGNPOST_ID and 'spid' not in roles:
            roles['spid'] = index
        elif words[index] == len(observed.get('expected', b'')) and 'size' not in roles:
            roles['size'] = index
        elif 'type' not in roles:
            roles['type'] = index
        else:
            return {}
    return roles if len(roles) == 8 else {}


def signpost_verdict(observed: dict, roles: dict):
    """The signpost type the emitting function was called with, when the run shows the expansion
    called the gate once with the log and the function once with the handle, the log, the id and the
    builtin's buffer and size, and the null and invalid ids called neither; None otherwise."""
    impl, gate = observed.get('impl', []), observed.get('gate', [])
    if not roles or observed.get('impl_calls') != 1 or observed.get('gate_calls') != 1 or len(impl) != 8 or not gate:
        return None
    if gate[0] != observed.get('log') or impl[roles['log']] != observed.get('log') or \
            impl[roles['handle']] != observed.get('handle') or impl[roles['spid']] != SIGNPOST_ID:
        return None
    if observed.get('buffer') != observed.get('expected') or impl[roles['size']] != len(observed.get('expected', b'')):
        return None
    if observed.get('guard_gate_calls') != 1 or observed.get('guard_impl_calls') != 1:
        return None
    if observed.get('null') is None or observed.get('invalid') is None:
        return None
    return impl[roles['type']]


def signpost_text(name: str, form: dict, gate: tuple, impl: tuple, fact: dict) -> str:
    """Our signpost macro: the format made optional as the SDK's is (\"\" before the arguments), then
    the null and invalid ids and the gate on the log, then the emitting function with the image
    handle, the observed type, the name and format in their observed sections and the builtin's
    buffer."""
    _, gate_parameters = gate
    _, parameters = impl
    roles = fact['roles']
    spid = emit.declarator(parameters[roles['spid']], '').strip()
    arguments = [''] * 8
    arguments[roles['handle']] = '(%s)&%s' % (parameters[roles['handle']], form['handle'])
    arguments[roles['log']] = 'stxmac_l'
    arguments[roles['type']] = '(%s)%s' % (parameters[roles['type']], emit.int_literal(fact['type']))
    arguments[roles['spid']] = 'stxmac_i'
    arguments[roles['name']] = 'stxmac_n'
    arguments[roles['format']] = 'stxmac_s'
    arguments[roles['buffer']] = '(%s)__builtin_os_log_format(stxmac_b, stxmac_format, ##__VA_ARGS__)' % \
        parameters[roles['buffer']]
    arguments[roles['size']] = '(%s)sizeof stxmac_b' % parameters[roles['size']]
    helper = 'stxmac_' + name
    return ('#define %s(stxmac_log, stxmac_id, stxmac_name, ...) %s(stxmac_log, stxmac_id, stxmac_name, "" __VA_ARGS__)\n'
            '#define %s(stxmac_log, stxmac_id, stxmac_name, stxmac_format, ...) __extension__({ %s stxmac_l = (stxmac_log); '
            '%s stxmac_i = (%s)(stxmac_id); '
            'if (stxmac_i != (%s)%s && stxmac_i != (%s)%s && %s(stxmac_l)) { '
            '__attribute__((section("%s"))) static const char stxmac_n[] = stxmac_name; '
            '__attribute__((section("%s"))) static const char stxmac_s[] = stxmac_format; '
            'unsigned char stxmac_b[__builtin_os_log_format_buffer_size(stxmac_format, ##__VA_ARGS__)]; %s(%s); } })'
            % (name, helper, helper, emit.declarator(gate_parameters[0], '').strip(), spid, spid,
               spid, emit.int_literal(fact['null'], 'unsigned long long'),
               spid, emit.int_literal(fact['invalid'], 'unsigned long long'), form['gate'],
               fact['name_section'], fact['section'], form['function'], ', '.join(arguments)))


def exported_roots(tokens: Iterable[str], exported: set) -> list:
    """The C symbol of each root name a library exports under that name: `_<name>`."""
    return sorted('_' + name for name in tokens if '_' + name in exported)


def cleanup_names(built: model_module.Model, form: dict) -> dict:
    """The handler record's routine, argument and link fields (by type), and the field of the
    thread's record that holds the stack (the one field of another record pointing to a handler).
    {} when the model has another shape."""
    record = built.records.get(form['record'])
    if record is None or not record.complete:
        return {}
    pointer = form['record'] + ' *'
    names = {}
    for field in record.fields:
        spelling = field.get('type', '').replace(' ', '')
        if field.get('type') == pointer:
            names['next'] = field['name']
        elif spelling == 'void*':
            names['arg'] = field['name']
        elif '(*)' in spelling:
            names['routine'] = field['name']
    holders = [(key, field['name']) for key, other in sorted(built.records.items())
               if other.complete and key != form['record']
               for field in other.fields if field.get('type') == pointer]
    if len(names) != 3 or len(holders) != 1:
        return {}
    names['holder'], names['stack'] = holders[0]
    return names


def cleanup_statement(name: str, form: dict, names: dict) -> str:
    """The cleanup probe: bits of CLEANUP_ALL, one per step (pushed on top, routine, argument, link,
    popped without running, popped and run once)."""
    stack = 'stxmac_t->%s' % names['stack']
    return ('{ int stxmac_n = 0; void (*stxmac_f)(void *) = +[](void *stxmac_a) { ++*(int *)stxmac_a; }; '
            '__auto_type stxmac_t = %(self)s(); void *stxmac_before = (void *)%(stack)s; __UINT64_TYPE__ stxmac_bits = 0; '
            '%(push)s(stxmac_f, &stxmac_n) '
            'stxmac_bits |= ((void *)%(stack)s != stxmac_before) ? 1 : 0; '
            'stxmac_bits |= ((void *)%(stack)s->%(routine)s == (void *)stxmac_f) ? 2 : 0; '
            'stxmac_bits |= (%(stack)s->%(arg)s == (void *)&stxmac_n) ? 4 : 0; '
            'stxmac_bits |= ((void *)%(stack)s->%(next)s == stxmac_before) ? 8 : 0; '
            '%(pop)s(0) '
            'stxmac_bits |= ((void *)%(stack)s == stxmac_before) ? 16 : 0; '
            'stxmac_bits |= (stxmac_n == 0) ? 32 : 0; '
            '%(push)s(stxmac_f, &stxmac_n) %(pop)s(1) '
            'stxmac_bits |= (stxmac_n == 1 && (void *)%(stack)s == stxmac_before) ? 64 : 0; '
            'stxmac_u("form:%(push)s", stxmac_bits, 0); }'
            % {'self': form['function'], 'stack': stack, 'push': name, 'pop': form['close'],
               'routine': names['routine'], 'arg': names['arg'], 'next': names['next']})


def cleanup_text(name: str, form: dict, names: dict, thread: str) -> str:
    """Our push/pop pair: a handler on the stack of pthread_self()'s record, popped in the same
    block and run when asked."""
    return ('#define %(push)s(stxmac_routine, stxmac_arg) { %(record)s stxmac_handler; %(thread)s stxmac_self = %(self)s(); '
            'stxmac_handler.%(routine)s = (stxmac_routine); stxmac_handler.%(arg)s = (stxmac_arg); '
            'stxmac_handler.%(next)s = stxmac_self->%(stack)s; stxmac_self->%(stack)s = &stxmac_handler;\n'
            '#define %(pop)s(stxmac_execute) stxmac_self->%(stack)s = stxmac_handler.%(next)s; '
            'if (stxmac_execute) (stxmac_handler.%(routine)s)(stxmac_handler.%(arg)s); }'
            % {'push': name, 'pop': form['close'], 'record': form['record'], 'thread': thread, 'self': form['function'],
               'routine': names['routine'], 'arg': names['arg'], 'next': names['next'], 'stack': names['stack']})
# The doubles the classification macros are asked about, as bit patterns: both zeros, one, the
# smallest subnormal and normal, the largest finite, both infinities and four NaNs.
CLASSIFY_SAMPLES = (
    0x0000000000000000, 0x8000000000000000, 0x3ff0000000000000, 0xbff0000000000000, 0x0000000000000001,
    0x8000000000000001, 0x0010000000000000, 0x7fefffffffffffff, 0x7ff0000000000000, 0xfff0000000000000,
    0x7ff8000000000000, 0xfff8000000000000, 0x7ff0000000000001, 0xffffffffffffffff,
)


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def capture(command: list) -> str:
    return subprocess.run(command, check=True, capture_output=True, text=True).stdout.strip()


def pinned_sdk(major: str) -> str:
    """The newest installed macOS SDK of PIN.json's major release, as GUI.Forms' native builds choose it
    (template_harness harness/cmake/llvm-macos-sdk.cmake); never another release."""
    developer = capture(['xcode-select', '-p'])
    folders = [pathlib.Path('/Library/Developer/CommandLineTools/SDKs'),
               pathlib.Path(developer) / 'Platforms/MacOSX.platform/Developer/SDKs']
    found = []
    for folder in folders:
        for path in folder.glob('MacOSX%s*.sdk' % major):
            version = path.name[len('MacOSX'):-len('.sdk')]
            if re.fullmatch(re.escape(major) + r'(\.[0-9]+)*', version):
                found.append(([int(part) for part in version.split('.')], str(path)))
    if not found:
        raise SystemExit('generate: no macOS %s SDK in %s' % (major, ' or '.join(str(folder) for folder in folders)))
    return max(found)[1]


class Run:
    """One generation: the probes' work folder, the toolchain, and everything observed."""

    def __init__(self, root: pathlib.Path, work: pathlib.Path, sdk: str) -> None:
        self.root = root
        self.work = work
        self.pin = json.loads((HERE / 'PIN.json').read_text(encoding='utf-8'))
        self.headers_asked, self.tokens = scan.read_roots(HERE / 'roots.txt')
        if not sdk.startswith('/'):
            sdk = pinned_sdk(sdk)
        self.sdk = sdk
        self.toolchain = probes.Toolchain(self.pin['clang'], sdk, self.pin['minimum_macos'], self.pin['llvm_bin'])
        self.report: list[str] = []
        self.models: dict[tuple, model_module.Model] = {}
        self.selections: dict[tuple, model_module.Selection] = {}
        self.facts: dict[str, dict] = {}
        self.fact_lines: dict[str, list] = {}
        self.graphs: dict[tuple, fragments.Graph] = {}
        self.fragment_failures: list[str] = []
        # {variant: {macro or compiler test: value}}: what the conditions were folded with (GENERATION.json).
        self.condition_values: dict[tuple, dict] = {}
        self.census_document: dict = {}
        self.coverage_failures: list[str] = []
        # Q9: the SDK macros of the emitted headers beyond roots.txt that we classify and write
        # where they have a form of ours; and the macros our sources name that have none (failures).
        self.extra_macros: set = set()
        self.form_failures: list[str] = []
        self.macro_info: dict = {}
        self.predefined: set = set()
        self.macro_declared: set = set()

    @contextmanager
    def stage(self, name: str):
        """Times one stage of the run, printed to stderr as it ends (`generate: 12.3 s  census`)."""
        start = time.monotonic()
        try:
            yield
        finally:
            elapsed = time.monotonic() - start
            self.__dict__.setdefault('timings', []).append((name, elapsed))
            print('generate: %7.1f s  %s' % (elapsed, name), file=sys.stderr, flush=True)

    def written_macros(self) -> set:
        """The macros whose definitions are blocks of ours: roots.txt's, and the FORMS beyond it
        (nil, Nil, MIN, MAX), whose own blocks hold them at their sites."""
        return set(self.tokens) | {name for name in FORMS if self.wants_form(name)}

    def wants_form(self, name: str) -> bool:
        """Whether a FORMS entry is written: our sources name it, or it goes beyond roots.txt (Q9)."""
        return name in FORMS and (name in self.tokens or bool(FORMS[name].get('beyond_roots')))

    @property
    def link_flags(self) -> list:
        flags = []
        for name in self.pin['frameworks']:
            flags += ['-framework', name]
        for name in self.pin['libraries']:
            flags.append('-l' + name)
        return flags

    # --- 1. the model ------------------------------------------------------------------------------
    def build_models(self) -> None:
        asked = sorted(set(self.headers_asked) - RESOURCE_HEADERS)
        self.headers = probes.existing_headers(self.sdk, asked)
        for header in sorted(set(asked) - set(self.headers)):
            self.report.append('header %s: not in the SDK (another platform\'s)' % header)
        existing = self.headers
        self.headers = probes.self_contained(self.toolchain, existing, self.work, 'objc')
        for header in sorted(set(existing) - set(self.headers)):
            self.report.append('header %s: a part of another header, not included by itself' % header)
        self.umbrella = self.work / 'umbrella.h'
        self.plain_headers = probes.self_contained(self.toolchain, self.headers, self.work, 'plain')
        self.umbrella.write_text(probes.umbrella_text(self.headers, self.plain_headers), encoding='utf-8')
        # C and Objective-C (Q1): the headers each reads by itself, and their umbrella.
        self.c_headers = probes.self_contained(self.toolchain, self.plain_headers, self.work, 'c')
        self.objc_c_headers = probes.self_contained(self.toolchain, self.headers, self.work, 'objc-c')
        self.c_umbrella = self.work / 'umbrella-c.h'
        self.c_umbrella.write_text(probes.umbrella_text(self.objc_c_headers, set(self.c_headers) & set(self.objc_c_headers)),
                                   encoding='utf-8')
        self.umbrellas = {'objc': self.umbrella, 'plain': self.umbrella, 'c': self.c_umbrella, 'objc-c': self.c_umbrella}
        for header in sorted(set(self.plain_headers) - set(self.c_headers)):
            self.report.append('header %s: read in C++ only (not by itself in C)' % header)
        for header in sorted(set(self.headers) - set(self.objc_c_headers)):
            self.report.append('header %s: read in Objective-C++ only (not by itself in Objective-C)' % header)
        for arch, language in emit.VARIANTS:
            with self.stage('%s %s: dump and model' % (arch, language)):
                dump = probes.ast_dump(self.toolchain, arch, language, self.umbrellas[language], self.work / 'ast.json')
                text = dump.read_text(encoding='utf-8', errors='replace')
                built = model_module.Model()
                for node, file, line in ast_stream.iter_located(text, model_module.Model.wants):
                    built.add(node, self.canonical(file), line)
                del text
                dump.unlink()
                self.models[(arch, language)] = built
            with self.stage('%s %s: include graph (listings)' % (arch, language)):
                self.graphs[(arch, language)] = self.include_graph(arch, language)
            self.order_dependent(arch, language, built)

    def variant_headers(self, language: str) -> list:
        """The public headers a unit of this language includes (the umbrella's)."""
        return sorted({'objc': self.headers, 'plain': self.plain_headers, 'c': self.c_headers,
                       'objc-c': self.objc_c_headers}[language])

    def header_languages(self) -> dict:
        """{public header: the languages that read it by itself}."""
        found: dict[str, set] = {}
        for language in emit.LANGUAGES:
            for header in self.variant_headers(language):
                found.setdefault(header, set()).add(language)
        return found

    def fragment_languages(self) -> dict:
        """{fragment include name: (its SDK file, the languages that read it)} of every fragment
        written: each is compiled by itself, as its SDK header stands alone, or, marked as read
        through another (marker.py: the indirect-only ones, whose #error refuses a unit that
        includes them by themselves, as the SDK's does), through that one."""
        found: dict[str, tuple] = {}
        for variant, items in getattr(self, 'placed', {}).items():
            for file in items:
                if file not in self.keep or not fragments.fragment_path(file):
                    continue
                found.setdefault(fragments.fragment_path(file), (file, set()))[1].add(variant[1])
        return found

    def include_graph(self, arch: str, language: str) -> fragments.Graph:
        """The SDK's include graph and macro definitions for one variant, from each public header's
        own listing."""
        listings = probes.include_listings(self.toolchain, arch, language, self.variant_headers(language), self.work,
                                           fragments.parse_listing)
        graph = fragments.build_graph(listings, self.locate, self.canonical)
        self.report.extend('%s on %s %s' % (note, arch, language) for note in graph.notes)
        return graph

    def canonical(self, path: str) -> str:
        """The file a path names: SDK symlinks (usr/include/pthread.h is pthread/pthread.h, a
        framework's Headers its Versions' Headers) resolved, so each file is one fragment."""
        if not path or path.startswith('<'):
            return path
        cache = self.__dict__.setdefault('canonical_paths', {})
        if path not in cache:
            cache[path] = os.path.realpath(path)
        return cache[path]

    def listing(self, arch: str, language: str, header: str, prelude: str = ''):
        """One canonical listing of `header` (a name, or an absolute path) after `prelude`."""
        cache = self.__dict__.setdefault('listing_cache', {})
        key = (arch, language, header, prelude)
        if key not in cache:
            raw = probes.include_listings(self.toolchain, arch, language, [header], self.work, fragments.parse_listing,
                                          prelude)[header]
            cache[key] = fragments.canonical_listing(raw, self.canonical)
        return cache[key]

    def order_dependent(self, arch: str, language: str, built: model_module.Model) -> None:
        """The SDK's order-dependent content for one variant (fragments.order_conditions): the
        umbrella's listing against each header's own; declarations only a header read alone holds
        come from that header's own dump; each difference gets the guard condition that decides
        it, or is a case for the owner."""
        graph = self.graphs[(arch, language)]
        timer = self.stage('%s %s: umbrella listing and declarations read alone' % (arch, language))
        timer.__enter__()
        umbrella = self.listing(arch, language, str(self.umbrellas[language]))
        for header, files in sorted(fragments.standalone_lines(graph, umbrella).items()):
            unit = self.work / ('alone-%s-%s.h' % (arch, language))
            unit.write_text('#include <%s>\n' % header, encoding='utf-8')
            dump = probes.ast_dump(self.toolchain, arch, language, unit, self.work / 'ast-alone.json')
            text = dump.read_text(encoding='utf-8', errors='replace')
            for node, file, line in ast_stream.iter_located(text, model_module.Model.wants):
                file = self.canonical(file)
                if line in files.get(file, ()):
                    if not built.add_extra(node, file, line):
                        graph.cases.append('%s %s at line %d of %s (read through <%s>): declared only when read '
                                           'alone, and not a typedef, function or variable'
                                           % (node.get('kind', ''), node.get('name', ''), line,
                                              fragments.label(file), header))
            del text
            dump.unlink()
        timer.__exit__(None, None, None)
        with self.stage('%s %s: clang headers alone' % (arch, language)):
            self.resource_declarations(arch, language, built)
        site_lines = built.site_lines()

        def relevant(file: str, item: tuple, in_umbrella: bool) -> bool:
            kind, key = item
            if kind == 'include':
                return True
            if kind == 'line':
                return (file, key) in site_lines
            # A macro's definition that its own #ifndef skips (defined before this header in the
            # other order) is a repeat, which the macro guards judge; only our sources' macros matter.
            other = umbrella if not in_umbrella else graph.listings[graph.supplier[file]]
            here = graph.listings[graph.supplier[file]] if not in_umbrella else umbrella
            name = key[1]
            if name not in self.tokens:
                return False
            return not (other.define_seq.get(name, 1 << 60) < other.enter_seq.get(file, 0)
                        or here.define_seq.get(name, 1 << 60) < here.enter_seq.get(file, 0))

        def verify(holder: str, macro: str) -> bool:
            try:
                listing = self.listing(arch, language, holder, '#define %s\n' % macro)
            except probes.ProbeError:
                return False
            return holder in listing.enter_seq and not listing.lines.get(holder) and not listing.defines.get(holder)

        def probe(header: str, macros: list):
            # A body that names nothing: `#if FOO > 1` still reads (as 0 > 1).
            try:
                return self.listing(arch, language, header,
                                    ''.join('#define %s stxmac_defined_first\n' % macro for macro in macros))
            except probes.ProbeError:
                return fragments.Listing()

        def source(file: str) -> list:
            # The SDK header's own text, for its directives (the pinned SDK this run reads).
            cache = self.__dict__.setdefault('source_cache', {})
            if file not in cache:
                cache[file] = pathlib.Path(file).read_text(encoding='utf-8', errors='replace').split('\n')
            return cache[file]

        with self.stage('%s %s: order conditions (probes)' % (arch, language)):
            fragments.order_conditions(graph, umbrella, probe, verify, relevant, source, self.tokens)
        # Every item under the SDK's directives, folded for this variant (conditions.py).
        import census
        import conditions
        timer = self.stage('%s %s: compiler tests and __has_include' % (arch, language))
        timer.__enter__()
        texts = {}
        for file in graph.includes:
            if model_module.header_name(file) or fragments.resource_name(file):
                try:
                    texts[file] = census.HeaderText(file, source(file))
                except OSError:
                    continue
        predefined = census.predefined(self, (arch, language))
        values = dict(predefined)
        for macro, digest in umbrella.final.items():
            if macro not in values and census.CONFIG_PATTERN.match(macro):
                values[macro] = ' '.join(umbrella.bodies.get(digest, ('', ''))).strip()
        bodies: dict = {}
        for entries in graph.defines.values():
            for _, name, digest in entries:
                found = graph.bodies.get(digest) or umbrella.bodies.get(digest)
                if found and found[0].strip():
                    bodies.setdefault(name, set()).add(found)
        values.update(census.test_values(self, (arch, language), texts, self.work, bodies))
        self.condition_values[(arch, language)] = values
        timer.__exit__(None, None, None)
        with self.stage('%s %s: conditions by construction' % (arch, language)):
            for note in conditions.construct(graph, source, set(predefined), values, self.written_macros(), site_lines,
                                               [umbrella]):
                self.report.append('%s (%s %s)' % (note, arch, language))
        with self.stage('%s %s: __need_ selections' % (arch, language)):
            self.resource_selections(arch, language, built)

    def resource_declarations(self, arch: str, language: str, built: model_module.Model) -> None:
        """What each of clang's headers in the graph declares when read by itself (Model.resource).
        The umbrella's dump sees a clang header's names only where it read them first: in the
        Objective-C umbrella the SDK's size_t comes before clang's <__stddef_size_t.h>, which its
        `#if !defined(_SIZE_T)` then skips, while <libkern/OSAtomic.h> alone reads clang's first."""
        graph = self.graphs[(arch, language)]
        for file in sorted(graph.includes):
            name = fragments.resource_name(file)
            if not name or built.resource.get(file):
                continue
            unit = self.work / ('resource-%s-%s.h' % (arch, language))
            unit.write_text('#include <%s>\n' % name, encoding='utf-8')
            try:
                dump = probes.ast_dump(self.toolchain, arch, language, unit, self.work / 'ast-resource.json')
            except probes.ProbeError:
                self.report.append('clang header %s on %s %s: not readable by itself' % (name, arch, language))
                continue
            text = dump.read_text(encoding='utf-8', errors='replace')
            for node, located, line in ast_stream.iter_located(text, model_module.Model.wants):
                located = self.canonical(located)
                if model_module.domain_of(located) == 'resource':
                    built.add_resource(node, located)
            del text
            dump.unlink()

    def read_census(self, path: str) -> None:
        """The census of the pinned SDK (census.py): from `path` (a census.json the census wrote for
        this SDK), or run now. Every row must have a rule (census.coverage): a row without one is
        a failure of this run; the census's report lines join ours."""
        import census
        if path:
            document = json.loads(pathlib.Path(path).read_text(encoding='utf-8'))
            if document.get('sdk') != self.sdk:
                raise SystemExit('generate: %s is a census of %s, not of %s' % (path, document.get('sdk'), self.sdk))
        else:
            (self.work / 'census').mkdir(parents=True, exist_ok=True)
            document = census.census(self.root, self.work / 'census', self.sdk, log=lambda line: None).document()
        self.census_document = document
        self.coverage_failures, lines = census.coverage(document)
        self.report.extend(lines)

    def resource_selections(self, arch: str, language: str, built: model_module.Model) -> None:
        """What each of clang's headers declares under each __need_ selection the SDK makes before
        including it (Model.resource[(file, needs)]; F11d): `#define __need_size_t` then <stddef.h>
        declares size_t alone."""
        graph = self.graphs[(arch, language)]
        targets = {}
        for (file, line), needs in graph.selections.items():
            for at, target in graph.includes.get(file, []):
                if at == line and fragments.resource_name(target):
                    targets.setdefault((target, needs), None)
        for target, needs in sorted(targets, key=lambda item: (item[0], sorted(item[1]))):
            if (target, needs) in built.resource:
                continue
            unit = self.work / ('resource-need-%s-%s.h' % (arch, language))
            unit.write_text(''.join('#define %s\n' % name for name in sorted(needs)) +
                            '#include <%s>\n' % fragments.resource_name(target), encoding='utf-8')
            try:
                dump = probes.ast_dump(self.toolchain, arch, language, unit, self.work / 'ast-resource-need.json')
            except probes.ProbeError:
                self.report.append('clang header %s with %s on %s %s: not readable'
                                   % (fragments.resource_name(target), ' '.join(sorted(needs)), arch, language))
                continue
            text = dump.read_text(encoding='utf-8', errors='replace')
            selected = model_module.Model()
            for node, located, line in ast_stream.iter_located(text, model_module.Model.wants):
                located = self.canonical(located)
                if model_module.domain_of(located) == 'resource':
                    selected.add_resource(node, located)
            del text
            dump.unlink()
            built.resource[(target, needs)] = set().union(*selected.resource.values()) if selected.resource else set()
            # And what the selection leaves defined (clang's once-macros: `_SIZE_T` alone).
            prelude = ''.join('#define %s\n' % name for name in sorted(needs))
            try:
                listing = self.listing(arch, language, fragments.resource_name(target), prelude)
            except probes.ProbeError:
                continue
            names = set()
            for file, found in listing.defines.items():
                if fragments.resource_name(file):
                    names |= {name for _, name, _ in found}
            for file, found in listing.undefs.items():
                if fragments.resource_name(file):
                    names -= {name for _, name in found}
            built.resource[(target, needs, 'defines')] = names

    def search_path(self) -> list:
        """The directories an angled include searches, in clang's order for the Darwin target:
        clang's own headers (its resource directory), then the SDK's usr/include. Frameworks are
        searched after them by `Framework/name` (locate)."""
        cache = self.__dict__.setdefault('search_dirs', [])
        if not cache:
            output = probes.run([self.toolchain.clangxx, '-print-resource-dir']).stdout
            resource = output.decode('utf-8', 'replace').strip()
            cache += [self.canonical(str(pathlib.Path(resource) / 'include')),
                      self.canonical(str(pathlib.Path(self.sdk) / 'usr/include'))]
        return cache

    def locate(self, spelled: str, angled: bool, includer: str, directive: str):
        """The file a skipped directive names, by clang's search order: the includer's folder for a
        quoted name, clang's resource directory, usr/include, then a framework's Headers. An
        #include_next searches the directories after the one its includer was found in (clang's
        <limits.h> to the SDK's)."""
        root = pathlib.Path(self.sdk)
        directories = self.search_path()
        candidates = []
        if directive == 'include_next':
            folder = includer.rsplit('/', 1)[0]
            after = [index for index, directory in enumerate(directories)
                     if folder == directory or folder.startswith(directory + '/')]
            if not after:
                return None
            # The directory the includer was found in: the longest that holds it.
            found = max(after, key=lambda index: len(directories[index]))
            candidates += [directory + '/' + spelled for directory in directories[found + 1:]]
        else:
            if not angled:
                candidates.append(includer.rsplit('/', 1)[0] + '/' + spelled)
            candidates += [directory + '/' + spelled for directory in directories]
            if '/' in spelled:
                framework, rest = spelled.split('/', 1)
                candidates.append(str(root / 'System/Library/Frameworks' / (framework + '.framework') / 'Headers' / rest))
                candidates += sorted(str(path) for path in (root / 'System/Library/Frameworks').glob(
                    '*.framework/Frameworks/%s.framework/Headers/%s' % (framework, rest)))
        for candidate in candidates:
            if pathlib.Path(candidate).is_file():
                return self.canonical(candidate)
        return None

    # --- 2. the macros ------------------------------------------------------------------------------
    def classify_macros(self) -> None:
        """Which used macros are constants, strings, addresses, lvalues or member names, per
        architecture (the classes agree; the values are taken per architecture later)."""
        objc_model = self.models[('arm64', 'objc')]
        declared = set(objc_model.functions) | set(objc_model.variables) | set(objc_model.typedefs) | \
            set(objc_model.enumerators)
        self.macro_info = {}
        for arch in self.pin['architectures']:
            for name, info in probes.macro_names(self.toolchain, arch, self.umbrella, self.work).items():
                self.macro_info.setdefault(name, info)
        predefined = probes.predefined_macros(self.toolchain, self.pin['architectures'])
        self.predefined = predefined
        self.macro_declared = declared
        # A root that is a paste's prefix (`arm_thread_state64_get_` in compiler-rt's
        # `arm_thread_state64_get_##r(...)`): every SDK macro it begins is reached from the root.
        self.pasted = pasted_macros(self.tokens, self.macro_info, declared | predefined)
        self.tokens |= self.pasted
        # Q9: every SDK macro the headers we emit define, beyond roots.txt, is classified too; one
        # with a form of ours is written at its sites (emit), one without is a report line.
        self.extra_macros = self.emitted_header_macros() - self.tokens - predefined - declared - set(FORMS)
        asked = self.tokens | self.extra_macros
        # A function-like macro FORMS has no form of: written as its SDK definition, its parameters
        # and its body's tokens (the expansion form, expansion_targets), in the variants that define it.
        candidates = sorted(name for name, info in self.macro_info.items()
                            if name in asked and name not in predefined and not info['function_like'] and name not in declared
                            and model_module.domain_of(info['file']) != 'resource' and name not in FORMS)
        typed, types, strings, aliases, lvalues = self.classify_candidates(candidates)
        work = self.work
        arch = self.pin['architectures'][0]
        # Which pointer-typed macros are Objective-C objects is observed, not read from the type's
        # spelling (ARC writes `__strong`, protocols write `<...>`): under ARC only a retainable
        # object pointer takes a __bridge cast.
        pointers = sorted(name for name in typed if name not in strings and name not in aliases and name not in lvalues
                          and '*' in types.get(name, ('', ''))[1])
        bridged = set(probes.trial(self.toolchain, arch, 'objc', self.umbrella, work, 'ob',
                                   {name: 'const void *stxmac_ob_%s = (__bridge const void *)(%s);' % (name, name)
                                    for name in pointers})) if pointers else set()
        self.classes = {}
        for name in sorted(typed):
            qualified, canonical = types.get(name, ('', ''))
            domain = model_module.domain_of(self.macro_info[name]['file'])
            entry = {'domain': domain, 'type': model_module.clean_type(qualified),
                     'canonical': model_module.clean_type(canonical)}
            if name in aliases:
                entry['kind'] = 'alias'
            elif name in lvalues:
                entry['kind'] = 'call-lvalue'
            elif name in strings:
                entry['kind'] = 'string'
            elif is_integral(entry['canonical']):
                entry['kind'] = 'int'
            elif objc_model.typedefs.get(entry['type'], {}).get('tag_id') in objc_model.enums_by_id:
                entry['kind'] = 'enum'
            elif entry['canonical'] in ('double', 'float'):
                entry['kind'] = 'float'
            elif pointer_kind(name, entry['canonical'], qualified, bridged, objc_model):
                entry['kind'] = pointer_kind(name, entry['canonical'], qualified, bridged, objc_model)
                if entry['kind'] == 'object':
                    # A candidate only: settle_objects keeps it an object when its value is an exported
                    # object's address, written with the typedef that names its type in C++ too.
                    entry['object_type'] = object_typedef(entry['type'], objc_model, self.tokens)
            else:
                self.report.append('macro %s: type %s, not a value we spell' % (name, qualified))
                continue
            self.classes[name] = entry
        calls = probes.lvalue_calls(self.toolchain, arch, self.umbrella, work,
                                    sorted(name for name, entry in self.classes.items() if entry['kind'] == 'call-lvalue'))
        for name, entry in list(self.classes.items()):
            if entry['kind'] == 'call-lvalue':
                if name in calls:
                    entry['function'] = calls[name][1:]
                else:
                    self.report.append('macro %s: an lvalue reached through more than one call' % name)
                    del self.classes[name]
        # Member names (sa_handler): an untyped macro that names a member of a record whose fields
        # share its prefix.
        for name in sorted(set(candidates) - set(typed)):
            self.report.append('macro %s: no expression by itself (a member name, a keyword or an attribute)' % name)
        untyped = sorted(name for name in set(candidates) - set(typed) if MEMBER_MACRO.fullmatch(name))
        members = {}
        for name in untyped:
            prefix = name.split('_', 1)[0] + '_'
            for key, record in sorted(objc_model.records.items()):
                if not record.name or not record.complete:
                    continue
                if any(field.get('name', '').startswith(prefix) for field in record.fields):
                    members['%s@%s' % (name, record.name)] = (
                        'constexpr __SIZE_TYPE__ stxmac_mm_%s_%s = __builtin_offsetof(%s %s, %s);'
                        % (name, record.name, record.tag, record.name, name))
        survivors = probes.trial(self.toolchain, arch, 'objc', self.umbrella, work, 'mm', members) if members else {}
        fits: dict[str, list] = {}
        for key in sorted(survivors):
            name, record_name = key.split('@', 1)
            fits.setdefault(name, []).append(record_name)
        for name, record_names in sorted(fits.items()):
            # The record our sources name (struct sigaction over the kernel's struct __sigaction).
            record_names.sort(key=lambda item: (item not in self.tokens, item.startswith('_'), item))
            record = next(item for item in objc_model.records.values() if item.name == record_names[0] and item.complete)
            self.classes[name] = {'domain': model_module.domain_of(self.macro_info[name]['file']),
                                  'kind': 'member', 'record': '%s %s' % (record.tag, record.name),
                                  'record_name': record.name, 'type': '', 'canonical': ''}
        self.prove_constants()

    def prove_constants(self) -> None:
        """A value form only for a constant the compiler proves at compile time (ruled 2026-12-25):
        each int, enum, float and string class is a C++ constexpr initializer on every architecture
        (constant_proofs); a pointer-typed macro never has one, null or not (CFSTR,
        CFUUIDGetConstantUUIDWithBytes: a run's addresses; DISPATCH_APPLY_AUTO, SIG_DFL: their
        expansion is what the SDK writes). The others leave the classes for the expression form (expansion.py),
        which fails the run where it has none."""
        self.proven: set = set()
        candidates = {name: entry for name, entry in self.classes.items() if entry['kind'] in VALUE_KINDS}
        proven = None
        for arch in self.pin['architectures']:
            kept = set(probes.trial(self.toolchain, arch, 'objc', self.umbrella, self.work, 'constant',
                                    constant_proofs(candidates))) if candidates else set()
            proven = kept if proven is None else proven & kept
        self.proven = proven or set()
        for name, entry in sorted(self.classes.items()):
            if entry['kind'] == 'pointer' or (entry['kind'] in VALUE_KINDS and name not in self.proven):
                self.report.append('macro %s: %s, no constant the compiler proves; the expression form'
                                   % (name, 'pointer-typed' if entry['kind'] == 'pointer' else 'its value'))
                del self.classes[name]

    def value_form_failures(self, variant_blocks: dict) -> list:
        """Every value form written is a constant the compiler proved (prove_constants), and none
        is pointer-typed: a value a probe read at run time is never written."""
        failures = set()
        for variant, blocks in variant_blocks.items():
            for block in blocks.values():
                if block.kind not in ('macro-value', 'macro-symbol'):
                    continue
                entry = self.classes.get(block.name, {})
                if entry.get('kind') == 'pointer':
                    failures.add('macro %s: a pointer-typed value form' % block.name)
                elif entry.get('kind') in VALUE_KINDS and block.name not in self.__dict__.get('proven', set()):
                    failures.add('macro %s: a value form no compile-time proof stands behind' % block.name)
        return sorted(failures)

    def expansion_targets(self) -> set:
        """The SDK macros our sources name that no class, FORMS entry or include guard writes: each
        is written in the expansion form (expansion.py, Q9 class g and its kin)."""
        guards = {guard for graph in self.graphs.values() for guard in graph.guards.values()}
        # An object candidate too: settle_objects decides after the probes whether it stays one; the
        # form is written only where it does not (forms).
        settled = {name for name, entry in self.classes.items() if entry['kind'] != 'object'}
        # And every function-like SDK macro the emitted headers define (Q9) that FORMS has no form of.
        extra = {name for name in self.__dict__.get('extra_macros', set()) & set(self.macro_info) if self.macro_info[name]['function_like']}
        return {name for name in (self.tokens | extra) & set(self.macro_info) - self.predefined - self.macro_declared
                - set(FORMS) - settled - guards if model_module.domain_of(self.macro_info[name]['file']) != 'resource'}

    def expansion_forms(self) -> None:
        """Per variant, {macro: (text, names)} of the expansion form of every target, and of the
        support macros a paste of a parameter can form (expansion.Expander.support). A target whose
        definition this form cannot rebuild fails the run; a support macro that cannot is left out,
        with a report line."""
        import expansion
        targets = self.expansion_targets()
        ours = {name for name in self.classes if name not in self.extra_macros} | \
            {name for name in FORMS if self.wants_form(name)} | targets
        self.expansions: dict[tuple, dict] = {}
        self.expansion_support: set = set()
        for variant in emit.VARIANTS:
            listing = self.umbrella_listing(variant)
            final = listing.final

            def definition(name: str, listing=listing, final=final):
                digest = final.get(name)
                return None if digest is None else listing.bodies.get(digest)

            def families(prefix: str, suffix: str, final=final) -> list:
                # The macros a paste can form whose other part is itself a macro (__AVAILABILITY_INTERNAL
                # with __MAC_10_6): an argument the caller passes; a paste forming a new name
                # (OS_##name) forms no macro.
                if prefix:
                    return sorted(name for name in final if name.startswith(prefix) and name[len(prefix):] in final)
                return sorted(name for name in final if name.endswith(suffix) and name[:-len(suffix)] in final)

            expander = expansion.Expander(definition, lambda name: name in ours, families,
                                          expansion.language_words(variant[1]))
            forms = {}
            for name in sorted(targets):
                if definition(name) is None:
                    continue
                try:
                    forms[name] = expander.form(name)
                except expansion.Failure as failure:
                    line = 'macro %s on %s %s: its expansion form fails (%s)' % (name, variant[0], variant[1], failure)
                    if name not in self.tokens:
                        # Beyond the roots (Q9): a report line; one reached from a root fails below
                        # (unwritten_macros).
                        self.report.append(line)
                    elif name in self.classes:
                        # An object candidate: a failure only if it turns out no exported object.
                        self.__dict__.setdefault('object_form_failures', {}).setdefault(name, []).append(line)
                    else:
                        self.form_failures.append(line)
            done = set(forms)
            while expander.support - done:
                name = sorted(expander.support - done)[0]
                done.add(name)
                try:
                    forms[name] = expander.form(name)
                    self.expansion_support.add(name)
                except expansion.Failure as failure:
                    self.report.append('macro %s on %s %s: a support macro\'s expansion form fails (%s)'
                                       % (name, variant[0], variant[1], failure))
            self.expansions[variant] = forms

    def emitted_header_macros(self) -> set:
        """The macros the SDK headers we emit define (Q9): the headers that hold a site of what the
        roots select, read in any variant; less the macros their structure writes (include guards,
        once-macros and __need_ selections, which conditions.py places)."""
        names: set = set()
        for variant, built in self.models.items():
            selection = model_module.select(built, self.tokens)
            chosen = {'typedef': selection.typedefs, 'record': selection.records, 'fwd-tag': selection.records,
                      'enum': selection.enums, 'fwd-enum': selection.enums, 'function': selection.functions,
                      'variable': selection.variables}
            files = {entry[0] for (kind, key), entries in built.sites.items() if key in chosen.get(kind, ())
                     for entry in entries}
            files |= {entry[0] for (kind, key), entries in built.objc_nodes.items()
                      if key in {'class': selection.classes, 'protocol': selection.protocols}.get(kind, ())
                      for entry in entries}
            graph = self.graphs[variant]
            structural = set(graph.guards.values()) | {macro for _, macro in graph.once}
            for file in files:
                for _, name, _ in graph.defines.get(file, []):
                    if name not in structural and not name.startswith('__need_'):
                        names.add(name)
        return names

    def classify_candidates(self, candidates: list) -> tuple:
        """(typed, types, strings, aliases, lvalues) of the candidate macros, each classified on the
        first architecture where it is an expression: a later one asks only what the earlier left,
        and never replaces a type an earlier one found."""
        # Each architecture classifies what the ones before it could not: a macro of one
        # architecture's headers only (x86_THREAD_STATE64) is classified where it is defined, and its
        # value is taken per architecture with the rest (emit.merge conditions it).
        work = self.work
        typed, types, strings, aliases, lvalues = set(), {}, set(), set(), set()
        for arch in self.pin['architectures']:
            remaining = [name for name in candidates if name not in typed]
            if not remaining:
                break
            found = set(probes.trial(self.toolchain, arch, 'objc', self.umbrella, work, 'mt-' + arch,
                                     {name: 'auto stxmac_mt_%s = (%s);' % (name, name) for name in remaining}))
            if not found:
                continue
            # declared_types reads the variables stxmac_<name>_*: the name is the lines' prefix, `mt`.
            # Only this round's names are asked, so an earlier architecture's types stay.
            observed = probes.declared_types(self.toolchain, arch, 'objc', self.umbrella, work, 'mt',
                                             {name: 'auto stxmac_mt_%s = (%s);' % (name, name) for name in found})
            for name, value in observed.items():
                types.setdefault(name, value)
            # A string literal is an lvalue too, so the literals are told apart first.
            found_strings = set(probes.trial(self.toolchain, arch, 'objc', self.umbrella, work, 'st-' + arch,
                                             {name: 'constexpr const char stxmac_st_%s[] = %s;' % (name, name)
                                              for name in found}))
            found_aliases = set(probes.trial(self.toolchain, arch, 'objc', self.umbrella, work, 'la-' + arch,
                                             {name: 'constexpr const void *stxmac_la_%s = &(%s);' % (name, name)
                                              for name in found - found_strings}))
            lvalues |= set(probes.trial(self.toolchain, arch, 'objc', self.umbrella, work, 'lf-' + arch,
                                        {name: 'void *stxmac_lf_%s() { return (void *)&(%s); }' % (name, name)
                                         for name in found - found_strings - found_aliases}))
            typed |= found
            strings |= found_strings
            aliases |= found_aliases
        return typed, types, strings, aliases, lvalues

    # --- 3. values that decide the selection ------------------------------------------------------------
    def macro_statements(self) -> list:
        statements = []
        for name, entry in sorted(self.classes.items()):
            kind = entry['kind']
            key = 'macro:' + name
            if kind in ('int', 'enum'):
                statements.append('stxmac_u("%s", (__UINT64_TYPE__)(%s), (%s) < 0);' % (key, name, name))
            elif kind == 'float':
                statements.append('stxmac_f("%s", (double)(%s));' % (key, name))
            elif kind == 'string':
                statements.append('stxmac_s("%s", %s, sizeof(%s));' % (key, name, name))
            elif kind == 'pointer':
                statements.append('stxmac_p("%s", (const void *)(%s));' % (key, name))
            elif kind == 'object':
                statements.append('stxmac_p("%s", (__bridge const void *)(%s));' % (key, name))
            elif kind == 'alias':
                statements.append('stxmac_p("%s", (const void *)&(%s));' % (key, name))
            elif kind == 'member':
                record = entry['record']
                statements.append('stxmac_u("member:%s", __builtin_offsetof(%s, %s), 0);' % (name, record, name))
                statements.append('stxmac_u("membersize:%s", sizeof(((%s *)0)->%s), 0);' % (name, record, name))
        for name, helper in sorted(HELPERS.items()):
            if 'address' in helper and name in self.tokens:
                statements.append('stxmac_p("%s", (__bridge const void *)%s());' % (helper['address'], name))
        for name, form in sorted(FORMS.items()):
            if name in self.tokens and form['family'] == 'lvalue0':
                statements.append('stxmac_p("form:%s", (const void *)&(%s()));' % (name, name))
            elif name in self.tokens and form['family'] == 'initializer':
                statements.append('{ static %s v = %s; stxmac_b("form:%s", &v, sizeof v); }' % (form['type'], name, name))
            elif name in self.tokens and form['family'] == 'field':
                statements.append('{ %s k; memset(&k, 0, sizeof k); for (__SIZE_TYPE__ i = 0; i < sizeof k / 8; ++i) '
                                  '{ __UINT64_TYPE__ n = i + 1; memcpy((char *)&k + 8 * i, &n, 8); } '
                                  'stxmac_u("form:%s", (__UINT64_TYPE__)%s(k), 0); }' % (form['record'], name, name))
            elif name in self.tokens and form['family'] == 'call':
                argument = '((locale_t)0)' if form['parameters'] else ''
                statements.append('stxmac_u("form:%s", (__UINT64_TYPE__)%s%s, 0);' % (name, name, argument))
        return statements

    def observe_macros(self) -> None:
        for arch in self.pin['architectures']:
            statements = self.trial_statements(arch, 'pre', self.macro_statements())
            self.facts[arch] = {'values': probes.values(self.toolchain, arch, self.umbrella, self.work, statements,
                                                        self.link_flags, 'pre')}
            self.facts[arch]['log_functions'] = self.log_listing(arch)

    def log_listing(self, arch: str) -> dict:
        """{oslog form: (gate, logging function)} from an -O1 listing of each SDK expansion: each
        macro calls its own (os_log_error its error function), so the recorder and our text name what
        the listing shows. Taken before the selection, which they join (extra_roots)."""
        forms = self.logging_forms()
        if not forms:
            return {}
        calls = probes.call_lists(self.toolchain, arch, self.umbrella, self.work,
                                  {name: signpost_listing_body(name, form) if form['family'] == 'signpost' else
                                   '%s(%s, %s, %s);' % (name, form['log'], LOG_SAMPLE[0], LOG_SAMPLE[1])
                                   for name, form in forms}, 'log-calls')
        result = {}
        for name, _ in forms:
            functions = log_functions(calls.get(name, []))
            if functions is None:
                self.report.append('form %s on %s: the expansion calls %s, not a gate and a logging function'
                                   % (name, arch, calls.get(name, [])))
                continue
            result[name] = functions
        return result

    def trial_statements(self, arch: str, name: str, statements: list) -> list:
        """The statements that compile, each tried in its own function after the values prelude."""
        candidates = {'%06d' % index: 'static void stxmac_t%06d(void) { %s }' % (index, statement)
                      for index, statement in enumerate(statements)}
        kept = probes.trial(self.toolchain, arch, 'objc', self.umbrella, self.work, 'trial-' + name, candidates,
                            prefix=probes.VALUES_PRELUDE)
        for key in sorted(set(candidates) - set(kept)):
            self.report.append('%s probe on %s: %s does not compile' % (name, arch, statements[int(key)]))
        return [statements[int(key)] for key in sorted(kept)]

    def sdk_macro_body(self, name: str):
        """(parameters, body) of the SDK's definition of a macro in force after the Objective-C++
        umbrella, or None."""
        listing = self.umbrella_listing(('arm64', 'objc'))
        digest = listing.final.get(name)
        return None if digest is None else listing.bodies.get(digest)

    def umbrella_listing(self, variant: tuple):
        return self.listing(variant[0], variant[1], str(self.umbrellas[variant[1]]))

    def site_body_names(self, variant: tuple) -> set:
        """The names the SDK's other definitions of our macros use (_stdlib.h's `#define MB_CUR_MAX
        __mb_cur_max`, beside the one in force): written at their sites, they need what they name."""
        graph = self.graphs[variant]
        final = self.umbrella_listing(variant).final
        names = set()
        for name, sites in fragments.macro_sites(graph).items():
            if name not in self.tokens:
                continue
            for _, _, digest in sites:
                if digest != final.get(name) and digest in graph.bodies:
                    parameters, body = graph.bodies[digest]
                    names |= set(model_module.IDENTIFIER.findall(body)) - set(model_module.IDENTIFIER.findall(parameters))
        return names

    def macro_site_texts(self, variant: tuple, blocks: dict, guarded: dict) -> list:
        """Each macro's text at each of its sites, as the SDK has it there: our text where the SDK's
        definition is the one in force at the end of the umbrella (the one the probes observed),
        the SDK's own definition elsewhere; `#undef` first where the SDK undefines it first, and
        under its own `#ifndef` where the SDK has one and the definitions differ. Failures: a
        definition that names what we do not declare."""
        graph = self.graphs[variant]
        model = self.models[variant]
        final = self.umbrella_listing(variant).final
        failures = []
        for key, block in blocks.items():
            if block.kind not in fragments.MACRO_KINDS:
                continue
            differ = len({site[2] for site in block.sites}) > 1
            for file, line, digest in [site[:3] for site in block.sites]:
                text, deps = block.text, None
                if differ and digest != final.get(block.name) and not FORMS.get(block.name, {}).get('beyond_roots') \
                        and block.name not in self.__dict__.get('expansions', {}).get(variant, {}):
                    # (A form beyond roots.txt (Q9) is ours at every site: never the SDK's body.)
                    parameters, body = graph.bodies.get(digest, ('', ''))
                    text = ('#define %s%s %s' % (block.name, parameters, body)).rstrip()
                    deps = set()
                    for word in sorted(set(model_module.IDENTIFIER.findall(body)) -
                                       set(model_module.IDENTIFIER.findall(parameters)) - C_WORDS):
                        found = [(kind, word) for kind, table in (('function', model.functions),
                                                                   ('variable', model.variables),
                                                                   ('typedef', model.typedefs)) if word in table]
                        if found:
                            deps |= set(found)
                        elif ('macro-value', word) not in blocks and ('macro-symbol', word) not in blocks \
                                and ('form', word) not in blocks:
                            failures.append('macro %s at line %d of %s: the SDK\'s definition there names %s, '
                                            'which we do not declare' % (block.name, line, fragments.label(file), word))
                if FORMS.get(block.name, {}).get('family') == 'minmax':
                    site = minmax_site_text(block.name, FORMS[block.name], model_module.header_name(file),
                                            self.minmax_sites(variant[0], block.name, file), variant[1])
                    if site is None:
                        failures.append('form %s at line %d of %s: its header read alone is not the family\'s'
                                        % (block.name, line, fragments.label(file)))
                    else:
                        text = site
                if fragments.undef_site(graph, block.name, file, line):
                    text = '#undef %s\n%s' % (block.name, text)
                elif differ and guarded.get((block.name, file)):
                    text = '#ifndef %s\n%s\n#endif' % (block.name, text)
                    block.site_guarded.add((file, line))
                if text != block.text:
                    block.site_texts[(file, line)] = text
                if deps is not None:
                    block.site_deps[(file, line)] = deps
        return failures

    def minmax_sites(self, arch: str, name: str, file: str) -> dict:
        """{include: observed} for a minmax form at one SDK file: the probe read with that header
        alone, once per architecture and header (facts minmax_sites)."""
        include = site_include(model_module.header_name(file))
        seen = self.facts[arch].setdefault('minmax_sites', {})
        key = '%s %s' % (include, name)
        if include and key not in seen:
            umbrella = self.work / ('minmax-site-%s-%d.h' % (arch, len(seen)))
            umbrella.write_text('#include <%s>\n' % include, encoding='utf-8')
            values = probes.values(self.toolchain, arch, umbrella, self.work, [minmax_statement(name, FORMS[name])],
                                   self.link_flags, 'minmax-site-%s-%d' % (arch, len(seen)))
            observed = values.get('form:' + name)
            seen[key] = list(observed) if observed else None
        observed = seen.get(key)
        return {include: tuple(observed)} if observed else {}

    def feature_macros(self) -> dict:
        """{variant: {macro: value or None}}: the configuration macros the SDK's headers test, as our
        pinned configuration sets them (no -D of ours): what the generated text holds for."""
        found = {}
        for arch, language in emit.VARIANTS:
            found['%s %s' % (arch, language)] = probes.feature_values(self.toolchain, arch, language, self.work,
                                                                       FEATURE_MACROS)
        return found

    def extra_roots(self) -> set:
        """Names the macro classes and helpers reach: the variables an alias or address names, the
        function an lvalue calls, the records a member name lives in."""
        roots = {FORMS[name][key] for name in FORMS if name in self.tokens for key in ('type', 'function', 'gate', 'handle')
                 if key in FORMS[name]}
        roots |= {FORMS[name]['record'].split()[-1] for name in FORMS if name in self.tokens and 'record' in FORMS[name]}
        for arch in self.pin['architectures']:
            values = self.facts[arch]['values']
            for name, entry in self.classes.items():
                if name in self.extra_macros:
                    # Q9's macros select nothing of their own: one whose form needs a declaration
                    # nothing else selects is a report line (emit).
                    continue
                value = values.get('macro:' + name)
                if entry['kind'] in ('alias', 'pointer', 'object') and value and value[0] == 'pointer' and value[2]:
                    entry.setdefault('symbols', {})[arch] = value[2]
                    roots.add(value[2])
                elif entry['kind'] == 'call-lvalue':
                    roots.add(entry['function'])
                elif entry['kind'] == 'member':
                    roots.add(entry['record_name'])
                elif entry['kind'] == 'enum':
                    roots.add(entry['type'])
            for functions in self.facts[arch].get('log_functions', {}).values():
                roots.update(functions)
            for key, value in values.items():
                if (key.startswith('helper:') or key.startswith('form:')) and value[0] == 'pointer' and value[2]:
                    roots.add(value[2])
        return roots

    # --- 4. the selection ------------------------------------------------------------------------------------
    def settle_objects(self) -> None:
        """An object candidate stays one only when every architecture saw its value as the address
        of an exported object and a typedef names its type; any other (a null or constant object
        pointer, DISPATCH_APPLY_AUTO) leaves the classes: a pointer takes its expression form,
        computed for every candidate beforehand (expansion_targets), never a value form."""
        values = {arch: self.facts[arch]['values'] for arch in self.pin['architectures']}
        for name, entry in list(self.classes.items()):
            if entry['kind'] == 'object' and \
                    settled_kind(entry, [values[arch].get('macro:' + name) for arch in values]) != 'object':
                self.report.append('macro %s: no exported object; the expression form' % name)
                self.form_failures += self.__dict__.get('object_form_failures', {}).get(name, [])
                del self.classes[name]

    def select(self) -> None:
        self.settle_objects()
        roots = set(self.tokens) | self.extra_roots()
        for name, helper in HELPERS.items():
            roots |= set(helper.get('needs', ()))
        for name, form in FORMS.items():
            if name in self.tokens and form.get('record'):
                roots.add(form['record'].split()[-1])
            if name in self.tokens and form.get('argument'):
                roots.add(form['argument'])
        # The names the expansion forms use (each must be declared: Run.resolve_expansions).
        for forms in self.__dict__.get('expansions', {}).values():
            for _, names in forms.values():
                roots |= set(names)
        for variant, built in self.models.items():
            self.selections[variant] = model_module.select(built, roots | self.site_body_names(variant))

    # --- 5. the facts ----------------------------------------------------------------------------------------
    def layout_records(self, arch: str) -> list:
        """(model key, fact key, probe expression) of every complete record the Objective-C++
        selection emits. The fact key is the C spelling our headers use (struct eproc); the
        expression is the name the probes' Objective-C++ gives it: a nested tag's enclosing
        records' names through each level (kinfo_proc::eproc), which our headers declare too
        (emit's member typedef)."""
        built = self.models[(arch, 'objc')]
        selection = self.selections[(arch, 'objc')]
        result = []
        for key in sorted(selection.records):
            record = built.records[key]
            if not record.complete:
                continue
            spelled = '%s %s' % (record.tag, record.name) if record.name else typedef_for(built, selection, record)
            if not spelled:
                continue
            expression = spelled if record.enclosing is None else cxx_record_name(record, built, selection)
            if not expression:
                self.report.append('record %s on %s: nested in a record that no name reaches' % (spelled, arch))
                continue
            result.append((key, spelled, expression))
        return result

    def records_without_layout(self) -> list:
        """Every record the selection emits whose size an architecture did not observe."""
        missing = []
        for arch in self.pin['architectures']:
            built = self.models[(arch, 'objc')]
            selection = self.selections[(arch, 'objc')]
            values = self.facts[arch]['values']
            keys = []
            for key in sorted(selection.records):
                record = built.records[key]
                if record.complete:
                    keys.append('%s %s' % (record.tag, record.name) if record.name else typedef_for(built, selection, record))
            missing.extend('%s on %s' % (key, arch) for key in layout_missing([key for key in keys if key], values))
        return sorted(missing)

    def fact_statements(self, arch: str) -> list:
        """Sizes, alignments, offsets, enumerator values and static constants of the Objective-C++
        selection (a superset of the C++ one's types)."""
        built = self.models[(arch, 'objc')]
        selection = self.selections[(arch, 'objc')]
        statements = []
        for key, spelled, expression in self.layout_records(arch):
            record = built.records[key]
            statements.append('stxmac_u("size:%s", sizeof(%s), 0);' % (spelled, expression))
            statements.append('stxmac_u("align:%s", alignof(%s), 0);' % (spelled, expression))
            for path in deep_paths(record, '', built):
                statements.append('stxmac_u("offset:%s:%s", __builtin_offsetof(%s, %s), 0);'
                                  % (spelled, path, expression, path))
                statements.append('stxmac_u("fieldsize:%s:%s", sizeof(((%s *)0)->%s), 0);'
                                  % (spelled, path, expression, path))
        for name in sorted(selection.typedefs):
            statements.append('stxmac_u("size:%s", sizeof(%s), 0);' % (name, name))
            statements.append('stxmac_u("align:%s", alignof(%s), 0);' % (name, name))
        for enumerator in self.fact_enumerators(arch):
            statements.append('stxmac_u("enum:%s", (__UINT64_TYPE__)(%s), (__INT64_TYPE__)(%s) < 0);'
                              % (enumerator, enumerator, enumerator))
        for name in sorted(selection.variables):
            variable = built.variables[name]
            if variable['storage'] == 'static':
                if 'float' in variable['type'] or 'double' in variable['type'] or 'CGFloat' in variable['type']:
                    statements.append('stxmac_f("static:%s", (double)(%s));' % (name, name))
                else:
                    statements.append('stxmac_u("static:%s", (__UINT64_TYPE__)(%s), (%s) < 0);' % (name, name, name))
        return statements

    def fact_enumerators(self, arch: str) -> list:
        """The enumerators whose values the facts program reads: those of every enum any variant of
        the architecture selects. Objective-C's NS_OPTIONS names its enumerators in the named enum,
        Objective-C++'s in an anonymous one beside a typedef; a variant whose selection holds only
        the first still writes them, so their values are observed (in Objective-C++, where every
        one of them is declared)."""
        built = self.models[(arch, 'objc')]
        found = set()
        for language in emit.LANGUAGES:
            variant = (arch, language)
            if variant not in self.selections:
                continue
            model_ = self.models[variant]
            for key in self.selections[variant].enums:
                enum = model_.enums.get(key)
                if enum is None or enum['scoped']:
                    continue
                found.update(name for name in enum['enumerators'] if name in built.enumerators)
        return sorted(found)

    def form_statements(self) -> list:
        statements = []
        for name, form in sorted(FORMS.items()):
            if not self.wants_form(name):
                continue
            if form['family'] == 'minmax':
                statements.append(minmax_statement(name, form))
            elif form['family'] == 'null':
                statements.append('stxmac_u("form:%s", (__UINT64_TYPE__)(((const void *)(%s) == 0) | (sizeof(%s) << 1) | '
                                  '((__UINT64_TYPE__)__is_same(__typeof__(%s), decltype(nullptr)) << 8)), 0);'
                                  % (name, name, name, name))
            elif form['family'] in ('bits', 'predicate'):
                statements.append(
                    '{ static unsigned short t[65536]; for (unsigned int x = 0; x < 65536; ++x) { %s v = (%s)x; '
                    't[x] = (unsigned short)(%s(v)); } stxmac_b("form:%s", t, sizeof t); }'
                    % (form['argument'], form['argument'], name, name))
            elif form['family'] == 'bitset':
                statements.append(bitset_statement(name, form))
            elif form['family'] == 'shift':
                statements.append(shift_statement(name, form))
            elif form['family'] == 'cleanup' and form['close'] in self.tokens:
                names = cleanup_names(self.models[('arm64', 'objc')], form)
                if names:
                    statements.append(cleanup_statement(name, form, names))
                else:
                    self.report.append('form %s: the handler record has another shape' % name)
            elif form['family'] == 'classify':
                statements.append(
                    '{ static const __UINT64_TYPE__ s[] = { %s }; unsigned char t[sizeof s / sizeof s[0]]; '
                    'for (unsigned int i = 0; i < sizeof t; ++i) { double v; memcpy(&v, &s[i], sizeof v); '
                    't[i] = (%s(v)) ? 1 : 0; } stxmac_b("form:%s", t, sizeof t); }'
                    % (', '.join('0x%xULL' % sample for sample in CLASSIFY_SAMPLES), name, name))
            elif form['family'] == 'filler':
                count = len(form['arguments'])
                for position in range(count):
                    arguments = []
                    for index, spelling in enumerate(form['arguments']):
                        sentinel = (0x5a + position) if index == position else 0
                        arguments.append('(%s)(__UINTPTR_TYPE__)%d' % (spelling, sentinel))
                    statements.append('{ %s k; memset(&k, 0, sizeof k); %s(&k, %s); stxmac_b("form:%s:%d", &k, sizeof k); }'
                                      % (form['record'], name, ', '.join(arguments), name, position))
        return statements

    def observe(self) -> None:
        for arch in self.pin['architectures']:
            statements = self.trial_statements(arch, 'facts', self.fact_statements(arch) + self.macro_statements() +
                                               self.form_statements())
            self.fact_lines[arch] = statements
            values = probes.values(self.toolchain, arch, self.umbrella, self.work, statements, self.link_flags)
            facts = {'values': values}
            selection = self.selections[(arch, 'objc')]
            built = self.models[(arch, 'objc')]
            names = sorted(name for name in selection.functions if not built.functions[name]['inline'])
            names += sorted(name for name in selection.variables if built.variables[name]['storage'] == 'extern')
            # A name the SDK marks unavailable (or that is not addressable) cannot be referenced.
            referable = probes.trial(self.toolchain, arch, 'objc', self.umbrella, self.work, 'refs-' + arch,
                                     {name: 'static const void *stxmac_ref_%s = (const void *)&%s;' % (name, name)
                                      for name in names})
            for name in sorted(set(names) - set(referable)):
                self.report.append('symbol %s on %s: not referable' % (name, arch))
            names = sorted(referable)
            inline = sorted('_' + name for name in selection.functions if built.functions[name]['inline'])
            classes = sorted(probes.trial(self.toolchain, arch, 'objc', self.umbrella, self.work, 'classes-' + arch,
                                          {name: 'const void *stxmac_cl_%s(void) { return (__bridge const void *)[%s class]; }'
                                           % (name, name) for name in selection.classes}))
            # Our sources' names that libSystem exports as C symbols, whether or not an SDK header
            # declares them: the private interfaces compiler-rt declares itself (__munmap,
            # malloc_zones, dyld_shared_cache_iterate_text) and the plain spelling beside a header's
            # decorated one (realpath beside realpath$DARWIN_EXTSN), so a link of those sources
            # finds each in the table.
            exported = probes.tbd_exports(probes.sdk_stub_reader(self.toolchain.sdk), arch)
            raw = sorted(set(RUNTIME_SYMBOLS + (RUNTIME_SYMBOLS_X86_64 if arch == 'x86_64' else []) + inline +
                             ['_OBJC_METACLASS_$_' + name for name in classes] +
                             exported_roots(self.tokens, exported)))
            observed = probes.symbols(self.toolchain, arch, self.umbrella, self.work, names, raw, classes,
                                      self.link_flags)
            facts['spellings'] = observed['spellings']
            facts['weak'] = observed['weak']
            facts['install'] = observed['install']
            facts['libraries'] = observed['libraries']
            facts['exported'] = {symbol for symbol in inline if symbol in observed['install']}
            facts['canonical'] = self.canonical_types(arch)
            facts['encodings'] = probes.objc_methods(self.toolchain, arch, self.umbrella, self.work,
                                                     self.objc_queries(arch), self.link_flags)
            facts['declared'] = self.declared_symbols(arch)
            facts['log_functions'] = self.facts[arch].get('log_functions', {})
            facts['logging'] = self.observe_logging(arch)
            self.facts[arch] = facts

    def logging_forms(self) -> list:
        return [(name, form) for name, form in sorted(FORMS.items())
                if name in self.tokens and form['family'] in ('oslog', 'signpost')]

    def observe_logging(self, arch: str) -> dict:
        """Per oslog form: the symbols its expansion calls, what definitions of ours of the gate and the
        logging function record when it runs, and the section its format string is placed in."""
        built = self.models[(arch, 'objc')]
        listed = self.facts[arch].get('log_functions', {})
        result = {}
        usable = []
        for name, form in self.logging_forms():
            if name not in listed:
                continue
            form = dict(form, gate=listed[name][0], function=listed[name][1])
            if form['gate'] not in built.functions or form['function'] not in built.functions or \
                    form['handle'] not in built.variables:
                self.report.append('form %s on %s: the SDK declares no %s, %s or %s'
                                   % (name, arch, form['gate'], form['function'], form['handle']))
                continue
            usable.append((name, form))
        for name, form in usable:
            if form['family'] == 'signpost':
                fact = self.observe_signpost(arch, name, form, built)
                if fact is not None:
                    result[name] = fact
                continue
            gate = parameter_spellings(built.functions[form['gate']]['type'])
            impl = parameter_spellings(built.functions[form['function']]['type'])
            definitions = [recorder_definition(form['gate'], built.functions[form['gate']]['type'], 'gate'),
                           recorder_definition(form['function'], built.functions[form['function']]['type'], 'impl')]
            roles = log_roles(gate[1], impl[1])
            if not roles:
                self.report.append('form %s on %s: %s has another shape' % (name, arch, form['function']))
                continue
            sample = '%s, %s' % LOG_SAMPLE
            statements = [
                '%s(%s, %s);' % (name, form['log'], sample),
                'stxmac_u("gate_calls", stxmac_gate_calls, 0); stxmac_u("impl_calls", stxmac_impl_calls, 0);',
                'for (int i = 0; i < 2; ++i) { char k[16]; snprintf(k, sizeof k, "gate:%d", i); '
                'stxmac_u(k, stxmac_gate_words[i], 0); }',
                'for (int i = 0; i < 6; ++i) { char k[16]; snprintf(k, sizeof k, "impl:%d", i); '
                'stxmac_u(k, stxmac_impl_words[i], 0); }',
                '{ const void *h = (const void *)&%s; __UINT64_TYPE__ w = 0; memcpy(&w, &h, sizeof h); '
                'stxmac_u("handle", w, 0); }' % form['handle'],
                '{ __auto_type l = %s; __UINT64_TYPE__ w = 0; memcpy(&w, &l, sizeof l); stxmac_u("log", w, 0); }'
                % form['log'],
                '{ const char *f = (const char *)(__UINTPTR_TYPE__)stxmac_impl_words[%d]; '
                'stxmac_s("format", f, strlen(f) + 1); }' % roles['format'],
                'stxmac_b("buffer", (const void *)(__UINTPTR_TYPE__)stxmac_impl_words[%d], '
                '(__SIZE_TYPE__)(unsigned int)stxmac_impl_words[%d]);' % (roles['buffer'], roles['size']),
                '{ unsigned char b[__builtin_os_log_format_buffer_size(%s)]; __builtin_os_log_format(b, %s); '
                'stxmac_b("expected", b, sizeof b); }' % (sample, sample),
            ]
            values = probes.recorder_values(self.toolchain, arch, self.umbrella, self.work, definitions, statements,
                                            self.link_flags, 'log-' + name)
            observed = {'gate_calls': values.get('gate_calls', ('', 0))[1],
                        'impl_calls': values.get('impl_calls', ('', 0))[1],
                        'gate': [values.get('gate:%d' % index, ('', None))[1] for index in range(2)],
                        'impl': [values.get('impl:%d' % index, ('', None))[1] for index in range(6)],
                        'handle': values.get('handle', ('', None))[1], 'log': values.get('log', ('', None))[1],
                        'format': values.get('format', ('', b''))[1], 'buffer': values.get('buffer', ('', b''))[1],
                        'expected': values.get('expected', ('', b''))[1]}
            level = log_verdict(observed, roles)
            if level is None:
                self.report.append('form %s on %s: the recorded arguments are not the family\'s' % (name, arch))
                continue
            section = probes.literal_section(self.toolchain, arch, self.umbrella, self.work,
                                             '%s(%s, "%s");' % (name, form['log'], LOG_SECTION_SAMPLE),
                                             LOG_SECTION_SAMPLE.encode('ascii') + b'\0', 'log-section-' + name)
            if section is None:
                self.report.append('form %s on %s: no section holds the format' % (name, arch))
                continue
            result[name] = {'level': level, 'roles': roles, 'gate': form['gate'], 'function': form['function'],
                            'section': '%s,%s%s' % (section[0], section[1],
                                                    ',cstring_literals' if section[2] == 'S_CSTRING_LITERALS' else '')}
        return result

    def observe_signpost(self, arch: str, name: str, form: dict, built):
        """One signpost form's facts (signpost_roles, signpost_verdict and the two sections), from
        definitions of ours of its gate and emitting function; None, with a report line, otherwise."""
        gate = parameter_spellings(built.functions[form['gate']]['type'])
        impl = parameter_spellings(built.functions[form['function']]['type'])
        if len(gate[1]) != 1 or len(impl[1]) != 8:
            self.report.append('form %s on %s: %s has another shape' % (name, arch, form['function']))
            return None
        definitions = [recorder_definition(form['gate'], built.functions[form['gate']]['type'], 'gate'),
                       recorder_definition(form['function'], built.functions[form['function']]['type'], 'impl')]
        sample_name, sample_format, sample_argument = SIGNPOST_SAMPLE
        identifier = emit.int_literal(SIGNPOST_ID)
        buffers = [index for index, spelling in enumerate(impl[1])
                   if spelling.replace(' ', '').endswith('*')
                   and spelling.replace(' ', '') not in ('void*', 'constchar*', 'char*') and spelling != gate[1][0]]
        texts = [index for index, spelling in enumerate(impl[1]) if spelling.replace(' ', '') in ('constchar*', 'char*')]
        if len(buffers) != 1:
            self.report.append('form %s on %s: %s has another shape' % (name, arch, form['function']))
            return None
        size = '__builtin_os_log_format_buffer_size(%s, %s)' % (sample_format, sample_argument)
        statements = [
            signpost_listing_body(name, form),
            'stxmac_u("gate_calls", stxmac_gate_calls, 0); stxmac_u("impl_calls", stxmac_impl_calls, 0);',
            'stxmac_u("gate:0", stxmac_gate_words[0], 0);',
            'for (int i = 0; i < 8; ++i) { char k[16]; snprintf(k, sizeof k, "impl:%d", i); '
            'stxmac_u(k, stxmac_impl_words[i], 0); }',
            'stxmac_b("buffer", (const void *)(__UINTPTR_TYPE__)stxmac_impl_words[%d], %s);' % (buffers[0], size),
        ] + ['{ const char *t = (const char *)(__UINTPTR_TYPE__)stxmac_impl_words[%d]; '
             'stxmac_s("text:%d", t, strlen(t) + 1); }' % (index, index) for index in texts] + [
            '{ const void *h = (const void *)&%s; __UINT64_TYPE__ w = 0; memcpy(&w, &h, sizeof h); '
            'stxmac_u("handle", w, 0); }' % form['handle'],
            '{ __auto_type l = %s; __UINT64_TYPE__ w = 0; memcpy(&w, &l, sizeof l); stxmac_u("log", w, 0); }'
            % form['log'],
            '{ unsigned char b[%s]; __builtin_os_log_format(b, %s, %s); stxmac_b("expected", b, sizeof b); }'
            % (size, sample_format, sample_argument),
            'stxmac_u("null", (__UINT64_TYPE__)OS_SIGNPOST_ID_NULL, 0); '
            'stxmac_u("invalid", (__UINT64_TYPE__)OS_SIGNPOST_ID_INVALID, 0);',
            '%s(%s, OS_SIGNPOST_ID_NULL, %s); %s(%s, OS_SIGNPOST_ID_INVALID, %s);'
            % (name, form['log'], sample_name, name, form['log'], sample_name),
            'stxmac_u("guard_gate_calls", stxmac_gate_calls, 0); stxmac_u("guard_impl_calls", stxmac_impl_calls, 0);',
        ]
        values = probes.recorder_values(self.toolchain, arch, self.umbrella, self.work, definitions, statements,
                                        self.link_flags, 'signpost-' + name)
        value = lambda key, empty=None: values.get(key, ('', empty))[1]
        observed = {'gate_calls': value('gate_calls', 0), 'impl_calls': value('impl_calls', 0),
                    'gate': [value('gate:0')], 'impl': [value('impl:%d' % index) for index in range(8)],
                    'texts': {index: value('text:%d' % index, b'') for index in texts},
                    'handle': value('handle'), 'log': value('log'), 'buffer': value('buffer', b''),
                    'expected': value('expected', b''), 'null': value('null'), 'invalid': value('invalid'),
                    'guard_gate_calls': value('guard_gate_calls'), 'guard_impl_calls': value('guard_impl_calls')}
        roles = signpost_roles(gate[1], impl[1], observed)
        kind = signpost_verdict(observed, roles)
        if kind is None:
            self.report.append('form %s on %s: the recorded arguments are not the family\'s' % (name, arch))
            return None
        sections = {}
        for key, body in (('name_section', '%s(%s, %s, "%s");' % (name, form['log'], identifier, LOG_SECTION_SAMPLE)),
                          ('section', '%s(%s, %s, "%s", "%s");' % (name, form['log'], identifier,
                                                                    SIGNPOST_SECTION_NAME, LOG_SECTION_SAMPLE))):
            section = probes.literal_section(self.toolchain, arch, self.umbrella, self.work, body,
                                             LOG_SECTION_SAMPLE.encode('ascii') + b'\0',
                                             'signpost-%s-%s' % (key.replace('_', '-'), name))
            if section is None:
                self.report.append('form %s on %s: no section holds the %s' % (name, arch, key.replace('_', ' ')))
                return None
            sections[key] = '%s,%s%s' % (section[0], section[1],
                                          ',cstring_literals' if section[2] == 'S_CSTRING_LITERALS' else '')
        return dict(sections, family='signpost', roles=roles, type=kind, null=observed['null'],
                    invalid=observed['invalid'], gate=form['gate'], function=form['function'])

    def declared_symbols(self, arch: str) -> dict:
        """{form name: the symbol its probe declaration got} for the label and linkage forms used."""
        asked = [(name, form) for name, form in sorted(FORMS.items())
                 if name in self.tokens and form['family'] in ('label', 'linkage')]
        candidates = {}
        for index, (name, form) in enumerate(asked):
            function = PROBE_FUNCTION % index
            if form['family'] == 'label':
                candidates[name] = 'extern "C" void %s(void) %s(%s);' % (function, name, function)
            else:
                # C++ linkage, unless the pair opens C linkage; the table's reference names the symbol.
                candidates[name] = '%s void %s(void); %s' % (name, function, form['close'])
        kept = probes.trial(self.toolchain, arch, 'objc', self.umbrella, self.work, 'declared-' + arch, candidates) \
            if candidates else {}
        for name in sorted(set(candidates) - set(kept)):
            self.report.append('form %s on %s: its probe declaration does not compile' % (name, arch))
        chosen = [(candidates[name], PROBE_FUNCTION % index) for index, (name, _) in enumerate(asked) if name in kept]
        names = [name for name, _ in asked if name in kept]
        if not chosen:
            return {}
        observed = probes.declared_symbols(self.toolchain, arch, self.umbrella, self.work, chosen, 'declared')
        return dict(zip(names, observed))

    def canonical_types(self, arch: str) -> dict:
        built = self.models[(arch, 'objc')]
        selection = self.selections[(arch, 'objc')]
        spellings = set()
        for key in selection.enums:
            fixed = built.enums[key]['fixed']
            if fixed:
                spellings.add(fixed)
        for name in selection.variables:
            if built.variables[name]['storage'] == 'static':
                spellings.add(built.variables[name]['type'])
        lines = {'%04d' % index: '__typeof__(%s) *stxmac_ct_%04d;' % (spelling, index)
                 for index, spelling in enumerate(sorted(spellings))}
        types = probes.declared_types(self.toolchain, arch, 'objc', self.umbrella, self.work, 'ct', lines) if lines else {}
        result = {}
        for index, spelling in enumerate(sorted(spellings)):
            _, canonical = types.get('%04d' % index, ('', spelling + ' *'))
            result[spelling] = model_module.clean_type(canonical).rstrip('*').strip()
        return result

    def objc_queries(self, arch: str) -> list:
        built = self.models[(arch, 'objc')]
        selection = self.selections[(arch, 'objc')]
        queries = set()
        for (kind, owner), members in selection.members.items():
            if kind == 'category':
                owner_name, protocol = built.categories[owner]['class'], False
            else:
                owner_name, protocol = owner, kind == 'protocol'
            for member in members:
                if 'selector' in member:
                    queries.add((owner_name, protocol, member['instance'], member['selector']))
                else:
                    instance = 'class' not in member['flags']
                    getter = member['getter'] or member['name']
                    queries.add((owner_name, protocol, instance, getter))
        return sorted(queries)

    # --- 6. the forms ------------------------------------------------------------------------------------------
    def forms(self, arch: str, language: str) -> dict:
        values = self.facts[arch]['values']
        out = {}
        for name, (text, _) in sorted(self.__dict__.get('expansions', {}).get((arch, language), {}).items()):
            if self.classes.get(name, {}).get('kind') == 'object':
                continue  # an exported object, written as its address (emit)
            out[name] = {'text': text, 'domain': model_module.domain_of(self.macro_info[name]['file'])
                         if name in self.macro_info else 'system'}
        for name, form in sorted(FORMS.items()):
            if not self.wants_form(name):
                continue
            if form['family'] in ('minmax', 'null'):
                observed = values.get('form:' + name)
                text = (minmax_text if form['family'] == 'minmax' else null_text)(name, form, observed, language)
                if text is None:
                    self.report.append('form %s on %s: %s' % (name, arch, 'not observed' if observed is None else
                                                              'the observed behaviour is not the family\'s'))
                    continue
                out[name] = {'text': text, 'domain': 'system'}
            elif form['family'] in ('bits', 'predicate'):
                table = values.get('form:' + name)
                if table is None:
                    self.report.append('form %s on %s: not observed' % (name, arch))
                    continue
                outputs = [int.from_bytes(table[1][index:index + 2], 'little') for index in range(0, len(table[1]), 2)]
                solved = solve_field_function(outputs)
                if solved is None:
                    self.report.append('form %s on %s: no shift-and-mask form fits' % (name, arch))
                    continue
                out[name] = {'text': field_form_text(name, form['argument'], solved), 'domain': 'system'}
            elif form['family'] in ('bitset', 'classify'):
                observed = values.get('form:' + name)
                if observed is None:
                    self.report.append('form %s on %s: not observed' % (name, arch))
                    continue
                bitset = form['family'] == 'bitset'
                text = bitset_text(name, form, observed[1]) if bitset else classify_text(name, form, observed[1])
                if not text:
                    self.report.append('form %s on %s: the observed behaviour is not the family\'s' % (name, arch))
                    continue
                out[name] = {'text': text, 'domain': 'system',
                             'deps': {('record', form['record'])} if bitset else set()}
            elif form['family'] == 'filler':
                text = self.filler_text(name, form, arch)
                if text:
                    out[name] = {'text': text, 'domain': 'system'}
            elif form['family'] == 'initializer':
                text = self.initializer_text(name, form, arch)
                if text:
                    out[name] = {'text': text, 'domain': 'system', 'deps': {('typedef', form['type'])}}
            elif form['family'] == 'field':
                observed = values.get('form:' + name)
                if observed is None:
                    continue
                offset = 8 * (observed[1] - 1)
                record = self.models[(arch, language)].records.get(form['record'])
                paths = [path for path in (field_paths(record, '') if record else ())
                         if values.get('offset:%s:%s' % (form['record'], path), ('', -1))[1] == offset]
                if len(paths) != 1:
                    self.report.append('form %s on %s: %d fields at offset %d' % (name, arch, len(paths), offset))
                    continue
                out[name] = {'text': '#define %s(state) ((state).%s)' % (name, paths[0]), 'domain': 'system',
                             'deps': {('record', form['record'])}}
            elif form['family'] == 'call':
                if form['function'] not in self.models[(arch, language)].functions:
                    self.report.append('form %s on %s: the SDK declares no %s' % (name, arch, form['function']))
                    continue
                head = '%s(%s)' % (name, ', '.join(form['parameters'])) if form['parameters'] else name
                out[name] = {'text': '#define %s ((%s)%s(%s))' % (
                    head, form['result'], form['function'], ', '.join('(%s)' % item for item in form['parameters'])),
                    'domain': 'system', 'deps': {('function', form['function'])}}
            elif form['family'] in ('label', 'linkage'):
                index = [item for item in sorted(FORMS) if item in self.tokens and
                         FORMS[item]['family'] in ('label', 'linkage')].index(name)
                symbol = self.facts[arch].get('declared', {}).get(name)
                if symbol is None:
                    self.report.append('form %s on %s: not observed' % (name, arch))
                    continue
                suffix = label_suffix(symbol, PROBE_FUNCTION % index)
                if form['family'] == 'label' and suffix is not None:
                    out[name] = {'text': label_text(name, suffix), 'domain': 'system'}
                elif form['family'] == 'linkage' and suffix == '':
                    out[name] = {'text': linkage_text(name, form['close']), 'domain': 'system'}
                else:
                    self.report.append('form %s on %s: symbol %s is not the family\'s' % (name, arch, symbol))
            elif form['family'] == 'shift':
                observed = values.get('form:' + name)
                text = shift_text(name, form, observed[1]) if observed else None
                if text is None:
                    self.report.append('form %s on %s: the observed words are not one shift' % (name, arch))
                    continue
                out[name] = {'text': text, 'domain': 'system'}
            elif form['family'] == 'oslog':
                observed = self.facts[arch].get('logging', {}).get(name)
                built = self.models[(arch, language)]
                if observed is None:
                    continue
                form = dict(form, gate=observed['gate'], function=observed['function'])
                if form['gate'] not in built.functions or form['function'] not in built.functions:
                    continue
                text = log_text(name, form, parameter_spellings(built.functions[form['gate']]['type']),
                                parameter_spellings(built.functions[form['function']]['type']), observed['roles'],
                                observed['level'], observed['section'])
                out[name] = {'text': text, 'domain': 'system',
                             'deps': {('function', form['gate']), ('function', form['function']),
                                      ('variable', form['handle'])}}
            elif form['family'] == 'signpost':
                observed = self.facts[arch].get('logging', {}).get(name)
                built = self.models[(arch, language)]
                if observed is None:
                    continue
                form = dict(form, gate=observed['gate'], function=observed['function'])
                if form['gate'] not in built.functions or form['function'] not in built.functions:
                    continue
                text = signpost_text(name, form, parameter_spellings(built.functions[form['gate']]['type']),
                                     parameter_spellings(built.functions[form['function']]['type']), observed)
                out[name] = {'text': text, 'domain': 'system',
                             'deps': {('function', form['gate']), ('function', form['function']),
                                      ('variable', form['handle'])}}
            elif form['family'] == 'cleanup':
                observed = values.get('form:' + name)
                built = self.models[(arch, language)]
                names = cleanup_names(built, form)
                if not observed or observed[1] != CLEANUP_ALL or not names or form['function'] not in built.functions:
                    self.report.append('form %s on %s: the observed push and pop are not the family\'s (%s)'
                                       % (name, arch, observed[1] if observed else 'not observed'))
                    continue
                thread = parameter_spellings(built.functions[form['function']]['type'])[0]
                out[name] = {'text': cleanup_text(name, form, names, thread), 'domain': 'system',
                             'deps': {('record', form['record']), ('record', names['holder']),
                                      ('function', form['function'])}}
            elif form['family'] == 'lvalue0':
                value = values.get('form:' + name)
                if value and value[0] == 'pointer' and value[2]:
                    out[name] = {'text': '#define %s() %s' % (name, value[2]), 'domain': 'system',
                                 'deps': {('variable', value[2])}}
        return out

    def initializer_text(self, name: str, form: dict, arch: str) -> str:
        """An initializer from the observed bytes: every record of the family holds one leading
        integer (its signature) and zeros."""
        observed = self.facts[arch]['values'].get('form:' + name)
        if observed is None:
            return ''
        if any(observed[1][8:]):
            self.report.append('form %s on %s: more than a leading integer' % (name, arch))
            return ''
        return '#define %s { %s, { 0 } }' % (name, emit.int_literal(int.from_bytes(observed[1][:8], 'little'), 'long'))

    def filler_text(self, name: str, form: dict, arch: str) -> str:
        values = self.facts[arch]['values']
        record_key = form['record']
        built = self.models[(arch, 'objc')]
        record = built.records.get(record_key)
        if record is None:
            return ''
        offsets = {path: values['offset:%s:%s' % (record_key, path)][1]
                   for path in field_paths(record, '') if ('offset:%s:%s' % (record_key, path)) in values}
        assignments = []
        for position in range(len(form['arguments'])):
            observed = values.get('form:%s:%d' % (name, position))
            if observed is None:
                return ''
            data = observed[1]
            nonzero = [index for index, byte in enumerate(data) if byte]
            if not nonzero:
                self.report.append('form %s on %s: argument %d reaches no field' % (name, arch, position))
                return ''
            field = None
            for path, offset in sorted(offsets.items(), key=lambda item: item[1]):
                if offset == nonzero[0]:
                    field = path
            if field is None:
                self.report.append('form %s on %s: argument %d lands at an offset no field starts' % (name, arch, position))
                return ''
            assignments.append((field, position))
        parameters = ', '.join(['stxmac_p'] + ['stxmac_a%d' % index for index in range(len(form['arguments']))])
        body = ' '.join('(*stxmac_q).%s = (stxmac_a%d);' % (field, position) for field, position in assignments)
        return '#define %s(%s) do { %s *stxmac_q = (stxmac_p); %s } while (0)' % (name, parameters, record_key, body)

    # --- 7. the outputs ------------------------------------------------------------------------------------------
    def member_paths(self, arch: str) -> None:
        """A member-name macro's path: the field path with the observed offset and size."""
        values = self.facts[arch]['values']
        built = self.models[(arch, 'objc')]
        for name, entry in self.classes.items():
            if entry['kind'] != 'member':
                continue
            offset = values.get('member:' + name)
            size = values.get('membersize:' + name)
            record = built.records.get(entry['record'])
            if offset is None or size is None or record is None:
                continue
            # A field alias (`#define cr_gid cr_groups[0]`, `#define ifr_addr ifr_ifru.ifru_addr`):
            # its path is the SDK's own designator, when it designates a member of the record.
            parameters_body = self.sdk_macro_body(name)
            alias = field_alias(parameters_body, record, built)
            if alias:
                entry.setdefault('paths', {})[arch] = alias
                continue
            matches = []
            for path in deep_paths(record, '', built):
                if '.' not in path:
                    continue
                key_offset = values.get('offset:%s:%s' % (entry['record'], path))
                key_size = values.get('fieldsize:%s:%s' % (entry['record'], path))
                if key_offset and key_size and key_offset[1] == offset[1] and key_size[1] == size[1]:
                    matches.append(path)
            # Members that share offset and size (a union's): the one whose name ends as the macro's does.
            if len(matches) > 1:
                suffix = name.split('_', 1)[-1]
                matches = [path for path in matches if path.rsplit('.', 1)[-1].endswith(suffix)]
            if len(matches) == 1:
                entry.setdefault('paths', {})[arch] = matches[0]
            else:
                self.report.append('macro %s on %s: %d member paths fit' % (name, arch, len(matches)))

    def emit(self, out: pathlib.Path) -> dict:
        variant_blocks = {}
        gaps = set()
        for arch in self.pin['architectures']:
            self.member_paths(arch)
        for arch, language in emit.VARIANTS:
            facts = dict(self.facts[arch])
            facts['macros'] = {}
            for name, entry in self.classes.items():
                item = dict(entry)
                if item['kind'] in ('alias',):
                    symbol = item.get('symbols', {}).get(arch)
                    if not symbol:
                        self.report.append('macro %s on %s: an lvalue no exported symbol names' % (name, arch))
                        continue
                    item['symbol'] = symbol
                if item['kind'] == 'member':
                    path = item.get('paths', {}).get(arch)
                    if not path:
                        continue
                    item['path'] = path
                facts['macros'][name] = item
            graph = self.graphs[(arch, language)]
            sites = fragments.macro_sites(graph)
            for name in sorted(set(facts['macros']) & self.extra_macros):
                if differing_sites(name, sites):
                    gaps.add('macro %s on %s %s: the SDK defines it differently at its sites; not written beyond '
                             'roots.txt' % (name, arch, language))
                    del facts['macros'][name]
            emitter = emit.Emitter(self.models[(arch, language)], self.selections[(arch, language)], facts, arch,
                                   language, self.helper_table(arch, language), self.forms(arch, language), sites)
            emitter.build()
            gaps.update('%s (%s %s)' % (line, arch, language)
                        for line in drop_unready_macros(emitter.blocks, self.extra_macros))
            self.resolve_expansions((arch, language), emitter.blocks, sites)
            variant_blocks[(arch, language)] = emitter.blocks
            gaps.update(emitter.gaps)
        self.report.extend(sorted(gaps))
        self.form_failures += self.unformed_macros(variant_blocks)
        self.form_failures += self.unwritten_macros(variant_blocks)
        self.form_failures += self.value_form_failures(variant_blocks)
        self.guarded = {}
        site_failures = set()
        for variant, blocks in variant_blocks.items():
            self.guarded[variant] = self.macro_guards(variant, blocks)
            site_failures |= {'%s (%s %s)' % (line, variant[0], variant[1])
                              for line in self.macro_site_texts(variant, blocks, self.guarded[variant])}
        self.variant_blocks = variant_blocks
        files, placed, keep = fragments.render(self.graphs, variant_blocks)
        self.placed, self.keep = placed, keep
        self.report.extend('written once per condition: %s' % line for line in fragments.condition_splits(placed))
        self.fragment_failures = sorted(site_failures) + self.fragment_guards(variant_blocks, placed)
        self.fragment_failures += fragments.guard_failures(files, self.graphs)
        self.fragment_failures += fragments.empty_body_failures(self.graphs, placed, variant_blocks)
        languages = self.header_languages()
        files['include/stxmac/system.h'] = umbrella_header('STXMAC_SYSTEM_H', 'system', self.domain_headers('system'),
                                                           languages, [])
        files['include/stxmac/frameworks.h'] = umbrella_header('STXMAC_FRAMEWORKS_H', 'frameworks',
                                                               self.domain_headers('frameworks'), languages,
                                                               ['stxmac/system.h'])
        for header in self.headers:
            wrapper = fragments.wrapper_text(header, self.graphs, keep)
            files['include/' + header] = assert_text(wrapper) if header == 'assert.h' else wrapper
        self.features = self.feature_macros()
        files['README.md'] = readme_text(self.features, self.pin, self.census_document)
        files['install_names.json'] = json.dumps(self.install_table(), indent=1, sort_keys=True) + '\n'
        for framework, path in sorted(self.install_table()['frameworks'].items()):
            files['frameworks/%s.framework/INSTALL_NAME' % framework] = path + '\n'
        files['check/layout_check.mm'] = self.layout_check()
        # The same layout, read as C and as Objective-C (Q1): the types each language declares.
        files['check/layout_check.c'] = self.layout_check('c')
        files['check/layout_check.m'] = self.layout_check('objc-c')
        files['check/layout_check.cpp'] = self.layout_check('plain')
        files['check/facts_check.mm'] = self.facts_check()
        files['facts.json'] = json.dumps(self.facts_document(), indent=1, sort_keys=True) + '\n'
        files['generated_report.txt'] = '\n'.join(['# tools/macos_api/generate.py: what was asked for and not emitted.']
                                                  + sorted(set(self.report))) + '\n'
        for path, text in files.items():
            if path.startswith('include/') or path.startswith('check/'):
                emit.check_text(text)
        return files

    def resolve_expansions(self, variant: tuple, blocks: dict, sites: Optional[dict] = None) -> None:
        """Each expansion form's names, reached: the block of each becomes a dependency. An SDK
        macro a form leaves that no block writes is written as a support macro in the same form
        (expansion.resolve_with_support). A target that names a non-macro we do not declare fails
        the run; such a support macro is left out."""
        import expansion
        keys = expansion.block_keys(blocks)
        words = expansion.declared_words(blocks)
        listing = self.umbrella_listing(variant)

        def definition(name: str):
            digest = listing.final.get(name)
            return None if digest is None else listing.bodies.get(digest)
        expander = expansion.Expander(definition, lambda name: name in keys, lambda prefix, suffix: [],
                                      expansion.language_words(variant[1]))
        added: dict = {}
        for name, (_, names) in sorted(self.__dict__.get('expansions', {}).get(variant, {}).items()):
            block = blocks.get(('form', name))
            if block is None:
                continue
            deps, missing = expansion.resolve_with_support([item for item in names if item != name], keys, words,
                                                           expander, added)
            if missing and (name in self.expansion_support or name not in self.tokens):
                self.report.append('macro %s on %s %s: %s naming %s, which we do not declare; left out'
                                   % (name, variant[0], variant[1], 'a support macro' if name in self.expansion_support
                                      else 'beyond the roots, its SDK definition', ', '.join(missing)))
                del blocks[('form', name)]
                continue
            if missing:
                self.form_failures.append('macro %s on %s %s: its expansion form names %s, which we do not declare'
                                          % (name, variant[0], variant[1], ', '.join(missing)))
            block.deps |= deps
        for name, (text, deps) in sorted(added.items()):
            domain = model_module.domain_of(self.macro_info[name]['file']) if name in self.macro_info else 'system'
            block = emit.Block('form', name, text, deps, domain, sites=(sites or {}).get(name, []), definition=True)
            block.deps.discard(block.key)
            blocks[block.key] = block

    def unformed_macros(self, variant_blocks: dict) -> list:
        """The SDK macros our sources name (roots.txt) that no variant writes in a form of ours (Q9):
        each fails the run. The compiler's own macros, clang's headers' and the names the SDK also
        declares are not ours to write."""
        written = {block.name for blocks in variant_blocks.values() for block in blocks.values()
                   if block.kind in fragments.MACRO_KINDS}
        # assert is written by <assert.h> itself; a pair's closing macro by its opening one's block.
        written |= {name for name in FORMS if self.wants_form(name) and FORMS[name]['family'] in ('assert', 'cleanup-close')}
        written |= {FORMS[name]['close'] for name in written if name in FORMS and FORMS[name].get('close')}
        # An include guard our sources test: the fragment's guard defines it under the SDK's name.
        written |= {guard for graph in self.graphs.values() for guard in graph.guards.values()}
        failures = []
        for name in sorted(self.tokens & set(self.macro_info) - self.predefined - self.macro_declared - written):
            if model_module.domain_of(self.macro_info[name]['file']) == 'resource':
                continue
            failures.append('macro %s: roots.txt names it and no form of ours writes it (%s)'
                            % (name, 'function-like' if self.macro_info[name]['function_like'] else 'object-like'))
        return failures

    def unwritten_macros(self, variant_blocks: dict) -> list:
        """Every SDK macro reached from a root (roots.txt, or a paste a root begins) that the SDK
        defines in a variant and no block of ours writes there: each fails the run, but those
        UNWRITTEN names with its reason. A macro the SDK defines for one architecture only
        (arm_thread_state64_get_fp) is asked of that architecture's variants only."""
        always = {name for name in FORMS if self.wants_form(name) and FORMS[name]['family'] in ('assert', 'cleanup-close')}
        always |= {FORMS[name]['close'] for name in FORMS if self.wants_form(name) and FORMS[name].get('close')}
        always |= {guard for graph in self.graphs.values() for guard in graph.guards.values()}
        reached = {name for name in self.tokens & set(self.macro_info) - self.predefined - self.macro_declared - always
                   - set(UNWRITTEN) if model_module.domain_of(self.macro_info[name]['file']) != 'resource'}
        failures = []
        for variant in emit.VARIANTS:
            blocks = variant_blocks.get(variant, {})
            written = {block.name for block in blocks.values() if block.kind in fragments.MACRO_KINDS}
            defined = set(self.umbrella_listing(variant).final)
            for name in sorted(reached & defined - written):
                failures.append('macro %s on %s %s: reached from a root, defined by the SDK there, and not written'
                                % (name, variant[0], variant[1]))
        return failures

    def domain_headers(self, domain: str) -> list:
        return sorted(header for header in self.headers if self.header_domain(header) == domain)

    def fragment_guards(self, variant_blocks: dict, placed: dict) -> list:
        """The fragments' guards over every variant (fragments.py): repeats the SDK does not make or
        that differ, dependencies a public header does not reach first, blocks no header declares."""
        failures = set()
        for variant in emit.VARIANTS:
            blocks = variant_blocks[variant]
            graph = self.graphs[variant]
            arch, language = variant
            guarded = self.guarded[variant]
            for line in graph.cases:
                failures.add('order-dependent: %s (%s %s)' % (line, arch, language))
            notes: list = []
            for line in fragments.repeat_failures(blocks, guarded, graph, notes):
                failures.add('%s (%s %s)' % (line, arch, language))
            self.report.extend('%s (%s %s)' % (line, arch, language) for line in notes)
            for line in fragments.reach_failures(graph, placed[variant], blocks, self.variant_headers(language),
                                                 self.models[variant].resource):
                failures.add('%s (%s %s)' % (line, arch, language))
            for line in fragments.unsited(graph, blocks):
                failures.add('%s: no SDK header %s reaches declares it (%s %s)'
                             % (line, 'a public header' if language == 'objc' else
                                'a %s unit' % {'plain': 'C++', 'c': 'C', 'objc-c': 'Objective-C'}[language], arch, language))
        return sorted(failures)

    def macro_guards(self, variant: tuple, blocks: dict) -> dict:
        """{(macro, file): whether the file's definition stands under an #ifndef of the macro}, for the
        macros we write that more than one header defines: each header's own listing again, after
        our definition of the macro. A guarded definition is then skipped; an unguarded one is
        read (and redefines it)."""
        arch, language = variant
        graph = self.graphs[variant]
        asked: dict[str, set] = {}
        repeated = {block.name: block for block in blocks.values()
                    if block.kind in fragments.MACRO_KINDS and len(fragments.first_sites(block)) > 1}
        for block in repeated.values():
            for file in fragments.first_sites(block):
                supplier = graph.supplier.get(file)
                if supplier:
                    asked.setdefault(supplier, set()).add(block.name)
        guarded = {}
        for header, names in sorted(asked.items()):
            prelude = ''.join('#define %s stxmac_defined_first\n' % name for name in sorted(names))
            listing = probes.include_listings(self.toolchain, arch, language, [header], self.work,
                                              fragments.parse_listing, prelude)[header]
            for name in names:
                for file in fragments.first_sites(repeated[name]):
                    if graph.supplier.get(file) != header:
                        continue
                    defined = any(item[1] == name for item in listing.defines.get(file, []))
                    guarded[(name, file)] = file in listing.entered and not defined
        return guarded

    def header_domain(self, header: str) -> str:
        if (pathlib.Path(self.sdk) / 'usr/include' / header).is_file():
            return 'frameworks' if ('/usr/include/' + header).endswith(model_module.FRAMEWORK_LEVEL_HEADERS) else 'system'
        return 'frameworks'

    def helper_table(self, arch: str, language: str) -> dict:
        table = {}
        for name, helper in HELPERS.items():
            if 'address' in helper:
                value = self.facts[arch]['values'].get(helper['address'])
                if not value or value[0] != 'pointer' or not value[2]:
                    continue
                cast = '(__bridge {result})(void *)' if language in emit.OBJC_LANGUAGES else '({result})'
                table[name] = {'body': 'return %s&%s;' % (cast, value[2]), 'deps': {('variable', value[2])}}
            else:
                table[name] = helper
        return table

    def install_table(self) -> dict:
        table = {'libraries': {}, 'symbols': {}, 'frameworks': {}}
        for arch in self.pin['architectures']:
            facts = self.facts[arch]
            table['symbols'][arch] = dict(sorted(facts['install'].items()))
            for path, versions in facts['libraries'].items():
                table['libraries'][path] = versions
                framework = model_module.framework_of(path + '/')
                if framework:
                    table['frameworks'][framework] = path
        return table

    def layout_check(self, language: str = 'objc') -> str:
        """Every observed size, alignment and offset as static assertions, in one language: in C and
        Objective-C only the types that language's model declares (C names no C++ record); in C++
        those its model declares, by names C needs no scope for (kinfo_proc::eproc is the .mm's)."""
        cxx = language in emit.CXX_LANGUAGES
        name = {'objc': 'Objective-C++', 'plain': 'C++', 'c': 'C', 'objc-c': 'Objective-C'}[language]
        lines = ['// Generated by tools/macos_api/generate.py: every observed size, alignment and offset.',
                 '// Compiled syntax-only as %s for both targets against include/ (generate.py compile_tree).' % name,
                 '#include <AppKit/AppKit.h>' if language in emit.OBJC_LANGUAGES and
                 any(h.startswith('AppKit/') for h in self.variant_headers(language)) else '',
                 '#include <stxmac/frameworks.h>']
        assertion, alignment = ('static_assert', 'alignof') if cxx else ('_Static_assert', '_Alignof')
        for arch in self.pin['architectures']:
            known = self.layout_names(arch, language) if language != 'objc' else None
            lines.append('#if %s' % emit.ARCH_CONDITION[arch])
            for key, value in sorted(self.facts[arch]['values'].items()):
                if value[0] != 'int':
                    continue
                spelled = key.split(':', 1)[1].rsplit(':', 1)[0] if key.startswith('offset:') else key.split(':', 1)[1]
                if key.startswith('macro:'):
                    if spelled not in FORMS and re.fullmatch(r'[A-Za-z_]\w*', spelled):
                        # Each written integer macro in an expression, at its observed value: one whose
                        # body was dropped (`#define X`) or changed fails here, not in a consumer's build.
                        lines.extend(['#ifdef %s' % spelled, '%s((%s) == %s, "macro value");'
                                      % (assertion, spelled, macro_value_literal(value[1])), '#endif'])
                    continue
                if known is not None and not layout_spelled_in(spelled, known):
                    continue
                if not cxx and c_layout_differs(spelled, self.models[(arch, 'objc')]):
                    # Measured in Objective-C++: an empty record is 1 byte there and 0 in C (GNU C).
                    continue
                if key.startswith('size:'):
                    lines.append('%s(sizeof(%s) == %d, "size");' % (assertion, key[5:], value[1]))
                elif key.startswith('align:'):
                    lines.append('%s(%s(%s) == %d, "alignment");' % (assertion, alignment, key[6:], value[1]))
                elif key.startswith('offset:'):
                    spelled, path = key[7:].rsplit(':', 1)
                    lines.append('%s(__builtin_offsetof(%s, %s) == %d, "offset");' % (assertion, spelled, path, value[1]))
            lines.append('#endif')
        # Each null pointer in a pointer comparison, as a consumer's `p == NULL` reads it: NULL (a
        # holder's definition, fragments.macro_text) and the null forms.
        nulls = ['NULL'] + [name for name, form in sorted(FORMS.items())
                            if form['family'] == 'null' and form.get('beyond_roots')]
        if nulls:
            lines.append('static inline int stxmac_null_uses(const void *pointer) {')
            lines.append('    int found = 0;')
            for null in nulls:
                lines.extend(['#ifdef %s' % null, '    found += pointer == (%s);' % null, '#endif'])
            lines += ['    return found;', '}']
        return '\n'.join(line for line in lines if line is not None) + '\n'

    def layout_names(self, arch: str, language: str) -> set:
        """The type names a language's model of one architecture declares: typedefs, and tags as
        `struct X` (layout_spelled_in)."""
        blocks = self.__dict__.get('variant_blocks', {}).get((arch, language))
        if blocks is None:
            built = self.models[(arch, language)]
            names = set(built.typedefs)
            names |= {'%s %s' % (record.tag, record.name) for record in built.records.values() if record.name and record.complete}
            names |= {'enum %s' % enum['name'] for enum in built.enums.values() if enum.get('name')}
            return names
        # What the variant's tree declares: its blocks (CGColorRef is in C's model, and no C fragment
        # writes it).
        names = set()
        for kind, key in blocks:
            if kind == 'typedef':
                names.add(key)
            elif kind == 'record':
                names.add(key)
            elif kind in ('enum', 'fwd-enum') and not key.startswith('enum@'):
                names.add('enum ' + key)
        return names

    def facts_check(self) -> str:
        """The facts program: the probe's statements (pointers by symbol only), our helpers on sample
        inputs and each method's compile-time encoding. Built against the SDK on a Mac and against
        include/ on Linux, its two outputs are compared (tools/macos_api/compare_facts.sh)."""
        lines = {arch: written_statements(self.fact_lines[arch], self.written_macro_names(arch))
                 for arch in self.pin['architectures']}
        statements = sorted(set(lines[self.pin['architectures'][0]]) & set(lines[self.pin['architectures'][-1]]))
        architecture_only = {}
        for arch in self.pin['architectures']:
            architecture_only[arch] = sorted(set(lines[arch]) - set(statements))
        body = ['    %s' % item.replace('stxmac_p(', 'stxmac_ps(') for item in statements]
        for arch, items in architecture_only.items():
            if items:
                body.append('#if %s' % emit.ARCH_CONDITION[arch])
                body.extend('    %s' % item.replace('stxmac_p(', 'stxmac_ps(') for item in items)
                body.append('#endif')
        built = self.models[('arm64', 'objc')]
        samples = {}
        for name in sorted(HELPERS):
            if name in self.tokens and 'address' not in HELPERS[name] and name in built.functions:
                text = helper_sample(name, built)
                if text:
                    samples[name] = text
                    body.append('    stxmac_helper_%s();' % name)
        encodings = self.method_encodings()
        prelude = probes.VALUES_PRELUDE + '\n'.join(samples[name] for name in sorted(samples))
        lines = ['// Generated by tools/macos_api/generate.py: prints every fact the headers state.',
                 *('#include <%s>' % header for header in self.headers),
                 prelude,
                 'static void stxmac_ps(const char *key, const void *pointer) {',
                 '    Dl_info info; memset(&info, 0, sizeof info);',
                 '    const char *symbol = (pointer != 0 && dladdr(pointer, &info) != 0 && info.dli_sname != 0) ? info.dli_sname : "";',
                 '    if (symbol[0] != 0) { printf("%s\\tsymbol\\t%s\\n", key, symbol); }',
                 '    else { printf("%s\\tvalue\\t%llu\\n", key, (__UINT64_TYPE__)(__UINTPTR_TYPE__)pointer); }',
                 '}',
                 'int main(void) {'] + body + ['    %s' % item for item in encodings] + ['    return 0;', '}']
        return '\n'.join(line for line in lines if line) + '\n'

    def written_macro_names(self, arch: str):
        """The macros the Objective-C++ tree of an architecture writes (its macro blocks), or None
        before the blocks exist."""
        blocks = self.__dict__.get('variant_blocks', {}).get((arch, 'objc'))
        if blocks is None:
            return None
        return {block.name for block in blocks.values() if block.kind in fragments.MACRO_KINDS | {'helper'}}

    def method_encodings(self) -> list:
        built = self.models[('arm64', 'objc')]
        selection = self.selections[('arm64', 'objc')]
        # A root class encodes its instance variables, which place every class of ours below it.
        lines = ['printf("instance\\t%s\\t%%s\\n", @encode(%s));' % (name, name) for name in sorted(selection.classes)
                 if not built.classes[name]['super'] and name != 'Protocol']
        for (kind, owner), members in sorted(selection.members.items(), key=lambda item: str(item[0])):
            owner_name = built.categories[owner]['class'] if kind == 'category' else owner
            parameters = set()
            if kind != 'protocol' and owner_name in built.classes:
                parameters = {item['name'] for item in built.classes[owner_name]['type_parameters']}
            for member in members:
                if 'selector' not in member:
                    continue
                spellings = [member['returns']] + ['id', 'SEL'] + [item['type'] for item in member['parameters']]
                encoded = ', '.join('@encode(%s)' % encodable(spelling, parameters) for spelling in spellings)
                label = '%s %s%s' % (owner_name, '-' if member['instance'] else '+', member['selector'])
                lines.append('printf("encode\\t%%s\\t%s\\n", "%s", %s);' % (
                    ' '.join(['%s'] * len(spellings)), label, encoded))
        return lines

    def facts_document(self) -> dict:
        document = {}
        for arch in self.pin['architectures']:
            facts = self.facts[arch]
            values = {}
            for key, value in sorted(facts['values'].items()):
                if value[0] in ('string', 'bytes'):
                    values[key] = [value[0], value[1].hex() if len(value[1]) <= 256 else sha256(value[1])]
                elif value[0] == 'pointer':
                    values[key] = ['pointer', value[2], value[3]] if value[2] else ['pointer-value', value[1]]
                else:
                    values[key] = list(value)
            document[arch] = {
                'values': values, 'spellings': dict(sorted(facts['spellings'].items())),
                'weak': sorted(facts['weak']), 'exported_inline': sorted(facts['exported']),
                'canonical': dict(sorted(facts['canonical'].items())),
                'declared': dict(sorted(facts.get('declared', {}).items())),
                'logging': dict(sorted(facts.get('logging', {}).items())),
                'minmax_sites': dict(sorted(facts.get('minmax_sites', {}).items())),
                'encodings': {'%s %s %s %s' % (owner, 'protocol' if protocol else 'class', '-' if instance else '+', selector): encoding
                              for (owner, protocol, instance, selector), encoding in sorted(facts['encodings'].items())},
            }
        document['macros'] = {name: {key: value for key, value in entry.items() if key in ('kind', 'domain', 'record', 'function')}
                              for name, entry in sorted(self.classes.items())}
        return document


def helper_sample(name: str, built: model_module.Model) -> str:
    """A function printing a helper's result on fixed sample arguments (facts_check.mm)."""
    spelling = built.functions[name]['type']
    open_index = spelling.find('(')
    close_index = emit.matching_paren(spelling, open_index)
    result = spelling[:open_index].strip()
    parameters = [item for item in emit.split_top(spelling[open_index + 1:close_index]) if item != 'void']
    arguments = []
    for index, parameter in enumerate(parameters):
        arguments.append('stxmac_sample_%d' % index)
    declarations = ' '.join('%s; memset(&stxmac_sample_%d, 0x%02x, sizeof stxmac_sample_%d);'
                            % (emit.declarator(parameter, 'stxmac_sample_%d' % index), index, 0x3f + index, index)
                            for index, parameter in enumerate(parameters))
    if name in ('CFBridgingRetain', 'CFBridgingRelease'):
        return ''
    return ('static void stxmac_helper_%s(void) { %s %s stxmac_result = %s(%s); stxmac_b("helper:%s", &stxmac_result, sizeof stxmac_result); }'
            % (name, declarations, result, name, ', '.join(arguments), name))


def encodable(spelling: str, type_parameters: set) -> str:
    text = spelling.replace('instancetype', 'id').replace('__kindof ', '')
    for parameter in type_parameters:
        text = re.sub(r'\b%s\b' % parameter, 'id', text)
    return text


def is_integral(canonical: str) -> bool:
    words = canonical.replace('const ', '').strip()
    return words in emit.SUFFIX or words in ('char', 'signed char', 'unsigned char', 'short', 'unsigned short',
                                             'bool', '_Bool') or words.startswith('enum ')


OWNERSHIP = re.compile(r'\b__(?:strong|weak|unsafe_unretained|autoreleasing)\b')


def pointer_kind(name: str, canonical: str, qualified: str, bridged: set, built: model_module.Model) -> str:
    """'object' for a macro whose value took the bridged cast (an Objective-C object's address),
    whatever the spelling; 'pointer' for another pointer; '' for no pointer."""
    if '*' not in canonical:
        return ''
    if name in bridged or is_objc_object(OWNERSHIP.sub('', canonical), built):
        return 'object'
    return 'pointer' if '@' not in qualified else ''


def settled_kind(entry: dict, observed: list) -> str:
    """'object' when each observed value is an exported symbol's address (no offset) and the entry
    has a typedef for its type; 'pointer' otherwise."""
    exported = all(value is not None and value[0] == 'pointer' and value[2] and not value[3] for value in observed)
    return 'object' if observed and exported and entry.get('object_type') else 'pointer'


def object_typedef(spelling: str, built: model_module.Model, tokens: set) -> str:
    """The typedef name an object macro's type is written with: the spelling itself without ARC's
    ownership, when it is a typedef; else the typedef of that type our sources use (then any, by
    name); '' when none names it."""
    plain = re.sub(r'\s+', ' ', OWNERSHIP.sub('', spelling)).strip()
    if plain in built.typedefs:
        return plain
    flat = plain.replace(' ', '')
    names = sorted(name for name, entry in built.typedefs.items()
                   if re.sub(r'\s+', '', OWNERSHIP.sub('', entry['type'])) == flat)
    names.sort(key=lambda item: item not in tokens)
    return names[0] if names else ''


def is_objc_object(canonical: str, built: model_module.Model) -> bool:
    base = re.sub(r'<[^<>]*>', '', canonical).replace('*', '').replace('const', '').strip()
    return base in built.classes or base.startswith('id') or base.startswith('struct objc_object')


def layout_missing(keys: list, values: dict) -> list:
    """The record fact keys with no observed size."""
    return sorted(key for key in keys if 'size:' + key not in values)


def cxx_record_name(record: model_module.Record, built: model_module.Model, selection: model_module.Selection) -> str:
    """The name C++ gives a record a member list defines: the named records it sits in, outermost
    first, `::`-joined (an anonymous member's level adds no name; an anonymous outermost record is
    named by its typedef). '' when no name reaches it."""
    if not record.name:
        return ''
    parts = []
    current = record
    while current is not None:
        if current.name:
            parts.append(current.name)
        elif current.enclosing is None:
            name = typedef_for(built, selection, current)
            if not name:
                return ''
            parts.append(name)
        current = current.enclosing
    return '::'.join(reversed(parts))


def typedef_for(built: model_module.Model, selection: model_module.Selection, record: model_module.Record) -> str:
    for name in sorted(selection.typedefs):
        if built.typedefs[name]['tag_id'] == record.id:
            return name
    return ''


def field_paths(record: model_module.Record, prefix: str) -> list:
    """Every non-bit-field member reachable with offsetof: anonymous members' fields directly."""
    paths = []
    for field in record.fields:
        if 'nested_named' in field:
            continue
        if 'record' in field:
            if field.get('anonymous_member'):
                paths.extend(field_paths(field['record'], prefix))
            else:
                paths.append(prefix + field['name'])
                paths.extend(field_paths(field['record'], prefix + field['name'] + '.'))
            continue
        if field['bits'] is None and field['name']:
            paths.append(prefix + field['name'])
    return paths


DESIGNATOR = re.compile(r'[A-Za-z_][A-Za-z0-9_]*(?:\s*\.\s*[A-Za-z_][A-Za-z0-9_]*|\s*\[\s*[0-9]+\s*\])*')


def field_alias(definition, record: model_module.Record, built: model_module.Model) -> str:
    """The member designator an SDK field alias stands for (`cr_groups[0]`, `ifr_ifru.ifru_addr`,
    `d_ino`), spaces removed: an object-like definition that is a designator (members by `.`,
    constant subscripts) whose first member is one of the record's. '' for any other."""
    if not definition or definition[0]:
        return ''
    body = definition[1].strip()
    if not DESIGNATOR.fullmatch(body):
        return ''
    first = re.match(r'[A-Za-z_][A-Za-z0-9_]*', body).group(0)
    members = {path.split('.', 1)[0] for path in deep_paths(record, '', built)}
    return re.sub(r'\s+', '', body) if first in members else ''


def deep_paths(record: model_module.Record, prefix: str, built: model_module.Model, depth: int = 0) -> list:
    """field_paths, plus the members of fields whose type is a record of the model by value (a
    union declared at file scope, as struct sigaction's), to two levels."""
    paths = field_paths(record, prefix)
    if depth >= 2:
        return paths
    for field in record.fields:
        if 'record' in field or 'nested_named' in field or field['bits'] is not None or not field['name']:
            continue
        match = re.fullmatch(r'(struct|union) ([A-Za-z_][A-Za-z0-9_]*)', field['type'])
        if match and '%s %s' % match.groups() in built.records:
            inner = built.records['%s %s' % match.groups()]
            if inner.complete:
                paths.extend(deep_paths(inner, prefix + field['name'] + '.', built, depth + 1)[0:])
    return sorted(set(paths), key=paths.index)


def solve_field_function(outputs: list):
    """(shift, mask, kind, values) such that each output is a function of (x >> shift) & mask, with
    the smallest mask: kind 'bits' when the output is that field itself, else a predicate true on
    `values` (or false on them, kind 'not')."""
    count = len(outputs)
    for width in range(1, 17):
        mask = (1 << width) - 1
        for shift in range(0, 17 - width):
            table = {}
            consistent = True
            for x in range(count):
                field = (x >> shift) & mask
                known = table.get(field)
                if known is None:
                    table[field] = outputs[x]
                elif known != outputs[x]:
                    consistent = False
                    break
            if not consistent:
                continue
            if all(table[field] == field for field in table):
                return (shift, mask, 'bits', [])
            if set(table.values()) <= {0, 1}:
                true_values = sorted(field for field, value in table.items() if value)
                false_values = sorted(field for field, value in table.items() if not value)
                if len(true_values) <= 2:
                    return (shift, mask, 'is', true_values)
                if len(false_values) <= 2:
                    return (shift, mask, 'not', false_values)
    return None


def field_form_text(name: str, argument: str, solved) -> str:
    shift, mask, kind, values = solved
    field = '((((int)(stxmac_x)) >> %d) & 0x%x)' % (shift, mask) if shift else '(((int)(stxmac_x)) & 0x%x)' % mask
    if kind == 'bits':
        expression = field
    elif kind == 'is':
        expression = ' || '.join('%s == 0x%x' % (field, value) for value in values) or '0'
    else:
        expression = ' && '.join('%s != 0x%x' % (field, value) for value in values) or '1'
    return '#define %s(stxmac_x) (%s)' % (name, expression)


def bitset_statement(name: str, form: dict) -> str:
    """The probe of one bit-set macro: per index, the position of the one bit it changed (set, clear)
    or reads (test), as 16-bit numbers in the bytes' own bit order; 0xffff where it did anything
    else. `zero` prints the record after it, from all ones."""
    record = form['record']
    if form['operation'] == 'zero':
        return '{ %s k; memset(&k, 0xff, sizeof k); %s(&k); stxmac_b("form:%s", &k, sizeof k); }' % (record, name, name)
    body = {
        'set': 'memset(&k, 0, sizeof k); %s((int)i, &k); memcpy(b, &k, sizeof k);' % name,
        'clear': 'memset(&k, 0xff, sizeof k); %s((int)i, &k); memcpy(b, &k, sizeof k); '
                 'for (unsigned int j = 0; j < sizeof b; ++j) { b[j] = (unsigned char)~b[j]; }' % name,
        # Bit j alone in the set: the index the macro finds set.
        'test': 'for (unsigned int j = 0; j < 8 * sizeof b; ++j) { memset(&k, 0, sizeof k); '
                '((unsigned char *)&k)[j / 8] = (unsigned char)(1u << (j %% 8)); '
                'b[j / 8] = (unsigned char)((b[j / 8] & ~(1u << (j %% 8))) | ((%s((int)i, &k) ? 1u : 0u) << (j %% 8))); }' % name,
    }[form['operation']]
    return ('{ static unsigned short t[8 * sizeof(%s)]; for (unsigned int i = 0; i < 8 * sizeof(%s); ++i) '
            '{ %s k; unsigned char b[sizeof k]; memset(b, 0, sizeof b); %s t[i] = 0xffff; unsigned int n = 0; '
            'for (unsigned int j = 0; j < 8 * sizeof b; ++j) { if (b[j / 8] >> (j %% 8) & 1) { ++n; t[i] = (unsigned short)j; } } '
            'if (n != 1) { t[i] = 0xffff; } } stxmac_b("form:%s", t, sizeof t); }' % (record, record, record, body, name))


def bitset_text(name: str, form: dict, observed: bytes) -> str:
    """The macro over the record's bytes, when index n was seen to mean bit n of them; '' otherwise. An
    index outside the record touches nothing and reads as clear."""
    if form['operation'] == 'zero':
        return '' if any(observed) else '#define %s(stxmac_p) __builtin_memset((stxmac_p), 0, sizeof(%s))' % (name, form['record'])
    positions = [int.from_bytes(observed[index:index + 2], 'little') for index in range(0, len(observed), 2)]
    if not positions or positions != list(range(len(positions))):
        return ''
    inside = 'stxmac_i < 8 * sizeof(%s)' % form['record']
    bit = '(1u << (stxmac_i & 7))'
    if form['operation'] == 'test':
        return ('#define %s(stxmac_n, stxmac_p) __extension__ ({ unsigned int stxmac_i = (unsigned int)(stxmac_n); '
                'const unsigned char *stxmac_b = (const unsigned char *)(stxmac_p); '
                '%s && (stxmac_b[stxmac_i >> 3] & %s) != 0; })' % (name, inside, bit))
    operation = '|= (unsigned char)%s' % bit if form['operation'] == 'set' else '&= (unsigned char)~%s' % bit
    return ('#define %s(stxmac_n, stxmac_p) do { unsigned int stxmac_i = (unsigned int)(stxmac_n); '
            'unsigned char *stxmac_b = (unsigned char *)(stxmac_p); '
            'if (%s) { stxmac_b[stxmac_i >> 3] %s; } } while (0)' % (name, inside, operation))


def classify(name: str, bits: int) -> bool:
    """What a classification macro answers for the double of this bit pattern (IEEE 754)."""
    exponent, fraction = bits >> 52 & 0x7ff, bits & ((1 << 52) - 1)
    return {'isnan': exponent == 0x7ff and fraction != 0, 'isinf': exponent == 0x7ff and fraction == 0,
            'isfinite': exponent != 0x7ff, 'isnormal': 0 < exponent < 0x7ff, 'signbit': bool(bits >> 63)}[name]


def classify_text(name: str, form: dict, observed: bytes) -> str:
    """The macro as clang's builtin, when the SDK's answered every sample as the standard says. C only:
    C++ has functions of these names (libc++'s math.h)."""
    if list(observed) != [int(classify(name, sample)) for sample in CLASSIFY_SAMPLES]:
        return ''
    return '#ifndef __cplusplus\n#define %s(stxmac_x) %s(stxmac_x)\n#endif' % (name, form['builtin'])


def c_layout_differs(spelled: str, built: model_module.Model, seen: Optional[set] = None) -> bool:
    """Whether a type's layout in C can differ from the one measured in Objective-C++: it is, or
    holds by value, a record with no members (`struct user {}`: C++ gives it one byte, GNU C none)."""
    seen = set() if seen is None else seen
    spelled = re.sub(r'\b(const|volatile)\b', '', spelled).strip()
    if '*' in spelled or '(' in spelled or spelled in seen:
        return False
    seen.add(spelled)
    array = re.fullmatch(r'(.*?)\s*\[[^\]]*\]', spelled)
    if array:
        return c_layout_differs(array.group(1), built, seen)
    if spelled in built.typedefs:
        return c_layout_differs(built.typedefs[spelled]['type'], built, seen)
    record = built.records.get(spelled)
    if record is None or not record.complete:
        return False
    return record_empty_in_c(record, built, seen)


def record_empty_in_c(record: model_module.Record, built: model_module.Model, seen: set) -> bool:
    members = [field for field in record.fields if 'nested_named' not in field]
    if not members:
        return True
    for field in members:
        if 'record' in field:
            if record_empty_in_c(field['record'], built, seen):
                return True
        elif field.get('name') and field['bits'] is None and c_layout_differs(field['type'], built, seen):
            return True
    return False


LAYOUT_WORDS = {'struct', 'union', 'enum', 'unsigned', 'signed', 'char', 'short', 'int', 'long', 'float', 'double',
                'void', 'const', 'volatile', '_Bool', 'bool'}


FACT_MACRO_KEY = re.compile(r'"(?:macro|member|membersize|form):([A-Za-z_][A-Za-z0-9_]*)[":]')


def written_statements(statements: list, written) -> list:
    """The facts program's statements that name only macros the tree writes: one reading a macro
    our headers leave out (a Q9 macro whose form needs a declaration nothing selects) does not
    compile against them. `written` None keeps all."""
    if written is None:
        return list(statements)
    kept = []
    for statement in statements:
        match = FACT_MACRO_KEY.search(statement)
        if match and match.group(1) not in written:
            continue
        kept.append(statement)
    return kept


def layout_spelled_in(spelled: str, known: set) -> bool:
    """Whether a type spelling names only what `known` declares (a tag as `struct X`, a typedef by
    name) and the language's own words: `struct stat`, `NSRect`, `unsigned long`."""
    words = re.findall(r'[A-Za-z_][A-Za-z0-9_]*', spelled)
    index = 0
    while index < len(words):
        word = words[index]
        if word in ('struct', 'union', 'enum') and index + 1 < len(words):
            if '%s %s' % (word, words[index + 1]) not in known:
                return False
            index += 2
            continue
        if word not in LAYOUT_WORDS and word not in known:
            return False
        index += 1
    return '::' not in spelled and '<' not in spelled


def differing_sites(name: str, sites: dict) -> bool:
    """Whether the SDK defines a macro differently at its sites: beyond roots.txt (Q9) it is then
    not written, since our one form would stand for another body at another site."""
    return len({site[2] for site in sites.get(name, [])}) > 1


def pasted_macros(tokens: set, macro_info: dict, known: set) -> set:
    """The SDK macros a root that is a paste's prefix begins (compiler-rt's
    `arm_thread_state64_get_##r` leaves the root `arm_thread_state64_get_`): a root ending in `_`,
    of six characters or more, that is no name itself, and that another root naming an SDK macro
    begins too (arm_thread_state64_get_sp). The roots hold many names with a trailing `_` (members,
    `_`, `E_`) that begin thousands of SDK macros and are no paste; the sibling root is the
    evidence of one."""
    macros = set(macro_info)
    prefixes = sorted(token for token in tokens if token.endswith('_') and len(token) >= 6 and token not in macros
                      and token not in known and any(other.startswith(token) and other != token and other in macros
                                                     for other in tokens))
    return {name for name in macros for prefix in prefixes if name.startswith(prefix) and name != prefix}


def drop_unready_macros(blocks: dict, extras: set) -> list:
    """Removes from one variant's blocks each macro beyond roots.txt (Q9) whose form needs a
    declaration the variant does not write (they select nothing of their own); the report lines."""
    lines = []
    for key, block in sorted(blocks.items()):
        if block.kind in ('macro-value', 'macro-symbol') and block.name in extras:
            missing = sorted('%s %s' % dep for dep in block.deps if dep not in blocks)
            if missing:
                lines.append('macro %s: its form needs %s, which nothing else selects' % (block.name, ', '.join(missing)))
                del blocks[key]
    return lines


def macro_value_literal(value: int) -> str:
    """An integer macro's observed value as a literal of a type that holds it."""
    if value > 0x7fffffffffffffff:
        return '%dull' % value
    if value < -0x7fffffffffffffff:
        return '(-%dll - 1)' % (-value - 1)
    return '%dll' % value if abs(value) > 0x7fffffff else '%d' % value


def minmax_statement(name: str, form: dict) -> str:
    """The minmax probe: the result both orders keep (3 for MIN, 5 for MAX), and the yielded n++
    counting its evaluations."""
    kept, other = ('3', '9') if form['operator'] == '<' else ('5', '-9')
    return ('{ int n = 0; int ok = %s(3, 5) == %s && %s(5, 3) == %s; (void)%s(n++, %s); '
            'stxmac_u("form:%s", (__UINT64_TYPE__)(ok | (n << 1)), 0); }' % (name, kept, name, kept, name, other, name))


def site_include(header: str) -> str:
    """The include spelling of a fragment's SDK header (model.header_name): `include/sys/param.h`
    is <sys/param.h>, `frameworks/Foundation/NSObjCRuntime.h` is <Foundation/NSObjCRuntime.h>;
    '' for another name."""
    if header.startswith('include/'):
        return header[len('include/'):]
    if header.startswith('frameworks/'):
        return header[len('frameworks/'):]
    return ''


def minmax_site_text(name: str, form: dict, header: str, observations: dict, language: str) -> Optional[str]:
    """A minmax form at one site: the text its own SDK header read alone gives ({include: observed}),
    None when that header was not observed or behaves otherwise."""
    return minmax_text(name, form, observations.get(site_include(header)), language)


def minmax_text(name: str, form: dict, observed, language: str) -> Optional[str]:
    """MIN or MAX: the conditional that evaluates the argument it yields twice, as sys/param.h's
    does, or once (Foundation's), by what the probe observed: bit 0 the order kept, the count above."""
    if observed is None or observed[0] != 'int' or not observed[1] & 1:
        return None
    count, op = observed[1] >> 1, form['operator']
    if count == 2:
        return '#define %s(a, b) (((a) %s (b)) ? (a) : (b))' % (name, op)
    if count == 1:
        a, b = 'stxmac_%s_a' % name.lower(), 'stxmac_%s_b' % name.lower()
        return ('#define %s(a, b) ({ __typeof__(a) %s = (a); __typeof__(b) %s = (b); %s %s %s ? %s : %s; })'
                % (name, a, b, a, op, b, a, b))
    return None


def null_text(name: str, form: dict, observed, language: str) -> Optional[str]:
    """nil or Nil: a null pointer the size of one; in C++ nullptr where the probe saw its type, in C
    and Objective-C the null pointer constant."""
    if observed is None or observed[0] != 'int' or not observed[1] & 1 or (observed[1] >> 1) & 0x7f != 8:
        return None
    if language in emit.CXX_LANGUAGES:
        return '#define %s %s' % (name, 'nullptr' if observed[1] >> 8 & 1 else '__null')
    return '#define %s ((void *)0)' % name


def umbrella_header(guard: str, domain: str, headers: list, languages: dict, includes: list) -> str:
    """system.h or frameworks.h: every public header of the domain, each under the test of the
    languages that read it by itself ({header: {language}}; Objective-C's in Objective-C only)."""
    what = {'system': 'the C library, POSIX, Mach, dyld, libdispatch, Blocks and the Objective-C runtime',
            'frameworks': 'the macOS frameworks'}[domain]
    lines = ['/* STXlib\'s declarations of %s,' % what,
             '   as GUI.Forms and STXlib use them on macOS: every public header of ours. Generated by',
             '   tools/macos_api/generate.py from facts observed on a Mac (GENERATION.json); regenerate, do not edit. */',
             '#ifndef %s' % guard, '#define %s' % guard, '']
    lines += ['#include <%s>' % item for item in includes]
    groups: dict = {}
    for header in headers:
        if header != 'assert.h' and languages.get(header):
            groups.setdefault(emit.language_condition(languages[header]), []).append(header)
    lines += ['#include <%s>' % header for header in groups.pop(None, [])]
    for condition in sorted(groups):
        lines += ['#if %s' % condition] + ['#include <%s>' % header for header in groups[condition]] + ['#endif']
    lines += ['', '#endif']
    return '\n'.join(lines) + '\n'


def assert_text(wrapper: str) -> str:
    """<assert.h>, which C defines to follow NDEBUG at each inclusion; before C23 it is where C finds
    static_assert. Its declarations are its fragment's (the wrapper's include)."""
    includes = '\n'.join(line for line in wrapper.split('\n') if line.startswith('#') and line != '#pragma once')
    return ('/* <assert.h>: STXlib\'s macOS declarations. Generated by tools/macos_api/generate.py; do not edit. */\n'
            '%s\n#undef assert\n#ifdef NDEBUG\n#define assert(condition) ((void)0)\n#else\n'
            '#define assert(condition) \\\n'
            '    ((condition) ? (void)0 : __assert_rtn(__func__, __FILE__, __LINE__, #condition))\n#endif\n'
            '#if !defined(__cplusplus) && (!defined(__STDC_VERSION__) || __STDC_VERSION__ < 202311L)\n'
            '#define static_assert _Static_assert\n#endif\n' % includes)


# The units generate compiles against the tree it writes, syntax-only, for every architecture: the
# layout checks in each of our languages and the facts program. (path, -x language, standard,
# flags.) An error in any fails the run (compile_tree).
COMPILE_UNITS = (('check/layout_check.c', 'c', 'gnu17', ()),
                 ('check/layout_check.m', 'objective-c', 'gnu17', ('-fobjc-arc',)),
                 ('check/layout_check.cpp', 'c++', 'gnu++20', ('-nostdinc++',)),
                 ('check/layout_check.mm', 'objective-c++', 'gnu++20', ('-nostdinc++', '-fobjc-arc')),
                 ('check/facts_check.mm', 'objective-c++', 'gnu++20', ('-nostdinc++', '-fobjc-arc')))
ERROR_LINE = re.compile(r'^\S.*?:\d+:\d+: (?:fatal )?error: ')
# Each public wrapper is also compiled by itself, in every language that reads it alone (the
# SDK's header stands alone, so ours must): a unit of one `#include <header>` (compile_tree). An
# umbrella unit hides a fragment that leaves out an include, since an earlier header supplies the
# names. (-x language, extension, standard, flags) by emit's language.
ALONE_UNITS = {'c': ('c', 'c', 'gnu17', ()),
               'objc-c': ('objective-c', 'm', 'gnu17', ('-fobjc-arc',)),
               'plain': ('c++', 'cpp', 'gnu++20', ('-nostdinc++',)),
               'objc': ('objective-c++', 'mm', 'gnu++20', ('-nostdinc++', '-fobjc-arc'))}


def alone_units(wrappers: dict, folder: str = 'alone') -> dict:
    """{unit path: (COMPILE_UNITS entry, unit text)} of every header compiled by itself: `wrappers`
    is {header: the languages that read it alone} (Run.header_languages; for the fragments,
    Run.fragment_languages' languages)."""
    units = {}
    for index, (header, languages) in enumerate(sorted(wrappers.items())):
        for language in sorted(languages):
            kind, extension, standard, flags = ALONE_UNITS[language]
            path = '%s/%s/%05d.%s' % (folder, language, index, extension)
            units[path] = ((path, kind, standard, flags), '/* <%s> by itself */\n#include <%s>\n' % (header, header))
    return units


def sdk_alone_command(toolchain: probes.Toolchain, arch: str, unit: tuple, path: pathlib.Path,
                      sdk: str) -> list:
    """The SDK's own header by itself (`path`, a unit of one include of its file), as a fragment
    unit compiles ours: whether the SDK header stands alone, which ours then must."""
    _, language, standard, flags = unit
    cxx = ['-isystem', str(pathlib.Path(toolchain.llvm_bin).parent / 'include/c++/v1')] if language.endswith('++') else []
    return [toolchain.clangxx if language.endswith('++') else toolchain.clang, '--no-default-config',
            '-target', toolchain.target(arch), '-isysroot', sdk, *cxx, '-x', language, '-std=' + standard, *flags,
            '-Wno-everything', '-ferror-limit=0', '-fsyntax-only', str(path)]


def compile_command(toolchain: probes.Toolchain, arch: str, unit: tuple, tree: pathlib.Path,
                    sysroot: pathlib.Path, resource: str) -> list:
    """One unit of COMPILE_UNITS for one architecture, against the tree alone: no SDK (a sysroot
    holding only SDKSettings.json), clang's own headers and the tree's include/."""
    path, language, standard, flags = unit
    # C++ reads the C library through libc++ (its math.h declares isfinite and the like, which our
    # headers leave to it): the pinned LLVM's own headers, before ours, as a consumer's build has them.
    cxx = ['-isystem', str(pathlib.Path(toolchain.llvm_bin).parent / 'include/c++/v1')] if language.endswith('++') else []
    return [toolchain.clangxx if language.endswith('++') else toolchain.clang, '--no-default-config',
            '-target', toolchain.target(arch), '-isysroot', str(sysroot), '-nostdinc', *cxx,
            '-isystem', resource + '/include', '-isystem', str(tree / 'include'),
            '-x', language, '-std=' + standard, *flags, '-Wno-everything', '-ferror-limit=0', '-fsyntax-only',
            str(tree / path)]


def compile_tree(toolchain: probes.Toolchain, architectures: Iterable[str], sdk_version: str, files: dict,
                 tree: pathlib.Path, supplement: Optional[bytes], runner=None, wrappers: Optional[dict] = None,
                 fragments_alone: Optional[dict] = None, sdk: Optional[str] = None) -> list:
    """Writes the tree (files, and the committed supplement.h, which is ours by hand) under `tree`
    and compiles every unit of COMPILE_UNITS for every architecture syntax-only against it, and
    each public wrapper of `wrappers` ({header: languages}) by itself (alone_units), and each
    fragment of `fragments_alone` by itself or, marked, through its includer (marker.unit_text,
    the unit the tree census compiles). A fragment whose SDK header does not compile by itself
    (`sdk`'s, sdk_alone_command) and whose own fails alone too is marked `not alone` in `files`,
    read through an includer, and compiled there. Returns one line per error (`arm64
    check/layout_check.c: <clang's error line>`, `arm64 <stdio.h> alone (c): ...`); empty when
    all compile. `runner(command)` gives (returncode, output); clang by default."""
    import concurrent.futures
    if tree.exists():
        shutil.rmtree(tree)
    write_tree(tree, files)
    if supplement is not None:
        (tree / 'include/stxmac/supplement.h').write_bytes(supplement)
    sysroot = tree.parent / (tree.name + '-sysroot')
    sysroot.mkdir(parents=True, exist_ok=True)
    (sysroot / 'SDKSettings.json').write_text(json.dumps({'CanonicalName': 'macosx', 'Version': sdk_version}) + '\n',
                                              encoding='utf-8')
    if runner is None:
        resource = probes.run([toolchain.clangxx, '-print-resource-dir']).stdout.decode('utf-8', 'replace').strip()

        def runner(command: list) -> tuple:
            result = subprocess.run(command, capture_output=True)
            return result.returncode, (result.stdout + result.stderr).decode('utf-8', 'replace')
    else:
        resource = '/resource'
    jobs = [(arch, unit) for arch in architectures for unit in COMPILE_UNITS if unit[0] in files]
    alone = alone_units(wrappers or {})
    names = {}
    for path, (unit, text) in alone.items():
        target = tree / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding='utf-8', newline='\n')
        names[path] = '%s alone (%s)' % (text.split('\n')[1][len('#include '):], path.split('/')[1])
    jobs += [(arch, unit) for arch in architectures for unit, _ in alone.values()]
    # Every fragment by itself too (a fragment that leaves out an include its SDK header has fails
    # here, whatever reaches it in the umbrella), or through its includer where it is marked.
    sdk_files = {}
    failures = []
    fragments_alone = fragments_alone or {}

    def fragment_jobs(chosen: dict, folder: str) -> list:
        """The jobs of the fragments of `chosen` ({include name: (SDK file, languages)}), each unit
        written under `folder`: the fragment by itself, or the unit it is read through."""
        units = alone_units({name: languages for name, (_, languages) in chosen.items()}, folder)
        made = []
        for path, (unit, text) in units.items():
            name = text.split('\n')[1][len('#include <'):-1]
            key = 'include/' + name
            through = marker.MARKER.search(files.get(key, ''))
            if through is not None:
                text, fault = marker.unit_text(files.get, key, files[key], lambda item: str(tree / item))
                if fault is not None:
                    failures.append('%s: %s' % (name, fault))
                    continue
            target = tree / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(text, encoding='utf-8', newline='\n')
            names[path] = '<%s> %s (%s)' % (name, 'through <%s>' % through.group(2) if through else 'alone',
                                             path.split('/')[1])
            sdk_files[path] = (name, chosen[name][0], through is not None)
            made += [(arch, unit) for arch in architectures]
        return made

    jobs += fragment_jobs(fragments_alone, 'alone-fragments')

    def sdk_stands_alone(arch: str, unit: tuple) -> bool:
        """Whether the fragment's SDK header compiles by itself: one that does not (it is read only
        after another header) is no fragment's fault, so its fragment is not held to it alone."""
        if sdk is None:
            return True
        probe = tree.parent / (tree.name + '-sdk-alone') / unit[0]
        probe.parent.mkdir(parents=True, exist_ok=True)
        probe.write_text('#include "%s"\n' % sdk_files[unit[0]][1], encoding='utf-8', newline='\n')
        return runner(sdk_alone_command(toolchain, arch, unit, probe, sdk))[0] == 0

    def compile_jobs(batch: list) -> list:
        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, min(len(batch), os.cpu_count() or 1))) as pool:
            return list(pool.map(lambda job: runner(compile_command(toolchain, job[0], job[1], tree, sysroot,
                                                                    resource)), batch))

    not_alone = {}
    for (arch, unit), (returncode, output) in zip(jobs, compile_jobs(jobs) if jobs else []):
        errors = [line.replace(str(tree) + '/', '') for line in output.splitlines() if ERROR_LINE.match(line)]
        if returncode != 0 and not errors:
            errors = ['exit %d: %s' % (returncode, output.strip().splitlines()[-1] if output.strip() else 'no output')]
        if errors and unit[0] in sdk_files and not sdk_files[unit[0]][2] and not sdk_stands_alone(arch, unit):
            not_alone[sdk_files[unit[0]][0]] = fragments_alone[sdk_files[unit[0]][0]]
            continue
        failures.extend('%s %s: %s' % (arch, names.get(unit[0], unit[0]), error) for error in errors)
    # Each fragment that stands alone no more than its SDK header does is marked, read through a
    # fragment that includes it (one that is itself marked last), and compiled there: the unit
    # the tree census compiles it as.
    for name in sorted(not_alone):
        holders = [holder for holder in marker.includers(files, name) if holder != name and holder not in not_alone]
        if not holders:
            failures.append('<%s>: its SDK header does not compile by itself and no fragment includes it' % name)
            del not_alone[name]
            continue
        key = 'include/' + name
        files[key] = marker.with_marker(files[key], marker.marker_line('not alone', holders[0], name))
        (tree / key).write_text(files[key], encoding='utf-8', newline='\n')
    marked = fragment_jobs(not_alone, 'through-fragments')
    for (arch, unit), (returncode, output) in zip(marked, compile_jobs(marked) if marked else []):
        errors = [line.replace(str(tree) + '/', '') for line in output.splitlines() if ERROR_LINE.match(line)]
        if returncode != 0 and not errors:
            errors = ['exit %d: %s' % (returncode, output.strip().splitlines()[-1] if output.strip() else 'no output')]
        failures.extend('%s %s: %s' % (arch, names.get(unit[0], unit[0]), error) for error in errors)
    return failures


def sugar_spellings(files: dict, sugar: Iterable[str] = ()) -> list:
    """Every line of a header or check we write that names clang's predefined sugar (`__size_t`,
    language_words.json's sugar): clang prints it for a type, and no SDK header declares it. Every
    spelling we write is the SDK's as written."""
    import expansion
    names = sorted(set(sugar) or set(expansion.WORDS['sugar']))
    pattern = re.compile(r'\b(%s)\b' % '|'.join(re.escape(name) for name in names))
    found = []
    for path, text in sorted(files.items()):
        if not (path.startswith('include/') or path.startswith('check/')):
            continue
        for number, line in enumerate(text.split('\n'), 1):
            if pattern.search(line):
                found.append('%s:%d: %s' % (path, number, line.strip()))
    return found


def write_tree(out: pathlib.Path, files: dict) -> None:
    for path, text in sorted(files.items()):
        target = out / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding='utf-8', newline='\n')


def generation_record(run_: 'Run', files: dict, command: list) -> dict:
    root = run_.root
    commit = capture(['git', '-C', str(root), 'rev-parse', 'HEAD'])
    dirty = bool(capture(['git', '-C', str(root), 'status', '--porcelain', '--', 'tools/macos_api']))
    inputs = {}
    for name in sorted(['PIN.json', 'roots.txt', 'sources.json', 'ast_stream.py', 'emit.py', 'fragments.py',
                        'generate.py', 'marker.py', 'model.py', 'probes.py', 'scan.py', 'census.py', 'conditions.py']):
        inputs['tools/macos_api/' + name] = sha256((HERE / name).read_bytes())
    outputs = {path: sha256(text.encode('utf-8')) for path, text in sorted(files.items())}
    # The SDK's own record of the system it describes; xcrun knows only the selected Xcode's SDKs.
    system = plistlib.loads((pathlib.Path(run_.sdk) / 'System/Library/CoreServices/SystemVersion.plist').read_bytes())
    return {
        'method': 'Go method: facts observed by our generator on our own Mac against the installed SDK '
                  '(CrossCompileOSX provenance/policy.json, amendment_4)',
        'sdk_version': system['ProductVersion'], 'sdk_build': system['ProductBuildVersion'],
        'host': {'macos': platform.mac_ver()[0], 'machine': platform.machine()},
        'compiler': capture([run_.toolchain.clang, '--version']).splitlines()[0],
        'generator_commit': commit, 'generator_tree_dirty': dirty,
        'command': ' '.join(command),
        'triples': [run_.toolchain.target(arch) for arch in run_.pin['architectures']],
        'minimum_macos': run_.pin['minimum_macos'],
        'inputs': inputs, 'outputs': outputs,
        'feature_macros': run_.features,
        # What the SDK's conditions were folded with (conditions.py): the compiler tests and
        # __has_include answers per variant (Q2), and the macros taken as undefined (Q6).
        'condition_tests': run_.census_document.get('tests', {}),
        'undefined_macros': run_.census_document.get('undefined', []),
        'x86_64_runtime_observations': 'Rosetta on %s' % platform.machine() if platform.machine() == 'arm64' else 'native',
    }


def check_diffs(out: pathlib.Path, files: dict, differences: list, count: int = 5, lines: int = 80) -> str:
    """Unified diffs of the first `count` differing files, committed against generated, each cut
    at `lines` lines."""
    import difflib
    text = []
    for path in differences[:count]:
        target = out / path
        committed = target.read_text(encoding='utf-8').splitlines(keepends=True) if target.is_file() else []
        diff = list(difflib.unified_diff(committed, files[path].splitlines(keepends=True),
                                         'committed/' + path, 'generated/' + path, n=2))
        text += diff[:lines] + (['... (%d more lines)\n' % (len(diff) - lines)] if len(diff) > lines else [])
    return ''.join(text)


def generate(root: pathlib.Path, work: pathlib.Path, sdk: str, census_path: str = '') -> tuple['Run', dict]:
    run_ = Run(root, work, sdk)
    with run_.stage('census (%s)' % ('read from ' + census_path if census_path else 'run')):
        run_.read_census(census_path)
    with run_.stage('models, graphs and conditions, all variants'):
        run_.build_models()
    with run_.stage('macro classes'):
        run_.classify_macros()
    with run_.stage('macro expansions'):
        run_.expansion_forms()
    with run_.stage('macro values'):
        run_.observe_macros()
    with run_.stage('selection'):
        run_.select()
    with run_.stage('facts'):
        run_.observe()
    with run_.stage('emit and render'):
        files = run_.emit(root / run_.pin['output'])
    return run_, files


# The classes written as a value the probe reads: each must be proved constant (Run.prove_constants).
VALUE_KINDS = ('int', 'enum', 'float', 'string')


def constant_proofs(candidates: dict) -> dict:
    """{name: a file-scope C++ constexpr initializer that compiles only when the macro is a
    compile-time constant of its class}."""
    proofs = {}
    for name, entry in sorted(candidates.items()):
        if entry['kind'] in ('int', 'enum'):
            proofs[name] = 'constexpr __UINT64_TYPE__ stxmac_k_%s = (__UINT64_TYPE__)(%s);' % (name, name)
        elif entry['kind'] == 'float':
            proofs[name] = 'constexpr double stxmac_k_%s = (double)(%s);' % (name, name)
        elif entry['kind'] == 'string':
            proofs[name] = 'constexpr char stxmac_k_%s = (%s)[0];' % (name, name)
    return proofs


# The configuration macros the SDK's headers test (feature_macros): recorded per variant.
FEATURE_MACROS = ('_ANSI_SOURCE', '_POSIX_C_SOURCE', '_XOPEN_SOURCE', '_DARWIN_C_SOURCE', '_NONSTD_SOURCE',
                  '_USE_EXTENDED_LOCALES_', '_FORTIFY_SOURCE', '__DARWIN_C_LEVEL', '__DARWIN_UNIX03',
                  '__DARWIN_64_BIT_INO_T', '__DARWIN_NON_CANCELABLE', '__DARWIN_ONLY_UNIX_CONFORMANCE',
                  '__MAC_OS_X_VERSION_MIN_REQUIRED', '__MAC_OS_X_VERSION_MAX_ALLOWED', '__STDC_VERSION__',
                  '__cplusplus', '__OBJC__', '__has_feature(modules)', '__has_feature(objc_arc)',
                  '__has_feature(bounds_safety)', '__has_ptrcheck')
# Identifiers a macro's body may name that are the language's, not the SDK's.
C_WORDS = {'sizeof', 'void', 'char', 'short', 'int', 'long', 'float', 'double', 'signed', 'unsigned', 'const',
           'volatile', 'struct', 'union', 'enum', 'do', 'while', 'if', 'else', 'return', '__typeof__',
           '__extension__', '__builtin_expect', '_Bool', 'bool'}


def readme_text(features: dict, pin: dict, document: Optional[dict] = None) -> str:
    """The generated tree's README: what it is, and the configuration it holds for: the feature
    macros, the macros its conditions take as undefined (Q6) and the compiler tests and
    __has_include answers they were folded with (Q2)."""
    lines = ['# STXlib\'s macOS declarations (generated)', '',
             'Generated by tools/macos_api/generate.py from facts observed on a Mac against the pinned SDK '
             '(GENERATION.json); regenerate, do not edit.', '',
             '## The configuration it holds for', '',
             'The SDK\'s headers decide some of what they declare by configuration macros. The text here holds '
             'for our pinned configuration only: SDK %s, %s, minimum macOS %s, C, Objective-C, C++ and Objective-C++ as '
             'tools/macos_api compiles them, with no -D of the build\'s own. A macro whose value differs between '
             'those variants is a condition in the text; every other one is fixed at its value below.'
             % (pin['sdk'], ' and '.join(pin['architectures']),
                pin['minimum_macos']), '',
             'A build that sets these macros otherwise (`-D_POSIX_C_SOURCE`, `-D_ANSI_SOURCE`, `-fmodules`, '
             'another deployment target) is outside what this tree describes.', '',
             '| Macro | ' + ' | '.join(sorted(features)) + ' |',
             '|---|' + '---|' * len(features)]
    names = sorted({name for values in features.values() for name in values})
    for name in names:
        cells = []
        for variant in sorted(features):
            value = features[variant].get(name)
            cells.append('undefined' if value is None else ('`%s`' % value if value else 'defined'))
        lines.append('| `%s` | %s |' % (name, ' | '.join(cells)))
    if document:
        lines += ['', '## Macros taken as undefined', '',
                  'The SDK\'s conditions test these macros, which no SDK header defines. The text holds for them '
                  'undefined; a build that defines one is outside what this tree describes.', '']
        lines += ['`%s`' % name for name in document.get('undefined', [])]
        tests = document.get('tests', {})
        keys = sorted({key for found in tests.values() for key in found})
        lines += ['', '## Compiler tests and `__has_include`', '',
                  'The SDK\'s conditions were read with these answers of the pinned compiler and SDK. A build whose '
                  'compiler or include path answers otherwise is outside what this tree describes.', '',
                  '| Test | ' + ' | '.join(sorted(tests)) + ' |', '|---|' + '---|' * len(tests)]
        for key in keys:
            lines.append('| `%s` | %s |' % (key, ' | '.join(tests[variant].get(key, '-') for variant in sorted(tests))))
    return '\n'.join(lines) + '\n'


MACRO_DEFINITION = re.compile(r'^#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)', re.MULTILINE)
# The umbrellas: every fragment, read through them in the order a unit reads them.
KEPT_HEADERS = ('include/stxmac/system.h', 'include/stxmac/frameworks.h')


def kept_paths(files: dict) -> list:
    """The generated headers of ours whose macros a run must keep (lost_macros): the umbrellas and
    every fragment."""
    return sorted(path for path in files if path.startswith('include/stxmac/') and not path.endswith('/supplement.h'))
EMPTY_TYPE = re.compile(r'^macro ([A-Za-z_][A-Za-z0-9_]*): type , not a value we spell$')
# A line that only names a class (the emitter's gap for a class it could not write): no reason.
BARE_CLASS = re.compile(r'^macro ([A-Za-z_][A-Za-z0-9_]*): [a-z][a-z-]*$')


def lost_macros(previous: dict, files: dict, report: list, tokens: set) -> list:
    """Macros the previous tree's headers of ours (stxmac/, fragments included) define that the new ones do not, with no
    reason: no report line names them (an empty type, a failed probe, and a bare class such as
    `macro M: object`, are no reason), and our sources
    still use them. A run that loses one fails, naming them."""
    before = set()
    for path in kept_paths(previous):
        before |= set(MACRO_DEFINITION.findall(previous[path]))
    after = set()
    for path in kept_paths(files):
        after |= set(MACRO_DEFINITION.findall(files[path]))
    reasoned = set()
    word = re.compile(r'[A-Za-z_][A-Za-z0-9_]*')
    for line in report:
        if EMPTY_TYPE.match(line) or BARE_CLASS.match(line):
            continue
        reasoned |= set(word.findall(line))
    return sorted(name for name in before - after if name not in reasoned and name in tokens)


# A definition at the top level: the head of a tagged record that is no declaration (no `;`).
RECORD_HEAD = re.compile(r'^(?:typedef )?(struct|union) (?:STXMAC_BOXABLE )?([A-Za-z_][A-Za-z0-9_]*)\b(?!.*;\s*$)')
BY_VALUE_FIELD = re.compile(r'^\s+(?:const |volatile )*(struct|union) ([A-Za-z_][A-Za-z0-9_]*) [A-Za-z_][A-Za-z0-9_]*'
                            r'(?:\[[^\]]*\])*(?: : \d+)?;$')


def incomplete_fields(files: dict) -> list:
    """Fields of the emitted headers, read through system.h and frameworks.h as a unit reads them
    (each fragment once, where it is first included), whose type is a tagged record by value that
    no earlier text defines: `struct eproc kp_eproc;` with no `struct eproc {` before it. A run that
    writes one fails."""
    defined, missing = set(), []
    seen: set = set()
    for path in KEPT_HEADERS:
        for line in fragments.flatten(files, path, seen).splitlines():
            head = RECORD_HEAD.match(line)
            if head:
                defined.add('%s %s' % (head.group(1), head.group(2)))
            field = BY_VALUE_FIELD.match(line)
            if field:
                tag = '%s %s' % (field.group(1), field.group(2))
                if tag not in defined:
                    missing.append('%s: %s' % (line.strip(), tag))
    return sorted(set(missing))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('--root', default=str(HERE.parents[1]))
    parser.add_argument('--work', default='')
    parser.add_argument('--sdk', default='')
    parser.add_argument('--check', action='store_true')
    parser.add_argument('--census', default='', help='a census.json of the pinned SDK (census.py); run when not given')
    parser.add_argument('--sdk-path', action='store_true', help='print the SDK PIN.json chooses and stop')
    arguments = parser.parse_args()
    if platform.system() != 'Darwin':
        print('generate.py runs on a Mac we own, against the SDK installed there (the Go method)', file=sys.stderr)
        return 2
    if arguments.sdk_path:
        print(pinned_sdk(json.loads((HERE / 'PIN.json').read_text(encoding='utf-8'))['sdk']))
        return 0
    root = pathlib.Path(arguments.root).resolve()
    work = pathlib.Path(arguments.work) if arguments.work else pathlib.Path(tempfile.mkdtemp(prefix='stxmac-'))
    work.mkdir(parents=True, exist_ok=True)
    pin = json.loads((HERE / 'PIN.json').read_text(encoding='utf-8'))
    run_, files = generate(root, work, arguments.sdk or pin['sdk'], arguments.census)
    out = root / pin['output']
    previous = {}
    if (out / 'include/stxmac').is_dir():
        for path in sorted((out / 'include/stxmac').rglob('*.h')):
            previous[str(path.relative_to(out))] = path.read_text(encoding='utf-8')
    lost = lost_macros(previous, files, run_.report, run_.tokens)
    if lost:
        print('generate: %d macros the previous tree emitted are gone with no reason in the report: %s'
              % (len(lost), ' '.join(lost)), file=sys.stderr)
        return 1
    unmeasured = run_.records_without_layout()
    if unmeasured:
        print('generate: %d emitted records have no layout facts (their probes did not compile):\n  %s'
              % (len(unmeasured), '\n  '.join(unmeasured)), file=sys.stderr)
        return 1
    if run_.coverage_failures:
        print('generate: %d census rows have no rule (macos-census-rules.md):\n  %s'
              % (len(run_.coverage_failures), '\n  '.join(run_.coverage_failures)), file=sys.stderr)
        return 1
    if run_.form_failures:
        print('generate: %d macros our sources name have no form of ours (Q9):\n  %s'
              % (len(run_.form_failures), '\n  '.join(run_.form_failures)), file=sys.stderr)
        return 1
    if run_.fragment_failures:
        print('generate: %d fragment guards failed (a name where the SDK does not declare it, or out of order):\n  %s'
              % (len(run_.fragment_failures), '\n  '.join(run_.fragment_failures)), file=sys.stderr)
        return 1
    incomplete = incomplete_fields(files)
    if incomplete:
        print('generate: %d fields have a record type by value that is defined nowhere before them:\n  %s'
              % (len(incomplete), '\n  '.join(incomplete)), file=sys.stderr)
        return 1
    sugar = sugar_spellings(files)
    if sugar:
        print('generate: %d lines spell a type with clang sugar, which no SDK header declares:\n  %s'
              % (len(sugar), '\n  '.join(sugar[:200])), file=sys.stderr)
        return 1
    supplement_path = out / 'include/stxmac/supplement.h'
    system = plistlib.loads((pathlib.Path(run_.sdk) / 'System/Library/CoreServices/SystemVersion.plist').read_bytes())
    wrappers = run_.header_languages()
    fragments_alone = run_.fragment_languages()
    with run_.stage('the tree compiled (%s, %d public headers and %d fragments each by itself)'
                    % (', '.join(unit[0] for unit in COMPILE_UNITS), len(wrappers), len(fragments_alone))):
        compile_failures = compile_tree(run_.toolchain, run_.pin['architectures'], system['ProductVersion'], files,
                                        work / 'compile-tree',
                                        supplement_path.read_bytes() if supplement_path.is_file() else None,
                                        wrappers=wrappers, fragments_alone=fragments_alone, sdk=str(run_.sdk))
    if compile_failures:
        # The count per architecture and unit first: the lines below stop at 300.
        counts: dict = {}
        for line in compile_failures:
            unit = line.split(': ', 1)[0]
            # The headers compiled by themselves count by architecture and language.
            unit = re.sub(r' <[^>]*> alone ', ' alone ', unit)
            counts[unit] = counts.get(unit, 0) + 1
        print('generate: %d errors compiling the generated tree (kept under %s): %s\n  %s'
              % (len(compile_failures), work / 'compile-tree',
                 ', '.join('%s %d' % item for item in sorted(counts.items())),
                 '\n  '.join(compile_failures[:300])), file=sys.stderr)
        return 1
    command = ['python3', '-I', 'tools/macos_api/generate.py'] + (['--check'] if arguments.check else [])
    if arguments.check:
        differences = []
        for path, text in sorted(files.items()):
            target = out / path
            if not target.is_file() or target.read_text(encoding='utf-8') != text:
                differences.append(path)
        committed = sorted(str(path.relative_to(out)) for path in out.rglob('*') if path.is_file()
                           and path.name not in ('GENERATION.json', 'supplement.h'))
        extra = sorted(set(committed) - set(files))
        for path in differences:
            print('differs: %s' % path)
        for path in extra:
            print('not generated: %s' % path)
        if differences or extra:
            # The generated tree stays under --work, and the first differences print as diffs, so
            # a failed check needs no second run to be read.
            kept = work / 'check-output'
            if kept.exists():
                shutil.rmtree(kept)
            write_tree(kept, files)
            print('generate: the generated tree is kept under %s' % kept)
            sys.stdout.write(check_diffs(out, files, differences))
        return 1 if differences or extra else 0
    generated_dirs = [out / 'include', out / 'check', out / 'frameworks']
    supplement = (out / 'include/stxmac/supplement.h').read_bytes() if (out / 'include/stxmac/supplement.h').is_file() else None
    for directory in generated_dirs:
        if directory.exists():
            shutil.rmtree(directory)
    write_tree(out, files)
    if supplement is not None:
        (out / 'include/stxmac/supplement.h').write_bytes(supplement)
    record = generation_record(run_, files, command)
    (out / 'GENERATION.json').write_text(json.dumps(record, indent=1, sort_keys=True) + '\n', encoding='utf-8',
                                         newline='\n')
    print('generate: %d files under %s; %d report lines' % (len(files), out, len(run_.report)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
