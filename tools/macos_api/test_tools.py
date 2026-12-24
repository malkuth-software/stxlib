#!/usr/bin/env python3
"""Unit tests of the macOS API generator's rules on small synthetic data.

Usage:
  python3 -I tools/macos_api/test_tools.py

Needs no SDK, no compiler and no Mac: each test feeds the readers and
emitters text written here (a dump fragment, a preprocessor listing, an
objdump listing). The whole generator is checked by `generate.py --check`
on the M4 and by facts_check.mm on both sides; these tests pin the rules
those checks rely on, each over a class of inputs, not one case.
"""

import json
import math
import pathlib
import os
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import ast_stream  # noqa: E402
import emit  # noqa: E402
import generate  # noqa: E402
import link_by_name  # noqa: E402
import model  # noqa: E402
import probes  # noqa: E402
import scan  # noqa: E402


def dump(nodes: list) -> str:
    """A translation unit in clang's pretty-printed JSON layout (indent 2)."""
    return json.dumps({'id': '0x1', 'kind': 'TranslationUnitDecl', 'inner': nodes}, indent=2)


def record(name: str, fields: list, file: str = '', record_id: str = '0x10') -> dict:
    node = {'id': record_id, 'kind': 'RecordDecl', 'name': name, 'tagUsed': 'struct', 'completeDefinition': True,
            'inner': [{'kind': 'FieldDecl', 'name': field, 'type': {'qualType': spelling}} for field, spelling in fields]}
    if file:
        node['loc'] = {'file': file, 'line': 1}
    return node


class StreamTests(unittest.TestCase):
    def test_spans_cover_every_top_level_node(self):
        nodes = [record('a', [('x', 'int')], record_id='0x%x' % index) for index in range(1, 40)]
        text = dump(nodes)
        spans = list(ast_stream.top_level_spans(text))
        self.assertEqual(len(spans), len(nodes))
        for (begin, end), node in zip(spans, nodes):
            self.assertEqual(json.loads(text[begin:end])['id'], node['id'])

    def test_elided_file_follows_the_last_written_location(self):
        # clang writes `file` only when it changes; nodes after it belong to that file, and an
        # includedFrom block never changes the state.
        nodes = [record('a', [('x', 'int')], '/sdk/usr/include/a.h', '0x2'),
                 record('b', [('y', 'int')], '', '0x3'),
                 {'id': '0x4', 'kind': 'TypedefDecl', 'name': 't', 'type': {'qualType': 'int'},
                  'loc': {'file': '/sdk/usr/include/c.h', 'includedFrom': {'file': '/sdk/usr/include/a.h'}}},
                 record('d', [('z', 'int')], '', '0x5')]
        found = [(node['name'], file) for node, file in ast_stream.iter_nodes(dump(nodes), model.Model.wants)]
        self.assertEqual(found, [('a', '/sdk/usr/include/a.h'), ('b', '/sdk/usr/include/a.h'),
                                 ('t', '/sdk/usr/include/c.h'), ('d', '/sdk/usr/include/c.h')])

    def test_extern_c_children_are_read(self):
        nodes = [{'id': '0x9', 'kind': 'LinkageSpecDecl', 'language': 'C',
                  'loc': {'file': '/sdk/usr/include/e.h'},
                  'inner': [{'id': '0xa', 'kind': 'FunctionDecl', 'name': 'f', 'type': {'qualType': 'int (void)'}}]}]
        found = [(node['name'], file) for node, file in ast_stream.iter_nodes(dump(nodes), model.Model.wants)]
        self.assertEqual(found, [('f', '/sdk/usr/include/e.h')])


class ClassTests(unittest.TestCase):
    def test_a_definition_wins_over_every_forward_declaration(self):
        # clang writes the superclass on each @class of a class the header set defines.
        forward = {'id': '0x1', 'kind': 'ObjCInterfaceDecl', 'name': 'C', 'super': {'name': 'NSObject'}}
        definition = dict(forward, id='0x2', inner=[{'kind': 'ObjCTypeParamDecl', 'name': 'T'},
                                                    {'kind': 'ObjCMethodDecl', 'name': 'count', 'instance': True,
                                                     'returnType': {'qualType': 'int'}}])
        for order in ([forward, definition], [definition, forward]):
            built = model.Model()
            for node in order:
                built.add(node, '/sdk/usr/include/c.h')
            self.assertEqual([item['name'] for item in built.classes['C']['type_parameters']], ['T'])
            self.assertEqual(len(built.classes['C']['methods']), 1)

    def test_category_members_use_the_class_names_of_type_parameters(self):
        def class_node(kind, parameter, **more):
            method = {'kind': 'ObjCMethodDecl', 'name': 'first', 'instance': True,
                      'returnType': {'qualType': parameter + ' *'}}
            return dict({'kind': kind, 'inner': [{'kind': 'ObjCTypeParamDecl', 'name': parameter}, method]}, **more)
        built = model.Model()
        built.add(class_node('ObjCInterfaceDecl', 'Item', id='0x1', name='C'), '/sdk/c.h')
        built.add(class_node('ObjCCategoryDecl', 'T', id='0x2', name='More', interface={'name': 'C'}), '/sdk/c.h')
        self.assertEqual(built.categories[0]['methods'][0]['returns'], 'Item *')


class TypeTests(unittest.TestCase):
    def test_nullability_never_survives(self):
        for spelling in ('NSString * _Nonnull', 'id _Nullable', 'void (^ _Nullable)(BOOL)', 'char *_Null_unspecified *',
                         'NSArray<NSString *> * _Nullable_result'):
            cleaned = model.clean_type(spelling)
            for word in ('_Nonnull', '_Nullable', '_Null_unspecified'):
                self.assertNotIn(word, cleaned)

    def test_references_name_tags_and_typedefs_not_keywords(self):
        tags, names = model.type_references('const struct stat *restrict')
        self.assertEqual(tags, {('struct', 'stat')})
        self.assertNotIn('const', names)
        self.assertNotIn('restrict', names)
        tags, names = model.type_references('void (*)(int, siginfo_t *, void *)')
        self.assertIn('siginfo_t', names)
        self.assertNotIn('void', names)
        self.assertNotIn('int', names)

    def test_declarators_compose_every_shape(self):
        cases = {
            ('int', 'x'): 'int x',
            ('char *', 'p'): 'char *p',
            ('char[16]', 'a'): 'char a[16]',
            ('unsigned int[2][3]', 'm'): 'unsigned int m[2][3]',
            ('void (*)(int)', 'h'): 'void (*h)(int)',
            ('void (^)(BOOL)', 'b'): 'void (^b)(BOOL)',
            ('int (*)(void (*)(int), int)', 'g'): 'int (*g)(void (*)(int), int)',
            ('void (*(*)(int))(int)', 'w'): '__typeof__(void (*(*)(int))(int)) w',
        }
        for (spelling, name), expected in cases.items():
            self.assertEqual(emit.declarator(spelling, name), expected)

    def test_function_declarators_spell_empty_lists_void(self):
        self.assertEqual(emit.function_declarator('int ()', 'f'), 'int f(void)')
        self.assertEqual(emit.function_declarator('char *(const char *, int)', 'g'), 'char *g(const char *, int)')
        self.assertEqual(emit.function_declarator('void (*(int))(int)', 's'), '__typeof__(void (*(int))(int)) s')


class LiteralTests(unittest.TestCase):
    def test_integer_literals_round_trip_through_python(self):
        for value, canonical in ((0, 'int'), (-1, 'int'), (2147483647, 'int'), (-2147483648, 'int'),
                                 (4294967295, 'unsigned int'), (-9223372036854775808, 'long long'),
                                 (18446744073709551615, 'unsigned long long'), (255, 'unsigned char')):
            text = emit.int_literal(value, canonical)
            stripped = text.strip('()').rstrip('uUlL')
            if '-' in stripped and ' - ' in stripped:
                left, right = stripped.split(' - ')
                parsed = int(left.rstrip('uUlL'), 0) - int(right.rstrip('uUlL'), 0)
            else:
                parsed = int(stripped, 0)
            self.assertEqual(parsed, value, text)

    def test_float_literals_keep_every_bit(self):
        import struct
        for number in (0.0, -0.0, 1.0, 0.1, 1e300, 5e-324, 3.4028234663852886e38):
            bits = struct.pack('>d', number).hex()
            text = emit.float_literal(bits, 'double')
            self.assertEqual(float.fromhex(text.strip('()').rstrip('fF')), number, text)
        self.assertIn('__builtin_inf', emit.float_literal(struct.pack('>d', float('inf')).hex(), 'double'))
        self.assertIn('__builtin_nan', emit.float_literal('7ff8000000000000', 'double'))

    def test_string_literals_escape_everything_unprintable(self):
        data = bytes(range(0, 256)) + b'\x00'
        text = emit.string_literal(data)
        self.assertTrue(text.startswith('"') and text.endswith('"'))
        self.assertNotIn('\n', text)


class SelectionTests(unittest.TestCase):
    def built(self) -> model.Model:
        result = model.Model()
        result.add(record('stat', [('st_mode', 'mode_t'), ('st_dev', 'dev_t')]), '/sdk/usr/include/sys/stat.h')
        for name, spelling in (('mode_t', '__darwin_mode_t'), ('__darwin_mode_t', '__uint16_t'),
                               ('__uint16_t', 'unsigned short'), ('dev_t', '__int32_t'), ('__int32_t', 'int'),
                               ('unused_t', 'int')):
            result.add({'kind': 'TypedefDecl', 'name': name, 'type': {'qualType': spelling}}, '/sdk/usr/include/t.h')
        result.add({'kind': 'FunctionDecl', 'name': 'stat', 'type': {'qualType': 'int (const char *, struct stat *)'}},
                   '/sdk/usr/include/sys/stat.h')
        return result

    def test_closure_follows_types_and_stops_there(self):
        selection = model.select(self.built(), {'stat'})
        self.assertIn('stat', selection.functions)
        self.assertIn('struct stat', selection.records)
        self.assertTrue({'mode_t', '__darwin_mode_t', '__uint16_t', 'dev_t', '__int32_t'} <= selection.typedefs)
        self.assertNotIn('unused_t', selection.typedefs)

    def test_member_filter_keeps_only_used_selectors(self):
        member = {'selector': 'initWithFrame:', 'instance': True}
        self.assertTrue(model.member_wanted(member, {'initWithFrame'}))
        self.assertFalse(model.member_wanted(member, {'initWithCoder'}))
        prop = {'name': 'hidden', 'getter': 'isHidden', 'setter': ''}
        self.assertTrue(model.member_wanted(prop, {'setHidden'}))
        self.assertTrue(model.member_wanted(prop, {'isHidden'}))


class MergeTests(unittest.TestCase):
    def test_conditions_name_exactly_the_variants_that_differ(self):
        variants = {}
        for arch, language in emit.VARIANTS:
            blocks = {}
            same = emit.Block('typedef', 'same_t', 'typedef int same_t;')
            arch_only = emit.Block('typedef', 'long_t', 'typedef %s long_t;' % ('long' if arch == 'arm64' else 'long long'))
            blocks[same.key] = same
            blocks[arch_only.key] = arch_only
            if language == 'objc':
                objc = emit.Block('class', 'NSObject', '@interface NSObject\n@end')
                blocks[objc.key] = objc
            variants[(arch, language)] = blocks
        text = '\n'.join(emit.merge(variants)['system'])
        self.assertIn('typedef int same_t;', text)
        self.assertNotIn('#if defined(__aarch64__)\ntypedef int same_t', text)
        self.assertIn('#if defined(__aarch64__)\ntypedef long long_t;\n#elif defined(__x86_64__)\ntypedef long long long_t;', text)
        self.assertIn('#if defined(__OBJC__)\n@interface NSObject', text)

    def test_order_puts_every_dependency_first(self):
        blocks = {}
        for index in range(30):
            deps = {('typedef', 't%02d' % (index - 1))} if index else set()
            block = emit.Block('typedef', 't%02d' % index, 'typedef t%02d;' % index, deps)
            blocks[block.key] = block
        order = emit.topological(dict(reversed(list(blocks.items()))))
        self.assertEqual(order, sorted(blocks))

    def test_forbidden_text_refuses_sdk_paths(self):
        for text in ('/Applications/Xcode.app/x', 'MacOSX15.sdk/usr', '(anonymous struct at x.h:1)'):
            with self.assertRaises(ValueError):
                emit.check_text(text)


class ProbeOutputTests(unittest.TestCase):
    def test_macro_listing_records_the_defining_header(self):
        text = '\n'.join(['# 1 "/sdk/usr/include/sys/errno.h" 1 3 4', '#define EPERM 1', '#define WEXITSTATUS(x) 0',
                          '# 3 "/sdk/usr/include/stdio.h" 2', '#define EOF (-1)'])
        found = probes.parse_macro_definitions(text)
        self.assertEqual(found['EPERM'], {'file': '/sdk/usr/include/sys/errno.h', 'function_like': False})
        self.assertTrue(found['WEXITSTATUS']['function_like'])
        self.assertEqual(found['EOF']['file'], '/sdk/usr/include/stdio.h')

    def test_failing_lines_name_only_the_trial_file(self):
        stderr = '\n'.join(['/w/trial.mm:12:5: error: use of undeclared identifier', '/sdk/x.h:3:1: error: other',
                            '/w/trial.mm:14:1: fatal error: too many errors'])
        self.assertEqual(probes.failing_lines(stderr, 'trial.mm'), {12, 14})

    def test_values_parse_every_kind(self):
        text = '\n'.join(['macro:A\tint\t0\t5', 'macro:B\tint\t1\t18446744073709551615', 'macro:C\tfloat\t3ff0000000000000',
                          'macro:D\tstring\t616200', 'macro:E\tpointer\t4096\t__stdoutp\t0', 'form:F\tbytes\t0a0b'])
        values = probes.parse_values(text)
        self.assertEqual(values['macro:A'], ('int', 5))
        self.assertEqual(values['macro:B'], ('int', -1))
        self.assertEqual(values['macro:D'], ('string', b'ab\x00'))
        self.assertEqual(values['macro:E'], ('pointer', 4096, '__stdoutp', 0))
        self.assertEqual(values['form:F'], ('bytes', b'\x0a\x0b'))

    def test_binds_map_symbols_to_library_short_names(self):
        text = '\n'.join(['Bind table:', 'segment  section  address  type  addend dylib  symbol',
                          '__DATA_CONST __got 0x100004000 pointer 0 libSystem _stat$INODE64',
                          '__DATA __objc_classrefs 0x100008000 pointer 0 AppKit _OBJC_CLASS_$_NSView',
                          'Lazy bind table:', 'segment  section  address  dylib  symbol',
                          '__DATA __la_symbol_ptr 0x100008010 libobjc _objc_msgSend'])
        binds = probes.parse_binds(text)
        self.assertEqual(binds, {'_stat$INODE64': 'libSystem', '_OBJC_CLASS_$_NSView': 'AppKit',
                                 '_objc_msgSend': 'libobjc'})
        self.assertEqual(probes.library_short_name('/usr/lib/libobjc.A.dylib'), 'libobjc')
        self.assertEqual(probes.library_short_name('/usr/lib/libSystem.B.dylib'), 'libSystem')
        self.assertEqual(probes.library_short_name('/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit'),
                         'AppKit')

    def test_encodings_lose_offsets_keep_types(self):
        self.assertEqual(probes.strip_offsets('v24@0:8@16'), 'v@:@')
        self.assertEqual(probes.strip_offsets('{CGRect={CGPoint=dd}{CGSize=dd}}16@0:8'), '{CGRect={CGPoint=dd}{CGSize=dd}}@:')
        self.assertEqual(probes.strip_offsets('v32@0:8[4i]16b3'), 'v@:[4i]b3')


class FormTests(unittest.TestCase):
    def check_family(self, function, expected_kind):
        outputs = [function(x) for x in range(65536)]
        solved = generate.solve_field_function(outputs)
        self.assertIsNotNone(solved)
        shift, mask, kind, values = solved
        self.assertEqual(kind, expected_kind)
        text = generate.field_form_text('F', 'int', solved)
        expression = text.split(' ', 2)[2]
        for x in range(0, 65536, 97):
            got = eval(expression.replace('(int)', '').replace('stxmac_x', str(x))
                       .replace('||', ' or ').replace('&&', ' and '))
            self.assertEqual(int(got), outputs[x], (text, x))

    def test_wait_status_family(self):
        self.check_family(lambda x: int((x & 0o177) == 0), 'is')
        self.check_family(lambda x: (x >> 8) & 0xff, 'bits')
        self.check_family(lambda x: x & 0o177, 'bits')
        self.check_family(lambda x: int((x & 0o177) != 0o177 and (x & 0o177) != 0), 'not')

    def test_file_type_family(self):
        for kind in (0o040000, 0o100000, 0o120000, 0o020000, 0o060000, 0o010000, 0o140000):
            self.check_family(lambda x, kind=kind: int((x & 0o170000) == kind), 'is')

    def test_bit_sets_hold_only_when_every_index_is_its_own_bit(self):
        identity = b''.join(index.to_bytes(2, 'little') for index in range(1024))
        swapped = b''.join((index ^ 24).to_bytes(2, 'little') for index in range(1024))
        for name in ('FD_SET', 'FD_CLR', 'FD_ISSET'):
            form = generate.FORMS[name]
            text = generate.bitset_text(name, form, identity)
            self.assertTrue(text.startswith('#define %s(' % name))
            self.assertIn('stxmac_i < 8 * sizeof(struct fd_set)', text)
            self.assertEqual(generate.bitset_text(name, form, swapped), '')
            self.assertEqual(generate.bitset_text(name, form, identity[:-2] + b'\xff\xff'), '')
        self.assertTrue(generate.bitset_text('FD_ZERO', generate.FORMS['FD_ZERO'], bytes(128)))
        self.assertEqual(generate.bitset_text('FD_ZERO', generate.FORMS['FD_ZERO'], bytes(127) + b'\x01'), '')

    def test_classification_follows_the_standard_on_every_sample(self):
        for name, form in generate.FORMS.items():
            if form['family'] != 'classify':
                continue
            answers = bytearray()
            for sample in generate.CLASSIFY_SAMPLES:
                value = struct.unpack('<d', struct.pack('<Q', sample))[0]
                answers.append({'isnan': math.isnan(value), 'isinf': math.isinf(value), 'isfinite': math.isfinite(value),
                                'isnormal': math.isfinite(value) and abs(value) >= sys.float_info.min,
                                'signbit': math.copysign(1.0, value) < 0}[name])
            self.assertIn(form['builtin'], generate.classify_text(name, form, bytes(answers)))
            for index in range(len(answers)):
                wrong = bytearray(answers)
                wrong[index] ^= 1
                self.assertEqual(generate.classify_text(name, form, bytes(wrong)), '')

    def test_label_forms_spell_the_observed_symbol_and_nothing_else(self):
        function = generate.PROBE_FUNCTION % 3
        for suffix in ('', '$UNIX2003', '$NOCANCEL$UNIX2003', '$INODE64'):
            observed = generate.label_suffix('_' + function + suffix, function)
            self.assertEqual(observed, suffix)
            text = generate.label_text('__DARWIN_ALIAS_C', observed)
            self.assertTrue(text.startswith('#define __DARWIN_ALIAS_C(stxmac_symbol) __asm("_" #stxmac_symbol'), text)
            literal = text.split('#stxmac_symbol', 1)[1].rstrip(')')
            self.assertEqual(eval(literal) if literal.strip() else '', suffix, text)
        for symbol in ('__Z18stxmac_declared_3v', '_other', '_' + function[:-1]):
            self.assertIsNone(generate.label_suffix(symbol, function), symbol)

    def test_linkage_pair_opens_c_linkage_only_in_cxx(self):
        lines = generate.linkage_text('__BEGIN_DECLS', '__END_DECLS').split('\n')
        cxx, c = lines[1:3], lines[4:6]
        self.assertEqual(cxx, ['#define __BEGIN_DECLS extern "C" {', '#define __END_DECLS }'])
        self.assertEqual(c, ['#define __BEGIN_DECLS', '#define __END_DECLS'])
        self.assertEqual((lines[0], lines[3], lines[6]), ('#ifdef __cplusplus', '#else', '#endif'))

    def test_declared_symbols_table_keeps_the_declaration_order(self):
        declarations = [('extern "C" void stxmac_declared_%d(void) M(stxmac_declared_%d);' % (i, i),
                         'stxmac_declared_%d' % i) for i in range(3)]
        text = probes.declared_symbols_source(pathlib.Path('/w/umbrella.h'), declarations)
        references = [line.strip() for line in text.splitlines() if line.strip().startswith('(const void *)&')]
        self.assertEqual(references, ['(const void *)&stxmac_declared_%d,' % i for i in range(3)])
        relocations = {'__DATA,__const': [(16, '_c'), (0, '_a'), (8, '_b')], '__TEXT,__text': [(0, '_x')]}
        self.assertEqual(probes.table_symbols(relocations, 3), ['_a', '_b', '_c'])
        with self.assertRaises(probes.ProbeError):
            probes.table_symbols(relocations, 2)

    def test_no_form_for_arithmetic(self):
        self.assertIsNone(generate.solve_field_function([(x * 3) & 0xffff for x in range(65536)]))


class ScanTests(unittest.TestCase):
    def test_comments_and_literals_name_nothing(self):
        text = 'int a; // NSView\n/* NSWindow */ char *s = "NSButton"; id t = @"NSMenu"; char c = \'x\';\nNSApp;'
        names = set(scan.IDENTIFIER.findall(scan.strip_comments_and_strings(text)))
        self.assertTrue({'a', 'NSApp', 's', 't', 'c'} <= names)
        self.assertFalse({'NSView', 'NSWindow', 'NSButton', 'NSMenu'} & names)

    def test_facing_files(self):
        for path in ('src/host/macos/window.mm', 'src/platform/darwin/x.cpp', 'src/io/file_posix.cpp',
                     'src/io/kqueue/loop.cpp'):
            self.assertTrue(scan.facing_by_path(path), path)
        for path in ('src/host/windows/window.cpp', 'src/io/file_linux.cpp', 'src/web/x.cpp'):
            self.assertTrue(scan.other_platform(path), path)
        self.assertEqual(scan.system_includes('#include <stdio.h>\n#include <stxlib/x.h>\n#import <AppKit/AppKit.h>\n'
                                              '#include <vector>\n', ['stxlib/']), ['stdio.h', 'AppKit/AppKit.h'])

    def test_every_file_of_a_marked_source_faces(self):
        with tempfile.TemporaryDirectory() as folder:
            git = ['git', '-C', folder, '-c', 'user.name=t', '-c', 'user.email=t@example.invalid']
            pathlib.Path(folder, 'plain.c').write_text('#include "own.h"\nint reached_indirectly;\n', encoding='utf-8')
            for command in (['init', '-q'], ['add', '-A'], ['commit', '-q', '--no-gpg-sign', '-m', 'x']):
                subprocess.run(git + command, check=True, capture_output=True)
            source = {'name': 'no_such_override', 'path': folder, 'revision': 'HEAD', 'roots': []}
            self.assertNotIn('reached_indirectly', scan.scan({'sources': [source]})[1])
            self.assertIn('reached_indirectly', scan.scan({'sources': [dict(source, every_file=True)]})[1])

    def test_sanitizer_roots_are_what_the_build_compiles_less_other_systems(self):
        with tempfile.TemporaryDirectory() as folder:
            root = pathlib.Path(folder, 'llvm')
            files = {
                'interception/interception.h': '#include <sys/cdefs.h>\n',
                'interception/interception_mac.cpp': '#include <mach/mach.h>\n',
                'interception/interception_linux.h': '#include <link.h>\n',
                'interception/interception_win.cpp': '#include <windows.h>\n',
                'interception/unlisted.cpp': '#include <never.h>\n',
                'asan/asan_mac.cpp': '#include <sanitizer/asan_interface.h>\n#include <dlfcn.h>\nint used_by_asan;\n',
                'asan/asan_flags.inc': '#include <stdio.h>\n',
                'asan/asan_fuchsia.cpp': '#include <zircon/syscalls.h>\n',
                'asan/nested/asan_x.h': '#include <pthread.h>\n',
                # compiler-rt's own, found in the include path or the runtime's directory: never system headers.
                'asan/asan_internal.h': '#include <sanitizer_common/sanitizer_atomic.h>\n#include <asan_flags.h>\n'
                                        '#include <interception.h>\n#include <sanitizer/common_interface_defs.h>\n'
                                        '#if defined(__linux__)\n#include <linux/futex.h>\n#endif\n',
                'asan/asan_flags.h': '',
                'sanitizer_common/sanitizer_atomic.h': '',
            }
            for name, text in files.items():
                path = root / 'compiler-rt/lib' / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text, encoding='utf-8')
            interface = root / 'compiler-rt/include/sanitizer/common_interface_defs.h'
            interface.parent.mkdir(parents=True)
            interface.write_text('', encoding='utf-8')
            script = pathlib.Path(folder, 'build_sanitizers.py')
            script.write_text(
                'import pathlib, re\n'
                "INCLUDE_DIRECTORIES = ('compiler-rt/lib', 'compiler-rt/include')\n"
                "RUNTIMES = {'asan': [('interception', 'CMakeLists.txt', []), ('asan', 'CMakeLists.txt', [])]}\n"
                "NOT_FOR_MACOS = re.compile(r'(_win|_fuchsia)[^/]*$')\n"
                'def sources_of(lib, runtime, arch):\n'
                "    names = ['interception/interception_mac.cpp', 'interception/interception_win.cpp', 'asan/asan_mac.cpp',\n"
                "             'asan/asan_fuchsia.cpp']\n"
                '    return [(str(lib / name), False) for name in names]\n', encoding='utf-8')
            chosen = scan.sanitizer_files(root, script, ['arm64'])
            self.assertEqual(sorted(chosen), sorted('compiler-rt/lib/' + name for name in (
                'interception/interception.h', 'interception/interception_mac.cpp', 'asan/asan_mac.cpp',
                'asan/asan_flags.inc', 'asan/nested/asan_x.h', 'asan/asan_internal.h', 'asan/asan_flags.h')))
            (root / 'libcxx/src').mkdir(parents=True)
            source = {'name': 'no_such_override', 'path': str(root), 'roots': ['libcxx/src'],
                      'sanitizer_roots': str(script)}
            headers, names = scan.scan({'sources': [source], 'first_party': []}, ['arm64'])
            # A guarded include of another system's header resolves nowhere: it stays asked for, and
            # the generator reports it as not in the SDK.
            self.assertTrue({'sys/cdefs.h', 'mach/mach.h', 'dlfcn.h', 'stdio.h', 'pthread.h', 'linux/futex.h'}
                            <= headers, headers)
            self.assertFalse({'link.h', 'windows.h', 'never.h', 'zircon/syscalls.h', 'sanitizer_common/sanitizer_atomic.h',
                              'asan_flags.h', 'interception.h', 'sanitizer/common_interface_defs.h'} & headers, headers)
            # sanitizer/asan_interface.h is absent from this tree's compiler-rt/include: it stays asked for.
            self.assertIn('sanitizer/asan_interface.h', headers)
            self.assertIn('used_by_asan', names)

    def test_roots_round_trip(self):
        with tempfile.TemporaryDirectory() as folder:
            path = pathlib.Path(folder) / 'roots.txt'
            path.write_text(scan.roots_text({'b.h', 'a.h'}, {'y', 'x'}), encoding='utf-8')
            self.assertEqual(scan.read_roots(path), ({'a.h', 'b.h'}, {'x', 'y'}))


class ConsumerRequestTests(unittest.TestCase):
    TABLE = {
        'libraries': {'/usr/lib/libSystem.B.dylib': {'compatibility_version': '1.0.0', 'current_version': '1351.0.0'},
                      '/usr/lib/libobjc.A.dylib': {'compatibility_version': '1.0.0', 'current_version': '228.0.0'},
                      '/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit':
                          {'compatibility_version': '45.0.0', 'current_version': '2575.0.0'}},
        'symbols': {'arm64': {'_stat': '/usr/lib/libSystem.B.dylib', '_objc_msgSend': '/usr/lib/libobjc.A.dylib',
                              '_OBJC_CLASS_$_NSView': '/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit',
                              '_OBJC_METACLASS_$_NSView': '/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit'},
                    'x86_64': {}},
        'frameworks': {'AppKit': '/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit'},
    }

    def test_request_lists_only_what_the_objects_import(self):
        requests, unmapped = link_by_name.requests(self.TABLE, 'arm64', {'_stat', '_OBJC_CLASS_$_NSView',
                                                                           '_objc_msgSend$initWithFrame:', '_unknown'})
        self.assertEqual(unmapped, ['_unknown'])
        self.assertEqual(sorted(requests), sorted(['/usr/lib/libSystem.B.dylib', '/usr/lib/libobjc.A.dylib',
                                                   '/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit']))
        appkit = requests['/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit']
        self.assertEqual(appkit['classes'], ['NSView'])
        self.assertEqual(appkit['symbols'], [])
        self.assertEqual(requests['/usr/lib/libobjc.A.dylib']['symbols'], ['_objc_msgSend'])

    def test_tbd_names_the_library_and_nothing_more(self):
        text = link_by_name.tbd_text('/usr/lib/libSystem.B.dylib', self.TABLE['libraries']['/usr/lib/libSystem.B.dylib'],
                                     'arm64', {'symbols': ['_stat'], 'classes': []}, '14.0')
        self.assertIn('install-name:    \'/usr/lib/libSystem.B.dylib\'', text)
        self.assertIn('arm64-macos', text)
        self.assertIn('_stat', text)
        self.assertTrue(text.startswith('--- !tapi-tbd\n'))
        self.assertTrue(text.rstrip().endswith('...'))

    def test_a_link_can_bind_every_system_function_and_only_the_used_ones_of_the_rest(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            paths, unmapped = link_by_name.write_requests(self.TABLE, 'arm64', '14.0', pathlib.Path(folder),
                                                          {'_objc_msgSend'})
            texts = {pathlib.Path(path).name.split('-')[0]: pathlib.Path(path).read_text(encoding='utf-8')
                     for path in paths}
        self.assertEqual((sorted(texts), unmapped), (['libSystem.B.dylib', 'libobjc.A.dylib'], []))
        self.assertIn('_stat', texts['libSystem.B.dylib'])

    def test_a_library_stub_lists_all_of_that_library_only(self):
        text = link_by_name.library_stub(self.TABLE, 'arm64', 'AppKit', '14.0')
        self.assertIn("install-name:    '/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit'", text)
        self.assertIn("objc-classes:    [ 'NSView' ]", text)
        self.assertNotIn('_stat', text)
        with self.assertRaises(SystemExit):
            link_by_name.library_stub(self.TABLE, 'arm64', 'libmissing.dylib', '14.0')

    def test_only_a_root_class_keeps_its_fields(self) -> None:
        built = model.Model()
        field = {'kind': 'ObjCIvarDecl', 'name': 'isa', 'type': {'qualType': 'Class'}}
        # clang writes a root class's `super` as a reference without a name.
        for name, above in (('Root', {'id': '0x0'}), ('Below', {'id': '0x1', 'kind': 'ObjCInterfaceDecl', 'name': 'Root'})):
            built.add({'kind': 'ObjCInterfaceDecl', 'name': name, 'super': above, 'inner': [field]},
                      '/usr/include/objc/NSObject.h')
        self.assertEqual(built.classes['Root']['ivars'], [('isa', 'Class')])
        self.assertEqual(built.classes['Below']['ivars'], [])

    def test_inputs_however_they_reach_the_linker(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            paths = {}
            for name in ('plain.o', 'libwhole.a', 'libjoined.a', 'libnamed.a'):
                paths[name] = os.path.join(folder, name)
                pathlib.Path(paths[name]).write_bytes(b'')
            command = ['clang++', '-o', 'program.o', paths['plain.o'], '-Xlinker', '-force_load', '-Xlinker',
                       paths['libwhole.a'], '-Wl,-force_load,' + paths['libjoined.a'], '-L' + folder, '-lnamed']
            self.assertEqual(sorted(link_by_name.link_inputs(command)), sorted(paths.values()))

    def test_link_lines_lose_sdk_library_flags(self):
        command = ['ld64.lld', '-arch', 'arm64', 'a.o', '-framework', 'AppKit', '-F/x', '-lSystem', '-lobjc',
                   '-lc++', '-framework', 'QuartzCore', '-o', 'out', '-Wl,-framework,Cocoa']
        kept = link_by_name.strip_system_libraries(command)
        self.assertEqual(kept, ['ld64.lld', '-arch', 'arm64', 'a.o', '-lc++', '-o', 'out'])


if __name__ == '__main__':
    unittest.main()
