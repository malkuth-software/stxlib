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
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from typing import Callable, Optional

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import ast_stream  # noqa: E402
import emit  # noqa: E402
import fragments  # noqa: E402
import generate  # noqa: E402
import link_by_name  # noqa: E402
import marker  # noqa: E402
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

    def nested(self) -> model.Model:
        """struct kinfo_proc's shape: a tag defined inside the member list (eproc), one defined inside
        an anonymous member (inner), and one nested two deep (deep)."""
        def node(name, fields, record_id, inner=()):
            result = record(name, fields, record_id=record_id)
            result['inner'] = list(inner) + result['inner']
            return result
        deep = node('deep', [('d', 'int')], '0x33')
        eproc = node('eproc', [('e_ppid', 'pid_t'), ('e_deep', 'struct deep')], '0x31', [deep])
        inner = node('inner', [('i', 'int')], '0x32')
        anonymous = {'id': '0x34', 'kind': 'RecordDecl', 'tagUsed': 'struct', 'completeDefinition': True,
                     'inner': [inner, {'kind': 'FieldDecl', 'name': 'in', 'type': {'qualType': 'struct inner'}}]}
        holder = node('kinfo_proc', [], '0x30', [eproc, {'kind': 'FieldDecl', 'name': 'kp_eproc',
                                                         'type': {'qualType': 'struct eproc'}},
                                                 anonymous, {'kind': 'FieldDecl', 'name': '',
                                                             'type': {'qualType': 'struct (unnamed struct at x.h:1:1)'}}])
        built = model.Model()
        built.add(holder, '/sdk/usr/include/sys/sysctl.h')
        built.add({'kind': 'TypedefDecl', 'name': 'pid_t', 'type': {'qualType': 'int'}}, '/sdk/usr/include/t.h')
        return built

    def test_a_typedef_names_a_record_only_when_it_is_that_record(self):
        def record_type(record_id, name='vm_range'):
            return {'kind': 'RecordType', 'decl': {'id': record_id, 'kind': 'RecordDecl', 'name': name}}
        def wrap(kind, inner):
            return {'kind': kind, 'inner': [inner]}
        def typedef(name, type_node):
            return {'kind': 'TypedefDecl', 'name': name, 'type': {'qualType': name}, 'inner': [type_node]}
        # The same type: the record's name.
        same = {'plain': record_type('0x50'), 'elaborated': wrap('ElaboratedType', record_type('0x50')),
                'qualified': wrap('QualType', wrap('ElaboratedType', record_type('0x50'))),
                'chain': {'kind': 'TypedefType', 'decl': {'id': '0x60', 'kind': 'TypedefDecl', 'name': 'vm_range_t'},
                          'inner': [wrap('ElaboratedType', record_type('0x50'))]}}
        for label, node in same.items():
            self.assertEqual(model.record_id_of(typedef('t', node)), '0x50', label)
        # Another type that only mentions the record: never its name.
        function = {'kind': 'FunctionProtoType', 'inner': [
            {'kind': 'BuiltinType'}, {'kind': 'TypedefType', 'decl': {'id': '0x61', 'kind': 'TypedefDecl', 'name': 'task_t'}},
            wrap('PointerType', {'kind': 'TypedefType', 'decl': {'id': '0x60', 'kind': 'TypedefDecl', 'name': 'vm_range_t'},
                                 'inner': [wrap('ElaboratedType', record_type('0x50'))]})]}
        other = {'function': wrap('ParenType', function), 'pointer': wrap('PointerType', wrap('ElaboratedType', record_type('0x50'))),
                 'array': wrap('ConstantArrayType', record_type('0x50')), 'bare_function': function}
        for label, node in other.items():
            self.assertEqual(model.record_id_of(typedef('t', node)), '', label)
        # In the model, the function typedef stays a typedef and no record is named by it.
        built = model.Model()
        built.add(record('vm_range', [('address', 'vm_address_t'), ('size', 'vm_size_t')], record_id='0x50'), '/sdk/x.h')
        built.add(typedef('vm_range_recorder_t', wrap('ParenType', function)), '/sdk/x.h')
        self.assertEqual(built.typedefs['vm_range_recorder_t']['tag_id'], '')

    def test_only_a_definition_in_the_member_list_is_a_nested_tag(self):
        # struct _ftsent's `struct stat *fts_statp;` and FTS's `struct _ftsent *fts_cur;`: clang
        # writes the first mention as a RecordDecl inside the record, without a body.
        mention = {'id': '0x71', 'kind': 'RecordDecl', 'name': 'stat', 'tagUsed': 'struct'}
        defined = {'id': '0x72', 'kind': 'RecordDecl', 'name': 'eproc', 'tagUsed': 'struct', 'completeDefinition': True,
                   'inner': [{'kind': 'FieldDecl', 'name': 'e_ppid', 'type': {'qualType': 'int'}}]}
        holder = record('_ftsent', [], record_id='0x70')
        holder['inner'] = [mention, {'kind': 'FieldDecl', 'name': 'fts_statp', 'type': {'qualType': 'struct stat *'}},
                           defined, {'kind': 'FieldDecl', 'name': 'kp_eproc', 'type': {'qualType': 'struct eproc'}}]
        built = model.Model()
        built.add(holder, '/sdk/usr/include/fts.h')
        record_ = built.records['struct _ftsent']
        self.assertEqual([item.name for item in record_.nested_definitions()], ['eproc'])
        self.assertEqual([item.name for item in emit.scoped_tags(record_)], ['eproc'])
        self.assertNotIn('struct stat', built.records)
        self.assertEqual([field['name'] for field in record_.fields if 'name' in field], ['fts_statp', 'kp_eproc'])

    def test_tags_defined_inside_a_record_are_records_of_their_own(self):
        built = self.nested()
        for key in ('struct eproc', 'struct inner', 'struct deep'):
            self.assertIn(key, built.records, key)
            self.assertTrue(built.records[key].complete, key)
        selection = model.select(built, {'kinfo_proc'})
        self.assertTrue({'struct kinfo_proc', 'struct eproc', 'struct inner', 'struct deep'} <= selection.records)
        self.assertIn('pid_t', selection.typedefs)

    def test_nested_tags_are_probed_and_named_as_cxx_names_them(self):
        built = self.nested()
        run = generate.Run.__new__(generate.Run)
        run.pin = {'architectures': ['arm64']}
        run.report = []
        run.models = {('arm64', 'objc'): built}
        run.selections = {('arm64', 'objc'): model.select(built, {'kinfo_proc'})}
        layout = {key: (spelled, expression) for key, spelled, expression in run.layout_records('arm64')}
        self.assertEqual(layout['struct kinfo_proc'], ('struct kinfo_proc', 'struct kinfo_proc'))
        self.assertEqual(layout['struct eproc'], ('struct eproc', 'kinfo_proc::eproc'))
        self.assertEqual(layout['struct deep'], ('struct deep', 'kinfo_proc::eproc::deep'))
        # A tag in an anonymous member is named at the record that holds the member.
        self.assertEqual(layout['struct inner'], ('struct inner', 'kinfo_proc::inner'))
        statements = run.fact_statements('arm64')
        self.assertIn('stxmac_u("size:struct eproc", sizeof(kinfo_proc::eproc), 0);', statements)
        self.assertIn('stxmac_u("align:struct deep", alignof(kinfo_proc::eproc::deep), 0);', statements)
        self.assertFalse([item for item in statements if 'sizeof(struct eproc)' in item or 'alignof(struct deep)' in item])
        # Our headers give C++ the same names: a member typedef at each named level.
        holder = built.records['struct kinfo_proc']
        self.assertEqual([item.name for item in emit.scoped_tags(holder)], ['eproc', 'inner'])
        self.assertEqual([item.name for item in emit.scoped_tags(built.records['struct eproc'])], ['deep'])
        self.assertEqual(emit.nested_alias_lines(built.records['struct eproc'], '    '),
                         ['#ifdef __cplusplus', '    typedef ::eproc eproc;', '#endif'])

    def test_a_member_typedef_follows_every_member_that_names_its_tag(self):
        # C++ reads `struct eproc kp_eproc;` after `typedef ::eproc eproc;` as a typedef named with
        # `struct` (sys/sysctl.h), and `typedef ::xdr_ops xdr_ops;` before the SDK's own
        # `const struct xdr_ops *x_ops;` names a tag not yet declared (rpc/xdr.h). Every member
        # typedef stands after the last member: each record, each nested tag.
        built = self.nested()
        blocks = emitted(built, {'kinfo_proc'})[emit.VARIANTS[0]]
        checked = 0
        for key, block in blocks.items():
            if key[0] != 'record':
                continue
            lines = block.text.split('\n')
            for index, line in enumerate(lines):
                alias = re.match(r'\s*typedef ::(\w+) \1;$', line)
                if not alias:
                    continue
                checked += 1
                later = [other for other in lines[index + 1:] if re.search(r'\b(struct|union|enum) %s\b' % alias.group(1), other)]
                self.assertEqual(later, [], '%s: %s' % (key[1], line))
                self.assertFalse([other for other in lines[index + 1:-1] if other.strip().endswith(';')
                                  and not other.strip().startswith('typedef ::')], key[1])
        self.assertEqual(checked, 3)

    def test_an_emitted_record_without_layout_facts_fails(self):
        values = {'size:struct kinfo_proc': ('int', 648), 'align:struct eproc': ('int', 8)}
        self.assertEqual(generate.layout_missing(['struct kinfo_proc', 'struct eproc'], values), ['struct eproc'])
        self.assertEqual(generate.layout_missing(['struct kinfo_proc'], values), [])

    def test_a_field_whose_record_is_defined_nowhere_fails(self):
        good = {'include/stxmac/system.h': 'struct eproc {\n    int e_ppid;\n};\nstruct STXMAC_BOXABLE kinfo_proc {\n'
                                           '    struct eproc kp_eproc;\n    struct eproc *kp_link;\n};\n'}
        self.assertEqual(generate.incomplete_fields(good), [])
        # The negative control: the shape the generator wrote before nested tags were records.
        bad = {'include/stxmac/system.h': 'struct eproc;\nstruct kinfo_proc {\n    struct extern_proc kp_proc;\n'
                                          '    struct eproc kp_eproc;\n    struct eproc *kp_link;\n};\n'
                                          'struct extern_proc {\n    int p;\n};\n',
               'include/stxmac/frameworks.h': 'typedef struct ok ok_t;\nstruct uses {\n    struct ok o[2];\n};\n'}
        self.assertEqual(generate.incomplete_fields(bad), ['struct eproc kp_eproc;: struct eproc',
                                                           'struct extern_proc kp_proc;: struct extern_proc',
                                                           'struct ok o[2];: struct ok'])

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
            if language in emit.OBJC_LANGUAGES:
                objc = emit.Block('class', 'NSObject', '@interface NSObject\n@end')
                blocks[objc.key] = objc
            if language == 'c':
                c = emit.Block('typedef', 'c_t', 'typedef _Bool c_t;')
                blocks[c.key] = c
            if (arch, language) == ('x86_64', 'plain'):
                one = emit.Block('typedef', 'one_t', 'typedef int one_t;')
                blocks[one.key] = one
            variants[(arch, language)] = blocks
        text = '\n'.join(emit.merge(variants)['system'])
        self.assertIn('typedef int same_t;', text)
        self.assertNotIn('#if defined(__aarch64__)\ntypedef int same_t', text)
        self.assertIn('#if defined(__aarch64__)\ntypedef long long_t;\n#elif defined(__x86_64__)\ntypedef long long long_t;', text)
        # Eight variants: Objective-C in both its languages, C alone, one variant alone.
        self.assertIn('#if defined(__OBJC__)\n@interface NSObject', text)
        self.assertIn('#if !defined(__OBJC__) && !defined(__cplusplus)\ntypedef _Bool c_t;', text)
        self.assertIn('#if defined(__x86_64__) && !defined(__OBJC__) && defined(__cplusplus)\ntypedef int one_t;', text)
        for languages, condition in emit.LANGUAGE_SETS.items():
            if condition is None:
                continue
            for language in emit.LANGUAGES:
                self.assertEqual(language in languages, holds_in(condition, language), (condition, language))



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

    def test_sections_hold_their_bytes_and_types(self):
        contents = ('\nobject.o:\tfile format mach-o arm64\n'
                    'Contents of section __TEXT,__text:\n 0000 fd7bbfa9 fd030091  .{......\n'
                    'Contents of section __TEXT,__oslogstring:\n 0010 73747863 20736563 74696f6e 00616263  stxc section.abc\n'
                    ' 0020 6400                                 d.\n')
        sections = probes.parse_section_contents(contents)
        self.assertEqual(sections[('__TEXT', '__oslogstring')], b'stxc section\0abcd\0')
        self.assertEqual(sections[('__TEXT', '__text')], bytes.fromhex('fd7bbfa9fd030091'))
        headers = ('Section\n  sectname __text\n   segname __TEXT\n      type S_REGULAR\n'
                   'Section\n  sectname __oslogstring\n   segname __TEXT\n      addr 0x10\n      type S_CSTRING_LITERALS\n')
        self.assertEqual(probes.parse_section_types(headers),
                         {('__TEXT', '__text'): 'S_REGULAR', ('__TEXT', '__oslogstring'): 'S_CSTRING_LITERALS'})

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

    def test_shift_family_holds_only_for_one_shift(self):
        form = {'bits': 8}
        def words(function):
            values = [function(0)] + [function(1 << index) for index in range(8)] + [function(0x5a)]
            return b''.join((value & 0xffffffff).to_bytes(8, 'little') for value in values)
        for shift in (0, 3, 24):
            self.assertEqual(generate.shift_text('M', form, words(lambda x, s=shift: x << s)),
                             '#define M(stxmac_x) ((stxmac_x) << %d)' % shift)
        for function in (lambda x: x + 1, lambda x: x * 3, lambda x: (x << 24) | 1, lambda x: x & 0x0f,
                         lambda x: 0):
            self.assertIsNone(generate.shift_text('M', form, words(function)))

    GATE = ('bool', ['os_log_t', 'os_log_type_t'])
    IMPL = ('void', ['void *', 'os_log_t', 'os_log_type_t', 'const char *', 'uint8_t *', 'uint32_t'])

    def test_log_roles_come_from_the_parameter_types_in_any_order(self):
        roles = generate.log_roles(self.GATE[1], self.IMPL[1])
        self.assertEqual(roles, {'handle': 0, 'log': 1, 'type': 2, 'format': 3, 'buffer': 4, 'size': 5})
        shuffled = ['uint32_t', 'const char *', 'os_log_type_t', 'uint8_t *', 'os_log_t', 'void *']
        self.assertEqual(generate.log_roles(self.GATE[1], shuffled),
                         {'size': 0, 'format': 1, 'type': 2, 'buffer': 3, 'log': 4, 'handle': 5})
        self.assertEqual(generate.log_roles(self.GATE[1], self.IMPL[1][:5]), {})
        self.assertEqual(generate.log_roles(self.GATE[1], ['int'] * 6), {})

    def test_log_verdict_needs_every_recorded_argument(self):
        roles = generate.log_roles(self.GATE[1], self.IMPL[1])
        expected = bytes([2, 1, 0, 4, 7, 0, 0, 0])
        good = {'gate_calls': 1, 'impl_calls': 1, 'gate': [0x1000, 0x10], 'impl': [0x2000, 0x1000, 0x10, 0x3000, 0x4000, 8],
                'handle': 0x2000, 'log': 0x1000, 'format': b'stxmac %d\0', 'buffer': expected, 'expected': expected}
        self.assertEqual(generate.log_verdict(good, roles), 0x10)
        spoiled = [('gate_calls', 0), ('impl_calls', 2), ('handle', 0x2001), ('log', 0x1001),
                   ('format', b'stxmac\0'), ('buffer', expected[:-1]),
                   ('impl', [0x2000, 0x1000, 0x11, 0x3000, 0x4000, 8]), ('impl', [0x2000, 0x1000, 0x10, 0x3000, 0x4000, 9])]
        for key, value in spoiled:
            self.assertIsNone(generate.log_verdict(dict(good, **{key: value}), roles), key)

    def test_log_text_passes_each_argument_in_its_observed_place(self):
        roles = generate.log_roles(self.GATE[1], self.IMPL[1])
        form = dict(generate.FORMS['os_log_error'], gate='os_log_type_enabled', function='_os_log_impl')
        text = generate.log_text('os_log_error', form, self.GATE, self.IMPL, roles, 0x10, '__TEXT,__oslogstring,cstring_literals')
        self.assertTrue(text.startswith('#define os_log_error(stxmac_log, stxmac_format, ...) __extension__({ os_log_t stxmac_l'))
        self.assertIn('if (os_log_type_enabled(stxmac_l, (os_log_type_t)16))', text)
        self.assertIn('__attribute__((section("__TEXT,__oslogstring,cstring_literals"))) static const char stxmac_s[] = stxmac_format;', text)
        self.assertIn('_os_log_impl((void *)&__dso_handle, stxmac_l, (os_log_type_t)16, stxmac_s, '
                      '(uint8_t *)__builtin_os_log_format(stxmac_b, stxmac_format, ##__VA_ARGS__), (uint32_t)sizeof stxmac_b);', text)
        self.assertEqual(text.count('('), text.count(')'))
        self.assertEqual(text.count('{'), text.count('}'))
        self.assertNotIn('\n', text)

    def test_each_log_macro_names_the_functions_its_own_listing_calls(self):
        listing = '\n'.join(['_stxmac_cl_0:', '\tbl\t_os_log_type_enabled', '\tbl\t__os_log_impl',
                              '\tbl\t___stack_chk_fail', '_stxmac_cl_1:', '\tbl\t_os_log_type_enabled',
                              '\tbl\t__os_log_error_impl', '_stxmac_cl_2:', '\tcallq\t_os_log_type_enabled',
                              '_stxmac_cl_3:', '\tbl\t_a', '\tbl\t_b', '\tbl\t_c'])
        calls = probes.call_targets(listing)
        found = [generate.log_functions(calls['_stxmac_cl_%d' % index]) for index in range(4)]
        self.assertEqual(found[0], ('os_log_type_enabled', '_os_log_impl'))
        self.assertEqual(found[1], ('os_log_type_enabled', '_os_log_error_impl'))
        self.assertEqual(found[2:], [None, None])
        self.assertNotIn('function', generate.FORMS['os_log'])
        self.assertNotIn('function', generate.FORMS['os_log_error'])
        roles = generate.log_roles(self.GATE[1], self.IMPL[1])
        texts = [generate.log_text(name, dict(generate.FORMS[name], gate=gate, function=function), self.GATE, self.IMPL,
                                   roles, 0x10, '__TEXT,__oslogstring,cstring_literals')
                 for name, (gate, function) in (('os_log', found[0]), ('os_log_error', found[1]))]
        self.assertIn(' _os_log_impl((void *)&__dso_handle', texts[0])
        self.assertIn(' _os_log_error_impl((void *)&__dso_handle', texts[1])
        recorders = [generate.recorder_definition(function, ' '.join(['void', '(%s)' % ', '.join(self.IMPL[1])]), 'impl')
                     for _, function in found[:2]]
        self.assertIn('extern "C" void _os_log_impl(', recorders[0])
        self.assertIn('extern "C" void _os_log_error_impl(', recorders[1])

    def test_recorder_definitions_name_every_parameter(self):
        text = generate.recorder_definition('_os_log_impl', 'void (void *, os_log_t, os_log_type_t, const char *, uint8_t *, uint32_t)', 'impl')
        self.assertIn('extern "C" void _os_log_impl(void *stxmac_a0, os_log_t stxmac_a1, os_log_type_t stxmac_a2, '
                      'const char *stxmac_a3, uint8_t *stxmac_a4, uint32_t stxmac_a5)', text)
        self.assertEqual(text.count('memcpy(&stxmac_impl_words['), 6)
        self.assertNotIn('return', text)
        gate = generate.recorder_definition('os_log_type_enabled', 'bool (os_log_t, os_log_type_t)', 'gate')
        self.assertIn('return (bool)1;', gate)
        self.assertIn('static __UINT64_TYPE__ stxmac_gate_words[2];', gate)

    SIGNPOST_GATE = ('bool', ['os_log_t'])
    SIGNPOST_IMPL = ('void', ['void *', 'os_log_t', 'os_signpost_type_t', 'os_signpost_id_t', 'const char *',
                              'const char *', 'uint8_t *', 'uint32_t'])

    def signpost_observed(self, order=range(8), **changes):
        """A run of the signpost probe as the SDK's expansion gives it, the words in `order`."""
        expected = bytes([2, 1, 0, 4, 7, 0, 0, 0])
        words = [0x2000, 0x1000, 0x01, generate.SIGNPOST_ID, 0x3000, 0x3100, 0x4000, len(expected)]
        texts = {4: b'stxmac name\0', 5: b'stxmac %d\0'}
        observed = {'gate_calls': 1, 'impl_calls': 1, 'gate': [0x1000], 'impl': [words[index] for index in order],
                    'texts': {list(order).index(index): text for index, text in texts.items()},
                    'handle': 0x2000, 'log': 0x1000, 'buffer': expected, 'expected': expected,
                    'null': 0, 'invalid': 0xffffffffffffffff, 'guard_gate_calls': 1, 'guard_impl_calls': 1}
        observed.update(changes)
        return observed

    def test_signpost_roles_come_from_the_recorded_words_in_any_order(self):
        roles = generate.signpost_roles(self.SIGNPOST_GATE[1], self.SIGNPOST_IMPL[1], self.signpost_observed())
        self.assertEqual(roles, {'handle': 0, 'log': 1, 'type': 2, 'spid': 3, 'name': 4, 'format': 5,
                                 'buffer': 6, 'size': 7})
        order = [7, 5, 3, 6, 1, 4, 2, 0]
        shuffled = [self.SIGNPOST_IMPL[1][index] for index in order]
        roles = generate.signpost_roles(self.SIGNPOST_GATE[1], shuffled, self.signpost_observed(order))
        self.assertEqual(roles, {'size': 0, 'format': 1, 'spid': 2, 'buffer': 3, 'log': 4, 'name': 5,
                                 'type': 6, 'handle': 7})
        self.assertEqual(generate.signpost_roles(self.SIGNPOST_GATE[1], self.SIGNPOST_IMPL[1][:7],
                                                 self.signpost_observed()), {})
        self.assertEqual(generate.signpost_roles(self.SIGNPOST_GATE[1], self.SIGNPOST_IMPL[1],
                                                 self.signpost_observed(texts={4: b'other\0', 5: b'stxmac %d\0'})), {})
        words = self.signpost_observed()['impl']
        self.assertEqual(generate.signpost_roles(self.SIGNPOST_GATE[1], self.SIGNPOST_IMPL[1],
                                                 self.signpost_observed(impl=words[:3] + [0x5158] + words[4:])), {})

    def test_signpost_verdict_needs_every_recorded_argument_and_the_id_guard(self):
        roles = generate.signpost_roles(self.SIGNPOST_GATE[1], self.SIGNPOST_IMPL[1], self.signpost_observed())
        self.assertEqual(generate.signpost_verdict(self.signpost_observed(), roles), 1)
        words = self.signpost_observed()['impl']
        spoiled = [('gate_calls', 0), ('impl_calls', 2), ('gate', [0x1001]), ('handle', 0x2001), ('log', 0x1001),
                   ('buffer', bytes(8)), ('guard_gate_calls', 2), ('guard_impl_calls', 2), ('null', None),
                   ('impl', words[:7] + [9])]
        for key, value in spoiled:
            self.assertIsNone(generate.signpost_verdict(self.signpost_observed(**{key: value}), roles), key)
        self.assertIsNone(generate.signpost_verdict(self.signpost_observed(), {}))

    def test_signpost_text_makes_the_format_optional_and_guards_the_ids(self):
        roles = generate.signpost_roles(self.SIGNPOST_GATE[1], self.SIGNPOST_IMPL[1], self.signpost_observed())
        form = dict(generate.FORMS['os_signpost_interval_end'], gate='os_signpost_enabled',
                    function='_os_signpost_emit_with_name_impl')
        fact = {'roles': roles, 'type': 2, 'null': 0, 'invalid': 0xffffffffffffffff,
                'name_section': '__TEXT,__oslogstring,cstring_literals', 'section': '__TEXT,__oslogstring,cstring_literals'}
        text = generate.signpost_text('os_signpost_interval_end', form, self.SIGNPOST_GATE, self.SIGNPOST_IMPL, fact)
        public, helper = text.split('\n')
        self.assertEqual(public, '#define os_signpost_interval_end(stxmac_log, stxmac_id, stxmac_name, ...) '
                                 'stxmac_os_signpost_interval_end(stxmac_log, stxmac_id, stxmac_name, "" __VA_ARGS__)')
        self.assertTrue(helper.startswith('#define stxmac_os_signpost_interval_end(stxmac_log, stxmac_id, stxmac_name, '
                                          'stxmac_format, ...) __extension__({ os_log_t stxmac_l = (stxmac_log); '
                                          'os_signpost_id_t stxmac_i = (os_signpost_id_t)(stxmac_id);'))
        self.assertIn('if (stxmac_i != (os_signpost_id_t)0ull && stxmac_i != (os_signpost_id_t)0xffffffffffffffffull '
                      '&& os_signpost_enabled(stxmac_l))', helper)
        self.assertIn('static const char stxmac_n[] = stxmac_name;', helper)
        self.assertIn('static const char stxmac_s[] = stxmac_format;', helper)
        self.assertIn('_os_signpost_emit_with_name_impl((void *)&__dso_handle, stxmac_l, (os_signpost_type_t)2, '
                      'stxmac_i, stxmac_n, stxmac_s, (uint8_t *)__builtin_os_log_format(stxmac_b, stxmac_format, '
                      '##__VA_ARGS__), (uint32_t)sizeof stxmac_b);', helper)
        for line in (public, helper):
            self.assertEqual(line.count('('), line.count(')'))
            self.assertEqual(line.count('{'), line.count('}'))

    def test_signpost_forms_read_their_functions_from_the_listing(self):
        for name in ('os_signpost_interval_begin', 'os_signpost_interval_end', 'os_signpost_event_emit'):
            self.assertEqual(generate.FORMS[name]['family'], 'signpost')
            self.assertNotIn('function', generate.FORMS[name])
            self.assertEqual(generate.signpost_listing_body(name, generate.FORMS[name]),
                             '%s(OS_LOG_DEFAULT, 20823, "stxmac name", "stxmac %%d", 7);' % name)
        calls = probes.call_targets('\n'.join(['_stxmac_cl_0:', '\tbl\t_os_signpost_enabled',
                                               '\tbl\t__os_signpost_emit_with_name_impl']))
        self.assertEqual(generate.log_functions(calls['_stxmac_cl_0']),
                         ('os_signpost_enabled', '_os_signpost_emit_with_name_impl'))

    def test_cleanup_names_come_from_the_records_by_type(self):
        built = model.Model()
        handler = 'struct __darwin_pthread_handler_rec'
        built.add(record('__darwin_pthread_handler_rec', [('__routine', 'void (*)(void *)'), ('__arg', 'void *'),
                                                          ('__next', handler + ' *')], record_id='0x20'), '/usr/include/x.h')
        built.add(record('_opaque_pthread_t', [('__sig', 'long'), ('__cleanup_stack', handler + ' *'),
                                               ('__opaque', 'char[8176]')], record_id='0x21'), '/usr/include/x.h')
        form = generate.FORMS['pthread_cleanup_push']
        names = generate.cleanup_names(built, form)
        self.assertEqual(names, {'routine': '__routine', 'arg': '__arg', 'next': '__next',
                                 'holder': 'struct _opaque_pthread_t', 'stack': '__cleanup_stack'})
        text = generate.cleanup_text('pthread_cleanup_push', form, names, 'pthread_t')
        push, pop = text.split('\n')
        self.assertTrue(push.startswith('#define pthread_cleanup_push(stxmac_routine, stxmac_arg) { %s stxmac_handler;' % handler))
        self.assertTrue(pop.startswith('#define pthread_cleanup_pop(stxmac_execute) '))
        self.assertEqual(push.count('{') - push.count('}'), 1)
        self.assertEqual(pop.count('}') - pop.count('{'), 1)
        statement = generate.cleanup_statement('pthread_cleanup_push', form, names)
        self.assertEqual(statement.count('pthread_cleanup_push('), 2)
        self.assertEqual(statement.count('pthread_cleanup_pop('), 2)
        bits = [int(item) for item in __import__('re').findall(r'\? (\d+) : 0', statement)]
        self.assertEqual(sum(bits), generate.CLEANUP_ALL)
        # A second holder of the stack, or a handler without a routine, is another shape.
        built.add(record('other', [('__also', handler + ' *')], record_id='0x22'), '/usr/include/x.h')
        self.assertEqual(generate.cleanup_names(built, form), {})

    def test_a_pointer_macro_whose_value_is_an_object_goes_the_object_way(self):
        built = model.Model()
        built.classes['NSObject'] = {}
        built.typedefs['os_log_t'] = {'name': 'os_log_t', 'type': 'NSObject<OS_os_log> *', 'file': '', 'tag_id': ''}
        built.typedefs['other_t'] = {'name': 'other_t', 'type': 'NSObject<OS_os_log> *', 'file': '', 'tag_id': ''}
        # The bridged cast compiled: an object, whatever ARC and protocols did to the spelling.
        for canonical, qualified in (('NSObject<OS_os_log> *__strong', '__strong os_log_t'),
                                     ('struct os_log_s *', 'os_log_t'), ('id *', 'id')):
            self.assertEqual(generate.pointer_kind('OS_LOG_DEFAULT', canonical, qualified, {'OS_LOG_DEFAULT'}, built),
                             'object', canonical)
        # Not bridged: a C pointer stays a pointer; a spelling that is plainly an object is one still.
        self.assertEqual(generate.pointer_kind('P', 'struct os_log_s *', 'os_log_t', set(), built), 'pointer')
        self.assertEqual(generate.pointer_kind('P', 'NSObject<OS_os_log> *__strong', 'os_log_t', set(), built), 'object')
        self.assertEqual(generate.pointer_kind('N', 'int', 'int', {'N'}, built), '')
        # Its type is written as a typedef C++ can name too: the one our sources use first.
        self.assertEqual(generate.object_typedef('__strong os_log_t', built, set()), 'os_log_t')
        self.assertEqual(generate.object_typedef('NSObject<OS_os_log> *__strong', built, {'os_log_t'}), 'os_log_t')
        self.assertEqual(generate.object_typedef('NSObject<OS_os_log> *', built, {'other_t'}), 'other_t')
        self.assertEqual(generate.object_typedef('NSObject<OS_nothing> *', built, set()), '')
        self.assertEqual(emit.object_macro_text('OS_LOG_DEFAULT', 'os_log_t', '_os_log_default', 'objc'),
                         '#define OS_LOG_DEFAULT ((__bridge os_log_t)(void *)&_os_log_default)')
        self.assertEqual(emit.object_macro_text('OS_LOG_DEFAULT', 'os_log_t', '_os_log_default', 'plain'),
                         '#define OS_LOG_DEFAULT ((os_log_t)&_os_log_default)')

    def test_a_null_object_pointer_keeps_its_pointer_form(self):
        entry = {'kind': 'object', 'type': 'dispatch_queue_t __strong', 'object_type': 'dispatch_queue_t'}
        exported = ('pointer', 4096, '_os_log_default', 0)
        self.assertEqual(generate.settled_kind(entry, [exported, exported]), 'object')
        for observed in ([('pointer', 0, '', 0)] * 2, [exported, ('pointer', 0, '', 0)], [exported, None],
                         [('pointer', 4100, '_os_log_default', 4)] * 2, []):
            self.assertEqual(generate.settled_kind(entry, observed), 'pointer', observed)
        self.assertEqual(generate.settled_kind(dict(entry, object_type=''), [exported, exported]), 'pointer')
        # And as a pointer it is written as before, its own spelling and value.
        settled = dict(entry, kind=generate.settled_kind(entry, [('pointer', 0, '', 0)] * 2))
        self.assertEqual(settled['type'], 'dispatch_queue_t __strong')

    def test_protocol_qualified_objects_are_objects(self):
        built = model.Model()
        built.classes['NSObject'] = {}
        self.assertTrue(generate.is_objc_object('NSObject<OS_os_log> *', built))
        self.assertTrue(generate.is_objc_object('NSObject *', built))
        self.assertFalse(generate.is_objc_object('struct os_log_s *', built))

    def test_a_later_architecture_never_replaces_a_classification(self):
        calls = []

        defined = {'arm64': {'AF_INET': ('int', 'int'), 'BUFSIZ': ('int', 'int')},
                   'x86_64': {'AF_INET': ('int', 'int'), 'BUFSIZ': ('int', 'int'), 'x86_THREAD_STATE64': ('int', 'int')}}

        def trial(toolchain, arch, language, umbrella, work, name, candidates, **_):
            calls.append((arch, name, sorted(candidates)))
            if name.startswith('mt-'):
                return {key: text for key, text in candidates.items() if key in defined[arch]}
            return {}

        def declared_types(toolchain, arch, language, umbrella, work, name, lines):
            self.assertEqual(name, 'mt')
            # What the dump gives for names asked and not: only the asked ones, by the lines' prefix.
            for key, text in lines.items():
                self.assertIn('stxmac_%s_%s' % (name, key), text)
            return {key: defined[arch][key] for key in lines}

        run = generate.Run.__new__(generate.Run)
        run.toolchain, run.umbrella, run.work = None, None, pathlib.Path('/w')
        run.pin = {'architectures': ['arm64', 'x86_64']}
        run.report = []
        original = (probes.trial, probes.declared_types)
        probes.trial, probes.declared_types = trial, declared_types
        try:
            typed, types = run.classify_candidates(['AF_INET', 'BUFSIZ', 'x86_THREAD_STATE64'])[:2]
        finally:
            probes.trial, probes.declared_types = original
        self.assertEqual(typed, {'AF_INET', 'BUFSIZ', 'x86_THREAD_STATE64'})
        self.assertEqual(types, {'AF_INET': ('int', 'int'), 'BUFSIZ': ('int', 'int'), 'x86_THREAD_STATE64': ('int', 'int')})
        # The second architecture is asked only what the first left.
        self.assertIn(('x86_64', 'mt-x86_64', ['x86_THREAD_STATE64']), calls)
        # And when it classifies nothing new, the first one's stand.
        defined['x86_64'] = {}
        probes.trial, probes.declared_types = trial, declared_types
        try:
            typed, types = run.classify_candidates(['AF_INET', 'BUFSIZ'])[:2]
        finally:
            probes.trial, probes.declared_types = original
        self.assertEqual(types, {'AF_INET': ('int', 'int'), 'BUFSIZ': ('int', 'int')})

    def test_a_run_that_loses_macros_without_a_reason_fails(self):
        previous = {'include/stxmac/system.h': '#define AF_INET 2\n#define BUFSIZ 1024\n#define GONE 1\n#define UNUSED 3\n',
                    'include/stxmac/frameworks.h': '#define kIOReturnSuccess 0\n'}
        files = {'include/stxmac/system.h': '#define AF_INET 2\n', 'include/stxmac/frameworks.h': ''}
        report = ['macro BUFSIZ: type , not a value we spell', 'macro GONE: function-like, and FORMS has none of ours']
        tokens = {'AF_INET', 'BUFSIZ', 'GONE', 'kIOReturnSuccess'}
        self.assertEqual(generate.lost_macros(previous, files, report, tokens), ['BUFSIZ', 'kIOReturnSuccess'])
        self.assertEqual(generate.lost_macros(previous, previous, [], tokens), [])
        for bare in ('object', 'pointer', 'int', 'call-lvalue'):
            self.assertEqual(generate.lost_macros(previous, files, report + ['macro BUFSIZ: ' + bare], tokens),
                             ['BUFSIZ', 'kIOReturnSuccess'], bare)
        self.assertEqual(generate.lost_macros(previous, files, report + ['macro BUFSIZ: an lvalue reached through more than one call'],
                                              tokens), ['kIOReturnSuccess'])
        self.assertEqual(generate.lost_macros({}, files, [], tokens), [])

    def test_no_form_for_arithmetic(self):
        self.assertIsNone(generate.solve_field_function([(x * 3) & 0xffff for x in range(65536)]))


SDK = '/sdk/usr/include/'


def listing_text(tree: tuple) -> str:
    """A `-E -dD -dI` listing of a unit that includes one header. `tree` is (path, items); an item is
    ('include', spelled, subtree or None for a skipped file), ('define', name, body), ('code',) or
    ('blank',), a line that produces nothing, or ('undef', name):
    each item stands on its own line, numbered from 1 in its file."""
    lines = ['# 1 "/w/listing.mm"', '# 1 "<built-in>" 1', '# 1 "<built-in>" 3', '# 1 "<command line>" 1',
             '# 1 "<built-in>" 2', '# 1 "/w/listing.mm" 2']

    def write(path: str, items: list) -> None:
        for index, item in enumerate(items):
            if item[0] == 'include':
                lines.append('#include <%s> /* clang -E -dI */' % item[1])
                if item[2] is not None:
                    lines.append('# 1 "%s" 1 3 4' % item[2][0])
                    write(*item[2])
                    lines.append('# %d "%s" 2 3 4' % (index + 2, path))
            elif item[0] == 'define':
                lines.append('#define %s %s' % (item[1], item[2]))
            elif item[0] == 'blank':
                lines.append('')
            elif item[0] == 'undef':
                lines.append('#undef %s' % item[1])
            else:
                lines.append('int stxmac_code;')

    lines.append('#include <%s> /* clang -E -dI */' % tree[0].rsplit('/include/', 1)[-1])
    lines.append('# 1 "%s" 1 3 4' % tree[0])
    write(*tree)
    lines.append('# 2 "/w/listing.mm" 2')
    return '\n'.join(lines) + '\n'


FACTS = {'values': {}, 'macros': {}, 'canonical': {}, 'spellings': {}, 'weak': set(), 'exported': set()}


def holds_in(condition: str, language: str) -> bool:
    """Whether a language test holds in one language (__OBJC__ and __cplusplus as it sets them)."""
    import census
    text = condition.replace('defined(__OBJC__)', str(int(language in emit.OBJC_LANGUAGES)))
    text = text.replace('defined(__cplusplus)', str(int(language in emit.CXX_LANGUAGES)))
    tokens = [int(token) if token.isdigit() else token for token in re.findall(r'\d+|&&|\|\||[!()]', text)]
    return bool(census.evaluate(tokens))


def emitted(built: model.Model, tokens: set, macro_sites: dict = None) -> dict:
    """{variant: blocks} of one model, the same in every variant."""
    selection = model.select(built, tokens)
    blocks = {}
    for variant in emit.VARIANTS:
        emitter = emit.Emitter(built, selection, FACTS, variant[0], variant[1], {}, {}, macro_sites)
        emitter.build()
        blocks[variant] = emitter.blocks
    return blocks


def mock_hash(body: str) -> str:
    import fragments
    return fragments.body_hash(None, body)


def visible(files: dict, path: str) -> set:
    """The typedef, tag and function names a unit that includes `path` reads."""
    import fragments
    text = fragments.flatten(files, path)
    names = set(re.findall(r'typedef [^;]*?\b([A-Za-z_][A-Za-z0-9_]*);', text))
    names |= set(re.findall(r'^struct ([A-Za-z_][A-Za-z0-9_]*)', text, re.MULTILINE))
    names |= set(re.findall(r'^extern [^;(]*?\b([A-Za-z_][A-Za-z0-9_]*)\(', text, re.MULTILINE))
    return names


def without_linkage(text: str) -> str:
    """A fragment's text without its `extern "C"` lines, for checks of what stands in which block."""
    return text.replace('#ifdef __cplusplus\nextern "C" {\n#endif\n', '').replace('#ifdef __cplusplus\n}\n#endif\n', '')


def fragments_module():
    import fragments
    return fragments


def preprocessed(files: dict, path: str, defined: Optional[set] = None) -> str:
    """The text a unit that includes `path` reads, with the #ifdef/#ifndef conditions on macros
    evaluated in reading order as the preprocessor does (a variant's `#if`/`#elif` takes its first
    branch; __cplusplus is undefined). A macro defined again otherwise, with no #undef between,
    fails as the compiler's redefinition does. The macros in force end the text as `= name text`."""
    defined = set(defined or ())
    values: dict = {}
    seen: set = set()
    out: list = []
    stack: list = []  # [active, a branch taken]

    def active() -> bool:
        return all(entry[0] for entry in stack)

    def read(name: str) -> None:
        if name in seen or name not in files:
            return
        seen.add(name)
        for line in files[name].split('\n'):
            word = line.split()
            head = word[0] if word else ''
            if head in ('#ifdef', '#ifndef'):
                taken = (word[1] in defined) == (head == '#ifdef')
                stack.append([taken, taken])
            elif head == '#if':
                stack.append([True, True])
            elif head == '#elif':
                stack[-1] = [not stack[-1][1], True]
            elif head == '#else':
                stack[-1] = [not stack[-1][1], True]
            elif head == '#endif':
                stack.pop()
            elif not active():
                continue
            elif head == '#define':
                name = word[1].split('(')[0]
                text = ' '.join(word[1:])
                if name in values and values[name] != text:
                    raise AssertionError('%s redefined: %s, then %s' % (name, values[name], text))
                defined.add(name)
                values[name] = text
            elif head == '#undef':
                defined.discard(word[1])
                values.pop(word[1], None)
            elif head == '#include':
                read('include/' + word[1].strip('<>'))
            else:
                out.append(line)
    read(path)
    return '\n'.join(out + ['= %s' % text for name, text in sorted(values.items())])


class CensusTests(unittest.TestCase):
    """census.py's classes, from headers' text alone: every construct gets a class, and what fits
    none is `unclassified`."""

    def rows(self, sources: dict, includes: dict = None, active: dict = None) -> dict:
        import census
        texts = {path: census.HeaderText(path, text.split('\n')) for path, text in sources.items()}
        index = census.Index(texts, {'__x86_64__'}, includes)
        found: dict = {}
        for kind, file, line, name, detail in census.text_rows(texts, index, active):
            found.setdefault(kind, set()).add((file, line, name))
        return found

    def test_each_construct_gets_its_class(self):
        clang = '/toolchain/lib/clang/23/include/'
        found = self.rows({
            SDK + 'a.h': '#ifndef _A_H_\n#define _A_H_\n#include <b.h>\n#endif\n',
            SDK + 'b.h': ('#pragma once\nint b;\n#ifdef _A_H_\nint after_a;\n#endif\n#ifndef ONCE_T\n#define ONCE_T\n'
                          'typedef int once_t;\n#endif\n#if defined(_A_H_) && __x86_64__\nint both;\n#endif\n'
                          '#undef M\n#define M 2\n#define __need_size_t\n#include <stddef.h>\n#include_next <b.h>\n'),
            SDK + 'c.h': 'int c;\n#ifndef ONCE_T\n#define ONCE_T\ntypedef int once_t;\n#endif\n#define M 1\n',
            clang + 'stddef.h': '#if defined(__need_size_t)\ntypedef unsigned long size_t;\n#endif\n'})
        self.assertEqual(found['include-guard'], {('include/a.h', 1, '_A_H_')})
        self.assertEqual(found['guard-tested-elsewhere'], {('include/a.h', 1, '_A_H_')})
        self.assertEqual(found['cond-defined-guard'], {('include/b.h', 3, '_A_H_')})
        self.assertEqual(found['once-macro-shared'], {('include/b.h', 6, 'ONCE_T'), ('include/c.h', 2, 'ONCE_T')})
        self.assertEqual(found['cond-compound-config+guard'], {('include/b.h', 10, '_A_H_,__x86_64__')})
        self.assertEqual(found['undef-redefine'], {('include/b.h', 13, 'M')})
        self.assertEqual(found['macro-multi-site-differ-after-undef'], {('include/b.h', 14, 'M')})
        self.assertEqual(found['macro-multi-site-differ-single-open'], {('include/c.h', 6, 'M')})
        self.assertEqual(found['pragma-once'], {('include/b.h', 1, '')})
        self.assertEqual(found['include-need-selection'], {('include/b.h', 16, '__need_size_t')})
        self.assertEqual(found['include-next'], {('include/b.h', 17, 'b.h')})
        self.assertEqual(found['resource-need-selection'], {('stddef.h', 1, '__need_size_t')})
        self.assertNotIn('unclassified', found)
        # The negative control: a directive no class knows is unclassified, never dropped.
        found = self.rows({SDK + 'd.h': '#assert machine(x86)\n#pragma stxmac_unknown\nint d;\n'})
        self.assertEqual(found['unclassified'], {('include/d.h', 1, '#assert'), ('include/d.h', 2, 'pragma stxmac_unknown')})

    def test_every_class_has_a_rule_and_unknown_ones_none(self):
        import census
        found = self.rows({
            SDK + 'a.h': '#ifndef _A_H_\n#define _A_H_\n#include <b.h>\n#endif\n',
            SDK + 'b.h': ('#pragma once\n#ifdef _A_H_\nint after_a;\n#endif\n#ifndef ONCE_T\n#define ONCE_T\n'
                          'typedef int once_t;\n#endif\n#if defined(_A_H_) && __x86_64__\nint both;\n#endif\n'
                          '#pragma enumsalwaysint on\n#pragma warning(disable: 4)\n#pragma pack(push, 2)\n'),
            SDK + 'c.h': '#ifndef ONCE_T\n#define ONCE_T\ntypedef int once_t;\n#endif\n#ifdef NOWHERE\nint n;\n#endif\n'})
        self.assertEqual(found['pragma-no-effect'], {('include/b.h', 12, 'enumsalwaysint'), ('include/b.h', 13, 'warning')})
        self.assertEqual(found['cond-defined-undefined'], {('include/c.h', 5, 'NOWHERE')})
        for kind in found:
            self.assertIsNotNone(census.rule_of(kind), kind)
        self.assertEqual(census.rule_of('cond-compound-config+guard')[1][:3], 'F4c')
        self.assertEqual(census.rule_of('cond-defined-cross-nested')[1][:3], 'F4b')
        self.assertEqual(census.rule_of('cond-value-config+self')[0], 'F1')
        # The negative control: what no rule covers stays uncovered.
        for kind in ('unclassified', 'macro-multi-site-differ-open', 'pragma-push-pop-macro', 'diff-line-no-directive',
                     'graph-include-unresolved', 'header-unreadable', 'decl-kind-NamespaceDecl', 'line-directive',
                     'include-computed', 'stxmac-unknown-class'):
            self.assertIsNone(census.rule_of(kind), kind)

    def test_a_setting_is_no_once_block(self):
        # ConditionalMacros.h's `#ifndef TYPE_LONGLONG / #define TYPE_LONGLONG 1 / #endif`, a comment
        # and a continuation allowed; the negative control: a block with anything else is a once-block.
        found = self.rows({SDK + 's.h': ('#ifndef TYPE_X\n/* default */\n#define TYPE_X \\\n  1\n#endif\n'
                                         '#ifndef ONCE_Y\n#define ONCE_Y\ntypedef int y;\n#endif\n'
                                         '#ifndef ELSE_Z\n#define ELSE_Z 1\n#else\n#define OTHER 2\n#endif\n'),
                           SDK + 't.h': '#if TYPE_X\nint x;\n#endif\n'})
        self.assertEqual(found['setting-default'], {('include/s.h', 1, 'TYPE_X')})
        self.assertEqual(found['once-block'], {('include/s.h', 6, 'ONCE_Y'), ('include/s.h', 10, 'ELSE_Z')})
        # A setting is no once-macro: a header that tests it without reaching it reads it as cross.
        self.assertEqual(found['cond-value-cross'], {('include/t.h', 1, 'TYPE_X')})

    def test_a_macro_the_headers_own_includes_define_is_fixed(self):
        # t.h includes h.h (which always defines M) before it tests M: fixed in every order. The
        # negative controls: u.h tests M without that include; v.h includes h.h only under a cross
        # condition; w.h tests M before its include; x.h reaches g.h, whose M is under a cross test.
        sources = {
            SDK + 'h.h': '#ifndef _H_H_\n#define _H_H_\n#define M 1\n#endif\n',
            SDK + 'g.h': '#ifdef OTHER_SET\n#define M 1\n#endif\n',
            SDK + 'o.h': '#define OTHER_SET 1\n',
            SDK + 't.h': '#include <h.h>\n#ifdef M\nint t;\n#endif\n',
            SDK + 'u.h': '#ifdef M\nint u;\n#endif\n',
            SDK + 'v.h': '#ifdef OTHER_SET\n#include <h.h>\n#endif\n#ifdef M\nint v;\n#endif\n',
            SDK + 'w.h': '#ifdef M\nint w;\n#endif\n#include <h.h>\n',
            SDK + 'x.h': '#include <g.h>\n#ifdef M\nint x;\n#endif\n'}
        includes = {SDK + 't.h': {(1, SDK + 'h.h')}, SDK + 'v.h': {(2, SDK + 'h.h')},
                    SDK + 'w.h': {(4, SDK + 'h.h')}, SDK + 'x.h': {(1, SDK + 'g.h')}}
        found = self.rows(sources, includes)
        self.assertEqual(found['cond-defined-self'], {('include/t.h', 2, 'M')})
        cross = found['cond-defined-cross'] | found.get('cond-defined-cross-nested', set())
        for header, line in (('u', 1), ('v', 4), ('w', 1), ('x', 2)):
            self.assertIn(('include/%s.h' % header, line, 'M'), cross)

    def test_multi_site_macros_by_what_decides_them(self):
        found = self.rows({
            # One #if chain's branches: exclusive.
            SDK + 'n.h': '#if A_SET\n#define N 1\n#elif B_SET\n#define N 2\n#else\n#define N 3\n#endif\n',
            # Own #ifndef: protected; the open one alone meets only protected sites.
            SDK + 'p.h': '#ifndef P\n#define P (a)\n#endif\nint p;\n',
            SDK + 'q.h': '#define P (b)\n',
            # The negative control: two unprotected, different bodies.
            SDK + 'r.h': '#define R 1\n',
            SDK + 's.h': '#define R 2\n',
            # Different variants only: exclusive.
            SDK + 'x.h': '#if __x86_64__\n#define X 1\n#endif\n',
            SDK + 'y.h': '#if __x86_64__\n#define X 2\n#endif\n#define Z 1\n',
            SDK + 'z.h': '#if __x86_64__\n#define Z 1\n#endif\n'},
            active={'arm64': {(SDK + 'x.h', 2), (SDK + 'r.h', 1), (SDK + 's.h', 1), (SDK + 'q.h', 1),
                              (SDK + 'y.h', 4), (SDK + 'n.h', 2), (SDK + 'n.h', 4), (SDK + 'n.h', 6)},
                    'x86_64': {(SDK + 'y.h', 2), (SDK + 'r.h', 1), (SDK + 's.h', 1), (SDK + 'q.h', 1),
                               (SDK + 'y.h', 4), (SDK + 'z.h', 2), (SDK + 'n.h', 2), (SDK + 'n.h', 4), (SDK + 'n.h', 6)}})
        self.assertEqual({item for item in found['macro-multi-site-exclusive'] if item[2] in ('N', 'X')},
                         {('include/n.h', 2, 'N'), ('include/n.h', 4, 'N'), ('include/n.h', 6, 'N'),
                          ('include/x.h', 2, 'X'), ('include/y.h', 2, 'X')})
        self.assertEqual(found['macro-multi-site-differ-own-ifndef'], {('include/p.h', 2, 'P')})
        self.assertEqual(found['macro-multi-site-differ-single-open'], {('include/q.h', 1, 'P')})
        self.assertEqual(found['macro-multi-site-differ-open'], {('include/r.h', 1, 'R'), ('include/s.h', 1, 'R')})
        self.assertEqual(found['macro-multi-site-same'], {('include/y.h', 4, 'Z'), ('include/z.h', 2, 'Z')})

    def index_with(self, sources: dict, values: dict):
        import census
        texts = {path: census.HeaderText(path, text.split('\n')) for path, text in sources.items()}
        index = census.Index(texts, set(values['v']))
        index.set_values(values, values)
        return texts, index

    def test_a_line_no_variant_can_reach(self):
        # The SDK's `#pragma GCC poison` under -fshort-wchar only (_stdlib.h:392), the version-hash
        # #error (Availability.h:621: every SDK copy defines the hash alike), z/OS's `#pragma map`.
        # The negative controls: a condition a variant meets, and one on an unknown body.
        sources = {
            SDK + 'p.h': ('#if !defined(__cplusplus) && defined(__WCHAR_MAX__) && __WCHAR_MAX__ <= 0xffffU\n'
                          '#pragma GCC poison mbtowc\n#endif\n'
                          '#ifndef HASH\n#define HASH 93585900U\n#elif HASH != 93585900U\n#pragma GCC error "x"\n#endif\n'
                          '#if defined(__MVS__)\n#pragma map(f, "F")\n#endif\n'
                          '#if __LP64__ && __has_feature(modules)\n#warning modules\n#endif\n'
                          '#if __LP64__ ? 1 : 0\n#pragma GCC warning "lp64"\n#endif\n'
                          '#if ODD > 2\n#pragma GCC error "odd"\n#endif\n'),
            SDK + 'q.h': '#ifndef HASH\n#define HASH 93585900U\n#endif\n#define ODD foo()\nint q;\n'}
        import census
        texts, index = self.index_with(sources, {'v': {'__WCHAR_MAX__': '2147483647', '__LP64__': '1',
                                                      '__has_feature(modules)': '0'}})
        text = texts[SDK + 'p.h']
        self.assertFalse(index.reachable(text, 2, None))
        self.assertFalse(index.reachable(text, 7, None))
        self.assertFalse(index.reachable(text, 10, None))
        self.assertFalse(index.reachable(text, 13, None))
        self.assertTrue(index.reachable(text, 16, None))
        self.assertTrue(index.reachable(text, 19, None))
        found = {}
        for kind, file, line, name, detail in census.text_rows(texts, index):
            found.setdefault(kind, set()).add(line)
        self.assertEqual(found['pragma-GCC-poison-inactive'], {2})
        self.assertEqual(found['pragma-GCC-error-inactive'], {7})
        self.assertEqual(found['pragma-map-inactive'], {10})
        self.assertEqual(found['diagnostic-warning-inactive'], {13})
        self.assertEqual(found['pragma-GCC-warning-possible'], {16})
        self.assertEqual(found['pragma-GCC-error-possible'], {19})
        self.assertIsNone(census.rule_of('pragma-GCC-error-possible'))
        self.assertEqual(census.rule_of('pragma-GCC-poison-inactive')[0], 'F12')

    def test_sites_a_reading_reads_together_meet(self):
        import census
        sources = {SDK + 'a.h': '#define A 1\nint a;\n', SDK + 'b.h': '#define A 2\nint b;\n',
                   SDK + 'c.h': '#define A 3\nint c;\n'}
        texts = {path: census.HeaderText(path, text.split('\n')) for path, text in sources.items()}
        index = census.Index(texts, set())
        seen = {'v': {(SDK + 'a.h', 1), (SDK + 'b.h', 1)}}
        entered = {SDK + 'a.h': {'v'}, SDK + 'b.h': {'v'}, SDK + 'c.h': set()}
        met = {'A': [('v', 'b.h', (SDK + 'a.h', 1), (SDK + 'b.h', 1))]}
        rows = {(row[1], row[0]) for row in census.macro_site_rows(texts, index, seen, entered, met)}
        self.assertEqual(rows, {('include/a.h', 'macro-multi-site-differ-met'), ('include/b.h', 'macro-multi-site-differ-met'),
                                ('include/c.h', 'macro-site-inactive')})
        # The negative control: the same sites, not read together, are open (order-dependent).
        rows = {(row[1], row[0]) for row in census.macro_site_rows(texts, index, seen, entered, {})}
        self.assertIn(('include/a.h', 'macro-multi-site-differ-open'), rows)

    def test_a_site_under_fixed_conditions_no_listing_read_is_never_reached(self):
        # d.h's B is under `#ifdef NOWHERE` (no header defines it: Q6) and no listing read it;
        # the negative control: e.h's B is under `#ifdef CROSS`, which f.h defines: order decides.
        import census
        sources = {SDK + 'd.h': '#ifdef NOWHERE\n#define B 1\n#endif\nint d;\n',
                   SDK + 'e.h': '#ifdef CROSS\n#define B 2\n#endif\nint e;\n',
                   SDK + 'f.h': '#define CROSS 1\n#define B 3\nint f;\n'}
        texts = {path: census.HeaderText(path, text.split('\n')) for path, text in sources.items()}
        index = census.Index(texts, set())
        seen = {'v': {(SDK + 'f.h', 1), (SDK + 'f.h', 2)}}
        entered = {path: {'v'} for path in sources}
        rows = {(row[1], row[0]) for row in census.macro_site_rows(texts, index, seen, entered, {})}
        self.assertIn(('include/d.h', 'macro-site-inactive'), rows)
        self.assertIn(('include/e.h', 'macro-multi-site-differ-open'), rows)

    def test_indirect_only_and_scoped_and_compiler_sites(self):
        import census
        sources = {
            # dispatch/queue.h's shape, and its umbrella; the negative controls: an #error with code
            # beside it, and one whose macro no other header defines.
            SDK + 'u.h': '#define __U_INDIRECT__\n#include <q.h>\n',
            SDK + 'q.h': '#ifndef __U_INDIRECT__\n#error "u.h" \\\n  "more"\n#include <b.h> // for HeaderDoc\n#endif\nint q;\n',
            SDK + 'r.h': '#ifndef __U_INDIRECT__\n#error "u.h"\nint r;\n#endif\n',
            SDK + 's.h': '#ifndef __S_ALONE__\n#error "s"\n#endif\nint s;\n'}
        texts = {path: census.HeaderText(path, text.split('\n')) for path, text in sources.items()}
        index = census.Index(texts, set())
        self.assertEqual(census.indirect_only(texts[SDK + 'q.h'], 2, index), '__U_INDIRECT__')
        self.assertEqual(census.indirect_only(texts[SDK + 'r.h'], 2, index), '')
        self.assertEqual(census.indirect_only(texts[SDK + 's.h'], 2, index), '')
        # clang's intrinsics: each header undefines its __DEFAULT_FN_ATTRS at its end, with no include
        # between: they never meet. The negative control: an include inside the scope.
        clang = '/toolchain/lib/clang/23/include/'
        sources = {clang + 'x.h': '#define A 1\nint x;\n#undef A\n', clang + 'y.h': '#define A 2\nint y;\n#undef A\n',
                   clang + 'z.h': '#define A 3\n#include <w.h>\n#undef A\n'}
        texts = {path: census.HeaderText(path, text.split('\n')) for path, text in sources.items()}
        index = census.Index(texts, set())
        rows = {(row[1], row[0]) for row in census.macro_site_rows(texts, index, None, None, {})}
        self.assertIn(('z.h', 'macro-multi-site-compiler-internal'), rows)
        alone = {path: text for path, text in texts.items() if not path.endswith('z.h')}
        rows = {(row[1], row[0]) for row in census.macro_site_rows(alone, census.Index(alone, set()), None, None, {})}
        self.assertEqual(rows, {('x.h', 'macro-multi-site-exclusive'), ('y.h', 'macro-multi-site-exclusive')})
        self.assertEqual(census.scope_end(texts[clang + 'x.h'], 1, 'A'), 3)
        self.assertIsNone(census.scope_end(texts[clang + 'z.h'], 1, 'A'))
        # An SDK site a listing read against clang's: reproduced as is.
        sources = {SDK + 'math.h': '#define NAN 1\nint m;\n', clang + 'n.h': '#undef NAN\n#define NAN 2\nint n;\n'}
        texts = {path: census.HeaderText(path, text.split('\n')) for path, text in sources.items()}
        index = census.Index(texts, set())
        met = {'NAN': [('v', 'math.h', (SDK + 'math.h', 1), (clang + 'n.h', 2))]}
        rows = {(row[1], row[0]) for row in census.macro_site_rows(texts, index, {'v': {(SDK + 'math.h', 1), (clang + 'n.h', 2)}},
                                                                   None, met)}
        self.assertIn(('include/math.h', 'macro-multi-site-compiler-meets-sdk'), rows)

    def test_listing_meetings(self):
        import census
        listing = fragments_listing = __import__('fragments').Listing()
        listing.defines = {SDK + 'a.h': [(1, 'A', 'h1')], SDK + 'b.h': [(1, 'A', 'h2'), (3, 'A', 'h3')],
                           SDK + 'c.h': [(1, 'A', 'h3')]}
        listing.undefs = {SDK + 'b.h': [(2, 'A')]}
        listing.line_seq = {SDK + 'a.h': {1: 10}, SDK + 'b.h': {1: 20, 2: 21, 3: 22}, SDK + 'c.h': {1: 30}}
        found = census.meetings(listing)
        self.assertEqual(found, {'A': [((SDK + 'a.h', 1), (SDK + 'b.h', 1))]})

    def test_a_skipped_include_resolves_in_clangs_search_order(self):
        # clang's own headers first, then the SDK's usr/include; an #include_next continues after
        # the directory its includer was found in. The negative controls: a name no directory holds,
        # and an #include_next from the last directory.
        import generate
        import os
        import tempfile
        with tempfile.TemporaryDirectory() as root:
            resource = os.path.join(root, 'clang/23/include')
            sdk = os.path.join(root, 'sdk')
            include = os.path.join(sdk, 'usr/include')
            for path in (resource + '/stdint.h', resource + '/__stddef_null.h', include + '/stdint.h', include + '/sys/x.h'):
                os.makedirs(os.path.dirname(path), exist_ok=True)
                open(path, 'w').close()

            class Stub:
                pass
            run_ = Stub()
            run_.sdk = sdk
            run_.canonical = os.path.realpath
            run_.search_path = lambda: [os.path.realpath(resource), os.path.realpath(include)]
            locate = lambda *arguments: generate.Run.locate(run_, *arguments)
            self.assertEqual(locate('__stddef_null.h', True, resource + '/stddef.h', 'include'),
                             os.path.realpath(resource + '/__stddef_null.h'))
            self.assertEqual(locate('stdint.h', True, include + '/sys/x.h', 'include'), os.path.realpath(resource + '/stdint.h'))
            self.assertEqual(locate('stdint.h', True, os.path.realpath(resource + '/stdint.h'), 'include_next'),
                             os.path.realpath(include + '/stdint.h'))
            self.assertIsNone(locate('nowhere.h', True, include + '/sys/x.h', 'include'))
            self.assertIsNone(locate('stdint.h', True, os.path.realpath(include + '/stdint.h'), 'include_next'))

    def test_coverage_fails_a_row_no_rule_covers(self):
        import census
        row = lambda kind, detail='': {'class': kind, 'file': 'include/a.h', 'line': 3, 'name': 'M', 'detail': detail,  # noqa: E731
                                       'variants': ['arm64 c']}
        failures, report = census.coverage({'rows': [row('once-block'), row('cond-defined-guard'), row('diagnostic-warning-possible'),
                                                     row('macro-multi-site-compiler-meets-sdk', 'read with x.h:1 in math.h (arm64 c)')]})
        self.assertEqual(failures, [])
        self.assertEqual(report, ['#warning at include/a.h:3: a variant can reach it (arm64 c)',
                                  "macro M at include/a.h:3: read against clang's definition (arm64 c)"])
        # The negative controls: an uncovered class, a reachable #error, a class no rule knows.
        failures, _ = census.coverage({'rows': [row('macro-multi-site-differ-open'), row('diagnostic-error-possible'),
                                                row('stxmac-new-class')]})
        self.assertEqual(len(failures), 3)

    def test_include_cycles(self):
        import census
        rows = census.cycle_rows({SDK + 'a.h': {SDK + 'b.h'}, SDK + 'b.h': {SDK + 'a.h'}, SDK + 'c.h': {SDK + 'a.h'}})
        self.assertEqual(sorted((row[0], row[1]) for row in rows), [('include-cycle', 'include/a.h'),
                                                                    ('include-cycle', 'include/b.h')])


class LanguageTests(unittest.TestCase):
    def test_umbrella_headers_test_the_languages_that_read_each_header(self):
        # Q1: a header every language reads stands bare; one C++ reads only, one Objective-C reads
        # only, under their tests. The negative control: no header is written twice or dropped.
        import generate
        languages = {'stdio.h': set(emit.LANGUAGES), 'cxxonly.h': {'objc', 'plain'},
                     'Foundation/Foundation.h': {'objc', 'objc-c'}, 'objcxx.h': {'objc'}}
        text = generate.umbrella_header('G', 'system', sorted(languages), languages, [])
        self.assertIn('#define G\n\n#include <stdio.h>\n', text)
        self.assertIn('#if defined(__cplusplus)\n#include <cxxonly.h>\n#endif', text)
        self.assertIn('#if defined(__OBJC__)\n#include <Foundation/Foundation.h>\n#endif', text)
        self.assertIn('#if defined(__OBJC__) && defined(__cplusplus)\n#include <objcxx.h>\n#endif', text)
        for header in languages:
            self.assertEqual(text.count('<%s>' % header), 1)

    def test_a_layout_check_names_only_what_its_language_declares(self):
        import generate
        known = {'struct stat', 'NSRect', 'size_t'}
        for spelled in ('struct stat', 'NSRect', 'unsigned long', 'const size_t'):
            self.assertTrue(generate.layout_spelled_in(spelled, known), spelled)
        # The negative controls: a C++ record, a class C does not declare, a template.
        for spelled in ('struct kinfo_proc::eproc', 'NSObject', 'struct other', 'atomic<int>'):
            self.assertFalse(generate.layout_spelled_in(spelled, known), spelled)


class BeyondRootsTests(unittest.TestCase):
    def test_min_max_and_nil_take_the_form_the_probe_observed(self):
        import generate
        minimum = generate.FORMS['MIN']
        # Ordered, the yielded argument evaluated twice (sys/param.h) or once (Foundation).
        self.assertEqual(generate.minmax_text('MIN', minimum, ('int', 1 | 2 << 1), 'c'),
                         '#define MIN(a, b) (((a) < (b)) ? (a) : (b))')
        self.assertIn('__typeof__(a) stxmac_min_a = (a);', generate.minmax_text('MIN', minimum, ('int', 1 | 1 << 1), 'c'))
        self.assertIn('> (b)', generate.minmax_text('MAX', generate.FORMS['MAX'], ('int', 1 | 2 << 1), 'objc'))
        nil = generate.FORMS['nil']
        self.assertEqual(generate.null_text('nil', nil, ('int', 1 | 8 << 1 | 1 << 8), 'objc'), '#define nil nullptr')
        self.assertEqual(generate.null_text('nil', nil, ('int', 1 | 8 << 1), 'plain'), '#define nil __null')
        self.assertEqual(generate.null_text('nil', nil, ('int', 1 | 8 << 1 | 1 << 8), 'objc-c'), '#define nil ((void *)0)')
        # The negative controls: an order not kept, three evaluations, not a null pointer, not observed.
        self.assertIsNone(generate.minmax_text('MIN', minimum, ('int', 2 << 1), 'c'))
        self.assertIsNone(generate.minmax_text('MIN', minimum, ('int', 1 | 3 << 1), 'c'))
        self.assertIsNone(generate.null_text('nil', nil, ('int', 8 << 1), 'c'))
        self.assertIsNone(generate.null_text('nil', nil, None, 'c'))

    def test_each_minmax_site_takes_its_own_headers_definition(self):
        import generate
        minimum = generate.FORMS['MIN']
        # sys/param.h alone evaluates the yielded argument twice, Foundation's NSObjCRuntime.h once:
        # each fragment writes its own, so the one in force follows the include order as the SDK's.
        observations = {'sys/param.h': ('int', 1 | 2 << 1), 'Foundation/NSObjCRuntime.h': ('int', 1 | 1 << 1)}
        self.assertEqual(generate.site_include('include/sys/param.h'), 'sys/param.h')
        self.assertEqual(generate.site_include('frameworks/Foundation/NSObjCRuntime.h'), 'Foundation/NSObjCRuntime.h')
        self.assertEqual(generate.site_include(''), '')
        param = generate.minmax_site_text('MIN', minimum, 'include/sys/param.h', observations, 'objc')
        foundation = generate.minmax_site_text('MIN', minimum, 'frameworks/Foundation/NSObjCRuntime.h', observations, 'objc')
        self.assertEqual(param, '#define MIN(a, b) (((a) < (b)) ? (a) : (b))')
        self.assertIn('__typeof__(a) stxmac_min_a = (a);', foundation)
        self.assertNotEqual(param, foundation)
        # A site whose header was not read alone has no text of ours: the run fails there.
        self.assertIsNone(generate.minmax_site_text('MIN', minimum, 'include/sys/cdefs.h', observations, 'objc'))
        probe = generate.minmax_statement('MAX', generate.FORMS['MAX'])
        self.assertIn('MAX(3, 5) == 5 && MAX(5, 3) == 5', probe)
        self.assertIn('stxmac_u("form:MAX"', probe)

    def test_a_macro_beyond_roots_is_written_only_in_a_form_that_needs_nothing_new(self):
        import generate
        blocks = {}
        for block in (emit.Block('macro-value', 'EXTRA_VALUE', '#define EXTRA_VALUE 1'),
                      emit.Block('macro-symbol', 'EXTRA_ALIAS', '#define EXTRA_ALIAS other', {('variable', 'other')}),
                      emit.Block('macro-symbol', 'ROOT_ALIAS', '#define ROOT_ALIAS other', {('variable', 'other')}),
                      emit.Block('macro-symbol', 'EXTRA_ENUM', '#define EXTRA_ENUM ((e_t)1)', {('typedef', 'e_t')}),
                      emit.Block('typedef', 'e_t', 'typedef int e_t;')):
            blocks[block.key] = block
        lines = generate.drop_unready_macros(blocks, {'EXTRA_VALUE', 'EXTRA_ALIAS', 'EXTRA_ENUM'})
        self.assertEqual(lines, ['macro EXTRA_ALIAS: its form needs variable other, which nothing else selects'])
        self.assertEqual({block.name for block in blocks.values()}, {'EXTRA_VALUE', 'EXTRA_ENUM', 'ROOT_ALIAS', 'e_t'})
        # One body at every site, or none of ours: the negative control differs at a site.
        self.assertFalse(generate.differing_sites('M', {'M': [('a.h', 1, 'x'), ('b.h', 2, 'x')]}))
        self.assertTrue(generate.differing_sites('M', {'M': [('a.h', 1, 'x'), ('b.h', 2, 'y')]}))

    def test_a_macro_our_sources_name_without_a_form_fails(self):
        import generate
        run_ = generate.Run.__new__(generate.Run)
        run_.tokens = {'WRITTEN', 'NO_FORM', 'COMPILERS', 'clang_own', 'declared_too', '__END_DECLS', 'assert'}
        run_.macro_info = {name: {'file': SDK + 'a.h', 'function_like': name == 'NO_FORM'} for name in run_.tokens}
        run_.macro_info['clang_own'] = {'file': '/toolchain/lib/clang/23/include/stddef.h', 'function_like': False}
        run_.predefined = {'COMPILERS'}
        run_.macro_declared = {'declared_too'}
        blocks = {emit.VARIANTS[0]: {('macro-value', 'WRITTEN'): emit.Block('macro-value', 'WRITTEN', '#define WRITTEN 1'),
                                     ('form', '__BEGIN_DECLS'): emit.Block('form', '__BEGIN_DECLS', '')}}
        run_.graphs = {}
        self.assertEqual(run_.unformed_macros(blocks), ['macro NO_FORM: roots.txt names it and no form of ours writes it '
                                                        '(function-like)'])
        # Q9 class h: an include guard our sources name is written by the fragment's guard, under the
        # SDK's name. The negative control: a guard no fragment defines fails.
        run_.tokens.add('_SYS_PARAM_H_')
        run_.macro_info['_SYS_PARAM_H_'] = {'file': SDK + 'sys/param.h', 'function_like': False}
        self.assertEqual(len(run_.unformed_macros(blocks)), 2)
        graph = __import__('fragments').Graph()
        graph.guards = {SDK + 'sys/param.h': '_SYS_PARAM_H_'}
        run_.graphs = {emit.VARIANTS[0]: graph}
        self.assertEqual(len(run_.unformed_macros(blocks)), 1)


class ExpansionTests(unittest.TestCase):
    """Q9's 46 macros of roots.txt with no form (gen19.log), by class: the expansion form."""

    def expander(self, definitions: dict, written=()):
        import expansion
        final = set(definitions)

        def families(prefix, suffix):
            if prefix:
                return sorted(name for name in final if name.startswith(prefix) and name[len(prefix):] in final)
            return sorted(name for name in final if name.endswith(suffix) and name[:-len(suffix)] in final)
        return expansion.Expander(lambda name: definitions.get(name), lambda name: name in set(written), families)

    def test_a_keyword_and_alias_objects(self):
        import expansion
        expander = self.expander({'__inline': ('', 'inline'), '__restrict': ('', ''), 'msqid_ds': ('', '__msqid_ds_new'),
                                  'NOESCAPE': ('', '__attribute__((__noescape__))'), 'complex': ('', '_Complex'),
                                  'I': ('', '_Complex_I'), '_Complex_I': ('', '(__extension__ 1.0iF)')})
        self.assertEqual(expander.form('__inline'), ('#define __inline inline', []))
        self.assertEqual(expander.form('__restrict'), ('#define __restrict', []))
        self.assertEqual(expander.form('msqid_ds'), ('#define msqid_ds __msqid_ds_new', ['__msqid_ds_new']))
        self.assertEqual(expander.form('NOESCAPE'), ('#define NOESCAPE __attribute__ ( ( __noescape__ ) )', []))
        self.assertEqual(expander.form('I'), ('#define I ( __extension__ 1.0iF )', []))
        # The negative control: an alias to a tag nothing declares is a name the reach cannot meet.
        deps, missing = expansion.resolve(['__msqid_ds_new'], {'__shmid_ds_new': {('record', 'struct __shmid_ds_new')}},
                                          lambda name: set())
        self.assertEqual((deps, missing), (set(), ['__msqid_ds_new']))
        deps, _ = expansion.resolve(['__msqid_ds_new'], expansion.block_keys(
            {('record', 'struct __msqid_ds_new'): emit.Block('record', 'struct __msqid_ds_new', '')}), lambda name: set())
        self.assertEqual(deps, {('record', 'struct __msqid_ds_new')})

    def test_b_integer_constant_macros_keep_their_paste(self):
        expander = self.expander({'INT64_C': ('(v)', '(v ## LL)'), 'UINT16_C': ('(v)', '(v)'), 'LL': ('', 'oops')})
        self.assertEqual(expander.form('INT64_C'), ('#define INT64_C(v) ( v ## LL )', []))
        self.assertEqual(expander.form('UINT16_C'), ('#define UINT16_C(v) ( v )', []))
        # The negative control: a suffix paste forms no support macro, even beside one named LL.
        self.assertEqual(expander.support, set())

    def test_c_builtin_wrappers_name_what_they_call(self):
        import expansion
        expander = self.expander({'isgreater': ('(x,y)', '__builtin_isgreater((x),(y))'),
                                  'CFSTR': ('(cStr)', '((CFStringRef) __builtin___CFStringMakeConstantString ("" cStr ""))'),
                                  'fpclassify': ('(x)', '(sizeof(x) == sizeof(float) ? __fpclassifyf((float)(x)) : '
                                                        '__fpclassifyd((double)(x)))'),
                                  'Block_copy': ('(...)', '((__typeof(__VA_ARGS__))_Block_copy(FORGE(const void *, '
                                                          '(const void *)(__VA_ARGS__))))'),
                                  'FORGE': ('(T, P)', '((T)(P))')})
        self.assertEqual(expander.form('isgreater'), ('#define isgreater(x, y) __builtin_isgreater ( ( x ) , ( y ) )', []))
        self.assertEqual(expander.form('CFSTR')[1], ['CFStringRef'])
        self.assertEqual(expander.form('fpclassify')[1], ['__fpclassifyf', '__fpclassifyd'])
        text, names = expander.form('Block_copy')
        self.assertEqual(names, ['_Block_copy'])
        self.assertNotIn('FORGE', text)
        self.assertTrue(text.startswith('#define Block_copy(...) '))
        # The negative control: a call to a function we do not declare is missing.
        self.assertEqual(expansion.resolve(['__fpclassifyf'], {}, lambda name: set())[1], ['__fpclassifyf'])

    def test_d_pragma_macros_name_nothing_in_their_pragma(self):
        expander = self.expander({'BEGIN': ('', '_Pragma("clang assume_nonnull begin")'),
                                  'PUSH': ('', '_Pragma("clang diagnostic push") unknown_name')})
        self.assertEqual(expander.form('BEGIN'), ('#define BEGIN _Pragma ( "clang assume_nonnull begin" )', []))
        # The negative control: a name outside the pragma is still a name.
        self.assertEqual(expander.form('PUSH')[1], ['unknown_name'])

    def test_e_availability_at_our_configuration(self):
        definitions = {'AVAILABLE_10_6': ('', 'STARTING(__MAC_10_6, __IPHONE_COMPAT)'),
                       'STARTING': ('(_osx,_ios)', '__AV_INTERNAL##_osx'), '__MAC_10_6': ('', '1060'),
                       '__AV_INTERNAL__MAC_10_6': ('', '__attribute__((availability(macosx,introduced=10.6)))'),
                       '__AV_INTERNAL_OTHER': ('', 'x'), 'SIZE': ('(...)', '__attribute__((alloc_size(__VA_ARGS__)))')}
        expander = self.expander(definitions)
        self.assertEqual(expander.form('AVAILABLE_10_6'),
                         ('#define AVAILABLE_10_6 __attribute__ ( ( availability ( macosx , introduced = 10.6 ) ) )', []))
        self.assertEqual(expander.form('STARTING'), ('#define STARTING(_osx, _ios) __AV_INTERNAL ## _osx', []))
        self.assertEqual(expander.form('SIZE'), ('#define SIZE(...) __attribute__ ( ( alloc_size ( __VA_ARGS__ ) ) )', []))
        # What the paste of a parameter can form is written too: only names whose other part is a
        # macro an argument can be (the negative control: __AV_INTERNAL_OTHER is not).
        self.assertEqual(expander.support, {'__AV_INTERNAL__MAC_10_6'})

    def test_f_declaration_macros_expand_to_their_declarations(self):
        definitions = {'DECL': ('(name)', 'SUBCLASS(name, dispatch_object)'),
                       'SUBCLASS': ('(name, super)', '@protocol OS_##name <OS_##super> @end '
                                                    'typedef NSObject<OS_##name> * name##_t'),
                       'OS_OBJECT_EXPORT': ('', 'extern'), 'object': ('', 'x')}
        expander = self.expander(definitions)
        text, names = expander.form('DECL')
        self.assertEqual(text, '#define DECL(name) @ protocol OS_ ## name < OS_dispatch_object > @ end '
                               'typedef NSObject < OS_ ## name > * name ## _t')
        self.assertEqual(names, ['OS_dispatch_object', 'NSObject'])
        # The negative control: a paste forming a new name (OS_##name) writes no OS_ macro.
        self.assertEqual(expander.support, set())

    def test_g_expression_macros_of_their_parameters(self):
        import expansion
        definitions = {'WIFSTOPPED': ('(x)', '(_WSTATUS(x) == _WSTOPPED && WSTOPSIG(x) != 0x13)'),
                       '_WSTATUS': ('(x)', '(_W_INT(x) & 0177)'), '_W_INT': ('(w)', '(*(int *)&(w))'),
                       '_WSTOPPED': ('', '0177'), 'WSTOPSIG': ('(x)', '(_W_INT(x) >> 8)'),
                       'xdr_destroy': ('(xdrs)', 'if ((xdrs)->x_ops->x_destroy) (*(xdrs)->x_ops->x_destroy)(xdrs)'),
                       '_IOR': ('(g,n,t)', '_IOC(IOC_OUT, (g), (n), sizeof(t))'),
                       '_IOC': ('(inout,group,num,len)', '(inout | ((len & IOCPARM_MASK) << 16) | ((group) << 8) | (num))'),
                       'IOC_OUT': ('', '(__uint32_t)0x40000000'), 'IOCPARM_MASK': ('', '0x1fff'),
                       'BAD': ('(a, b)', '(a)')}
        expander = self.expander(definitions, written={'WSTOPSIG'})
        self.assertEqual(expander.form('WIFSTOPPED'), ('#define WIFSTOPPED(x) ( ( ( * ( int * ) & ( x ) ) & 0177 ) == 0177 '
                                                       '&& WSTOPSIG ( x ) != 0x13 )', ['WSTOPSIG']))
        self.assertEqual(expander.form('xdr_destroy')[1], [])
        text, names = expander.form('_IOR')
        self.assertEqual(names, ['__uint32_t'])
        self.assertNotIn('IOC_OUT', text)
        self.assertIn('sizeof ( t )', text)
        # The negative control: a definition the form cannot rebuild (arguments that do not fit).
        definitions['USE'] = ('(z)', 'BAD(z)')
        with self.assertRaises(expansion.Failure):
            self.expander(definitions).form('USE')

    def run_with_listing(self, definitions: dict, tokens: set):
        run_ = generate.Run.__new__(generate.Run)
        listing = fragments.Listing()
        for name, definition in definitions.items():
            listing.final[name] = name
            listing.bodies[name] = definition
        run_.umbrella_listing = lambda variant: listing
        run_.report, run_.form_failures, run_.classes, run_.extra_macros = [], [], {}, set()
        run_.tokens, run_.predefined, run_.macro_declared, run_.graphs = set(tokens), set(), set(), {}
        run_.macro_info = {name: {'file': SDK + 'AvailabilityMacros.h', 'function_like': bool(definition[0])}
                           for name, definition in definitions.items()}
        return run_

    def test_a_call_to_a_written_macro_that_pastes_is_expanded_with_its_arguments_as_written(self):
        # gen20/gen21, through Run.expansion_forms and Run.resolve_expansions as the M4 runs them:
        # AVAILABLE_MAC_OS_X_VERSION_10_6_AND_LATER calls __OSX_AVAILABLE_STARTING, a target we
        # write, which pastes its first parameter and drops its second, __IPHONE_COMPAT_VERSION
        # (whose body names __IPHONE_NA, not defined at the umbrella's end). Kept as a call with
        # expanded arguments the form named __IPHONE_NA and pasted 1060. The negative control: a
        # written macro that pastes nothing stays a call.
        definitions = {'AVAILABLE_10_6': ('', '__OSX_AVAILABLE_STARTING(__MAC_10_6, __IPHONE_COMPAT_VERSION)'),
                       '__OSX_AVAILABLE_STARTING': ('(_osx,_ios)', '__AVAILABILITY_INTERNAL##_osx'),
                       '__IPHONE_COMPAT_VERSION': ('', '__IPHONE_NA'), '__MAC_10_6': ('', '1060'),
                       '__AVAILABILITY_INTERNAL__MAC_10_6': ('', '__attribute__((availability(macosx,introduced=10.6)))'),
                       'PLAIN': ('', 'CALLED(__MAC_10_6)'), 'CALLED': ('(v)', '((v) + 1)')}
        run_ = self.run_with_listing(definitions, {'AVAILABLE_10_6', '__OSX_AVAILABLE_STARTING', 'PLAIN', 'CALLED'})
        run_.expansion_forms()
        variant = emit.VARIANTS[0]
        forms = run_.expansions[variant]
        self.assertEqual(forms['AVAILABLE_10_6'][0], '#define AVAILABLE_10_6 __attribute__ ( ( availability ( macosx , '
                                                    'introduced = 10.6 ) ) )')
        self.assertEqual(forms['PLAIN'][0], '#define PLAIN CALLED ( 1060 )')
        blocks = {('form', name): emit.Block('form', name, text) for name, (text, _) in forms.items()}
        run_.resolve_expansions(variant, blocks, {})
        self.assertEqual(run_.form_failures, [])
        self.assertEqual(blocks[('form', 'PLAIN')].deps, {('form', 'CALLED')})

    def test_an_sdk_macro_left_in_a_form_is_written_as_support(self):
        # A macro a form keeps as a name (one we write) whose block a variant does not write is
        # written in our form at resolution. The negative control: a non-macro we do not declare
        # still fails, also through a support macro.
        import expansion
        definitions = {'NA': ('', '99999'), 'HOLDS': ('', '(NA + undeclared_thing)'), 'STARTING': ('(a)', '(a)')}
        keys = {'STARTING': {('form', 'STARTING')}}
        late = expansion.Expander(lambda name: definitions.get(name), lambda name: name in keys, lambda p, s: [])
        added = {}
        deps, missing = expansion.resolve_with_support(['NA', 'STARTING'], keys, lambda name: set(), late, added)
        self.assertEqual((deps, missing), ({('form', 'NA'), ('form', 'STARTING')}, []))
        self.assertEqual(added, {'NA': ('#define NA 99999', set())})
        deps, missing = expansion.resolve_with_support(['USES_NAME', 'HOLDS'], keys, lambda name: set(), late, added)
        self.assertEqual(missing, ['USES_NAME', 'undeclared_thing'])
        self.assertIn(('form', 'HOLDS'), deps)

    def test_h_a_guard_our_sources_name_is_the_fragments_guard(self):
        # _SYS_PARAM_H_: our sources test it; the fragment of sys/param.h defines it under that name.
        # The negative control: a guard no source names is not written.
        import fragments
        sources = {SDK + 'sys/param.h': '#ifndef _SYS_PARAM_H_\n#define _SYS_PARAM_H_\nint p;\n#endif\n',
                   SDK + 'sys/other.h': '#ifndef _SYS_OTHER_H_\n#define _SYS_OTHER_H_\nint o;\n#endif\n'}
        param = (SDK + 'sys/param.h', [('define', '_SYS_PARAM_H_', ''), ('blank',), ('code',)])
        other = (SDK + 'sys/other.h', [('define', '_SYS_OTHER_H_', ''), ('blank',), ('code',)])
        case = FragmentTests('test_lines_follow_elided_locations')
        graph = case.order_case({'sys/param.h': param, 'sys/other.h': other},
                                ('/w/umbrella.h', [('include', 'sys/param.h', param), ('include', 'sys/other.h', other)]),
                                case.no_probe, sources=sources, construct=set(), written={'_SYS_PARAM_H_'})
        self.assertEqual(graph.guards, {SDK + 'sys/param.h': '_SYS_PARAM_H_'})
        files, _, _ = fragments.render({variant: graph for variant in emit.VARIANTS},
                                       {variant: {} for variant in emit.VARIANTS})
        self.assertIn('#define _SYS_PARAM_H_\n', files['include/stxmac/sdk/include/sys/param.h'])
        self.assertNotIn('include/stxmac/sdk/include/sys/other.h', files)


class ConstantProofTests(unittest.TestCase):
    """71298dc8's --check: CFPlugInCOM.h's IUnknownUUID (a CFUUIDGetConstantUUIDWithBytes call) and
    CGSession.h's kCGSessionUserIDKey (CFSTR) were written as the run's pointer addresses. A value
    form stands only on a compile-time proof; the rest take the expression form."""

    def run_with(self, classes: dict, constant: set):
        run_ = generate.Run.__new__(generate.Run)
        run_.classes = {name: dict(entry) for name, entry in classes.items()}
        run_.report, run_.work, run_.toolchain, run_.umbrella = [], pathlib.Path('/w'), None, None
        run_.pin = {'architectures': ['arm64', 'x86_64']}
        asked = []

        def trial(toolchain, arch, language, umbrella, work, name, candidates, prefix=''):
            # The compiler, as far as this test needs it: a constexpr initializer compiles when the
            # macro is a constant.
            asked.append(candidates)
            return [key for key, text in candidates.items() if ('constexpr' in text or 'static_assert' in text)
                    and key in constant]
        original = probes.trial
        probes.trial = trial
        try:
            run_.prove_constants()
        finally:
            probes.trial = original
        return run_, asked

    def test_a_function_like_sdk_macro_is_written_or_its_drop_fails_the_run(self):
        # The class: a function-like SDK macro FORMS has no form of was dropped with a report line
        # (arm_thread_state64_get_fp, which compiler-rt reaches by `arm_thread_state64_get_##r`).
        # It is an expansion target (its SDK definition, rebuilt), and one reached from a root
        # that the SDK defines in a variant and no block writes there fails the run.
        import types
        run_ = generate.Run.__new__(generate.Run)
        info = {'arm_thread_state64_get_fp': {'file': SDK + 'mach/arm/thread_status.h', 'function_like': True},
                'arm_thread_state64_get_sp': {'file': SDK + 'mach/arm/thread_status.h', 'function_like': True},
                'arm_thread_state64_get_lr': {'file': SDK + 'mach/arm/thread_status.h', 'function_like': True},
                '__darwin_arm_thread_state64_get_sp': {'file': SDK + 'mach/arm/_structs.h', 'function_like': True},
                'OTHER_MACRO': {'file': SDK + 'o.h', 'function_like': True},
                'KEEP_OUT': {'file': SDK + 'o.h', 'function_like': True}}
        run_.tokens = {'arm_thread_state64_get_', 'arm_thread_state64_get_sp', '__darwin_arm_thread_state64_get_sp'}
        pasted = generate.pasted_macros(run_.tokens, info, set())
        # A root that is a paste's prefix reaches what it begins; the negative control: a whole name
        # (no trailing `_`) reaches nothing beyond itself.
        self.assertEqual(pasted, {'arm_thread_state64_get_fp', 'arm_thread_state64_get_lr', 'arm_thread_state64_get_sp'})
        self.assertEqual(generate.pasted_macros({'OTHER'}, info, set()), set())
        # Nor does a trailing-`_` root with no sibling root naming a macro it begins (a member
        # name, `_`): the evidence of a paste is a root of the same family.
        self.assertEqual(generate.pasted_macros({'arm_thread_state64_get_', '_', 'OTHER_'}, info, set()), set())
        run_.tokens |= pasted
        run_.macro_info, run_.predefined, run_.macro_declared, run_.graphs = info, set(), set(), {}
        run_.classes = {}
        run_.extra_macros = {'OTHER_MACRO'}
        # The negative control: the function-like macro FORMS covers keeps our form, never the SDK's.
        self.assertIn('__darwin_arm_thread_state64_get_sp', generate.FORMS)
        self.assertEqual(run_.expansion_targets(),
                         {'arm_thread_state64_get_fp', 'arm_thread_state64_get_lr', 'arm_thread_state64_get_sp',
                          'OTHER_MACRO'})
        arm = [variant for variant in emit.VARIANTS if variant[0] == 'arm64']
        listings = {variant: types.SimpleNamespace(final={'arm_thread_state64_get_fp': 'a', 'arm_thread_state64_get_lr': 'b'}
                                                   if variant in arm else {})
                    for variant in emit.VARIANTS}
        run_.umbrella_listing = lambda variant: listings[variant]
        run_.wants_form = lambda name: False
        written = {variant: {('form', 'arm_thread_state64_get_fp'): emit.Block('form', 'arm_thread_state64_get_fp', 'x')}
                   for variant in arm}
        failures = run_.unwritten_macros(written)
        # get_lr is unwritten where arm64 defines it: one fault per arm64 variant, none on x86_64,
        # whose SDK defines neither (the per-variant condition, not a drop).
        self.assertEqual(failures, ['macro arm_thread_state64_get_lr on %s %s: reached from a root, defined by the SDK '
                                    'there, and not written' % variant for variant in arm])
        original = dict(generate.UNWRITTEN)
        generate.UNWRITTEN['arm_thread_state64_get_lr'] = 'the reason it is not written'
        try:
            self.assertEqual(run_.unwritten_macros(written), [])
        finally:
            generate.UNWRITTEN.clear()
            generate.UNWRITTEN.update(original)

    def test_runtime_values_take_the_expression_form_and_constants_keep_their_value(self):
        classes = {'kCGSessionUserIDKey': {'kind': 'pointer', 'type': 'CFStringRef'},
                   'IUnknownUUID': {'kind': 'pointer', 'type': 'CFUUIDRef'},
                   'PAGE_SIZE_NOW': {'kind': 'int', 'type': 'int'},
                   'MAXPATHLEN': {'kind': 'int', 'type': 'int'}}
        run_, asked = self.run_with(classes, {'MAXPATHLEN'})
        self.assertEqual(set(run_.classes), {'MAXPATHLEN'})
        self.assertEqual(run_.proven, {'MAXPATHLEN'})
        # The proof is asked of every architecture, never of a pointer.
        self.assertEqual(len(asked), 2)
        self.assertEqual(set(asked[0]), {'PAGE_SIZE_NOW', 'MAXPATHLEN'})
        self.assertIn('constexpr __UINT64_TYPE__', asked[0]['MAXPATHLEN'])
        # The ones that left the classes are expression-form targets.
        run_.tokens = set(classes)
        run_.macro_info = {name: {'file': SDK + 'CGSession.h', 'function_like': False} for name in classes}
        run_.predefined, run_.macro_declared, run_.graphs = set(), set(), {}
        self.assertEqual(run_.expansion_targets(), {'kCGSessionUserIDKey', 'IUnknownUUID', 'PAGE_SIZE_NOW'})
        # The audit, and its negative control: a value form with no proof, or pointer-typed, fails.
        blocks = {('macro-value', 'MAXPATHLEN'): emit.Block('macro-value', 'MAXPATHLEN', '#define MAXPATHLEN 1024')}
        self.assertEqual(run_.value_form_failures({emit.VARIANTS[0]: blocks}), [])
        run_.classes['PAGE_SIZE_NOW'] = {'kind': 'int'}
        run_.classes['kCGSessionUserIDKey'] = {'kind': 'pointer'}
        blocks[('macro-value', 'PAGE_SIZE_NOW')] = emit.Block('macro-value', 'PAGE_SIZE_NOW', '#define PAGE_SIZE_NOW 16384')
        blocks[('macro-value', 'kCGSessionUserIDKey')] = emit.Block('macro-value', 'kCGSessionUserIDKey', 'x')
        self.assertEqual(run_.value_form_failures({emit.VARIANTS[0]: blocks}),
                         ['macro PAGE_SIZE_NOW: a value form no compile-time proof stands behind',
                          'macro kCGSessionUserIDKey: a pointer-typed value form'])

    def test_a_null_pointer_macro_takes_the_expression_form_in_every_variant(self):
        # gen27: DISPATCH_APPLY_AUTO fell back to a pointer value form (an object candidate settled
        # as a pointer), SIG_DFL and LC_C_LOCALE failed afb53e7b's C null check. Ruled 2026-12-25: a
        # pointer-typed macro, null or not, takes the expression form, its tokens as each variant's
        # SDK has them. The negative control: an exported object stays its address form, with no
        # expression form written.
        objc = ('', '((dispatch_queue_t _Nullable)0)')
        definitions = {'objc': {'DISPATCH_APPLY_AUTO': objc}, 'objc-c': {'DISPATCH_APPLY_AUTO': objc, 'NULL': ('', '((void*)0)')},
                       'plain': {'DISPATCH_APPLY_AUTO': ('', '((dispatch_queue_t)0)'), 'NULL': ('', '__null')},
                       'c': {'DISPATCH_APPLY_AUTO': ('', '((dispatch_queue_t)0)'), 'NULL': ('', '((void*)0)')}}
        for language in ('objc', 'objc-c', 'plain', 'c'):
            definitions[language].update({'SIG_DFL': ('', '(void (*)(int))0'), 'LC_C_LOCALE': ('', '((locale_t)NULL)'),
                                          'NSApp': ('', 'NSAppObject')})
            definitions[language].setdefault('NULL', ('', '__null'))
        listings = {}
        for variant in emit.VARIANTS:
            listing = fragments.Listing()
            for name, definition in definitions[variant[1]].items():
                listing.final[name] = name + variant[1]
                listing.bodies[name + variant[1]] = definition
            listings[variant] = listing
        classes = {'DISPATCH_APPLY_AUTO': {'kind': 'object', 'type': 'dispatch_queue_t', 'object_type': 'dispatch_queue_t'},
                   'NSApp': {'kind': 'object', 'type': 'NSApplication *', 'object_type': 'NSApplication'},
                   'SIG_DFL': {'kind': 'pointer', 'type': 'void (*)(int)'},
                   'LC_C_LOCALE': {'kind': 'pointer', 'type': 'locale_t'}}
        run_, _ = self.run_with(classes, set(classes))
        self.assertEqual(set(run_.classes), {'DISPATCH_APPLY_AUTO', 'NSApp'})  # pointers left, objects wait
        run_.umbrella_listing = lambda variant: listings[variant]
        run_.tokens = set(classes) | {'NULL'}
        run_.macro_info = {name: {'file': SDK + 'dispatch/queue.h', 'function_like': False} for name in run_.tokens}
        run_.macro_info['NULL']['file'] = '/toolchain/lib/clang/23/include/__stddef_null.h'
        run_.predefined, run_.macro_declared, run_.graphs, run_.extra_macros = set(), set(), {}, set()
        run_.form_failures = []
        run_.expansion_forms()
        # The probes: NSApp is an exported object's address, DISPATCH_APPLY_AUTO is null.
        run_.facts = {arch: {'values': {'macro:NSApp': ('pointer', 4096, 'NSAppObject', 0),
                                        'macro:DISPATCH_APPLY_AUTO': ('pointer', 0, '', 0)}} for arch in ('arm64', 'x86_64')}
        run_.settle_objects()
        self.assertEqual(set(run_.classes), {'NSApp'})
        for variant in emit.VARIANTS:
            forms = run_.forms(*variant)
            self.assertNotIn('NSApp', forms)
            texts = {name: forms[name]['text'] for name in ('DISPATCH_APPLY_AUTO', 'SIG_DFL', 'LC_C_LOCALE')}
            if variant[1] in ('objc', 'objc-c'):
                self.assertEqual(texts['DISPATCH_APPLY_AUTO'], '#define DISPATCH_APPLY_AUTO ( ( dispatch_queue_t _Nullable ) 0 )')
            else:
                self.assertEqual(texts['DISPATCH_APPLY_AUTO'], '#define DISPATCH_APPLY_AUTO ( ( dispatch_queue_t ) 0 )')
            self.assertEqual(texts['SIG_DFL'], '#define SIG_DFL ( void ( * ) ( int ) ) 0')
            expected = '( ( void * ) 0 )' if variant[1] in ('c', 'objc-c') else '__null'
            self.assertEqual(texts['LC_C_LOCALE'], '#define LC_C_LOCALE ( ( locale_t ) %s )' % expected)
        self.assertEqual(run_.form_failures, [])

    def test_language_words_are_clangs_per_language(self):
        # gen26: LC_C_LOCALE's form named __null, clang's C++ null keyword. The words come from the
        # pinned clang's tables per language (language_words.json); the negative control: __null
        # is no word of C, and an SDK name is none of any language.
        import expansion
        self.assertIn('__null', expansion.language_words('plain'))
        self.assertIn('__null', expansion.language_words('objc'))
        self.assertNotIn('__null', expansion.language_words('c'))
        self.assertIn('__bridge', expansion.language_words('objc-c'))
        self.assertNotIn('__bridge', expansion.language_words('c'))
        self.assertIn('__builtin_isgreater', expansion.language_words('c'))
        for language in ('objc', 'plain', 'c', 'objc-c'):
            self.assertNotIn('calloc', expansion.language_words(language))
            self.assertNotIn('dispatch_queue_t', expansion.language_words(language))
        expander = expansion.Expander(lambda name: {'LC_C_LOCALE': ('', '((locale_t)__null)')}.get(name),
                                      lambda name: False, lambda p, s: [], expansion.language_words('plain'))
        self.assertEqual(expander.form('LC_C_LOCALE')[1], ['locale_t'])

    def test_a_proof_on_one_architecture_only_is_none(self):
        # The negative control of the per-architecture proof: proven on arm64 alone is not proven.
        run_, _ = self.run_with({'HALF': {'kind': 'int'}}, set())
        self.assertEqual(run_.classes, {})

    def test_cfstr_takes_the_expression_form(self):
        import expansion
        definitions = {'kCGSessionUserIDKey': ('', 'CFSTR("kCGSSessionUserIDKey")'),
                       'CFSTR': ('(cStr)', '((CFStringRef) __builtin___CFStringMakeConstantString ("" cStr ""))'),
                       'IUnknownUUID': ('', 'CFUUIDGetConstantUUIDWithBytes(kCFAllocatorSystemDefault, 0x00, 0xC0)')}
        expander = expansion.Expander(lambda name: definitions.get(name), lambda name: False, lambda p, s: [])
        self.assertEqual(expander.form('kCGSessionUserIDKey'),
                         ('#define kCGSessionUserIDKey ( ( CFStringRef ) __builtin___CFStringMakeConstantString '
                          '( "" "kCGSSessionUserIDKey" "" ) )', ['CFStringRef']))
        self.assertEqual(expander.form('IUnknownUUID')[1], ['CFUUIDGetConstantUUIDWithBytes', 'kCFAllocatorSystemDefault'])


class SpellingTests(unittest.TestCase):
    def test_clang_sugar_in_what_we_write_is_found(self):
        # With builtins on, clang types fread as `__size_t (void *, __size_t, __size_t, FILE *)`;
        # no SDK header declares __size_t. Negative controls: the SDK's own spellings.
        files = {'include/stxmac/sdk/include/_stdio.h': 'extern __size_t fread(void *, __size_t, __size_t, FILE *);\n'
                                                         'extern size_t fwrite(const void *restrict, size_t, size_t, FILE *restrict);\n',
                 'include/stxmac/sdk/include/_types.h': 'typedef __darwin_size_t size_t;\ntypedef long __ptrdiff_t_x;\n',
                 'check/layout_check.c': '_Static_assert(sizeof(__ptrdiff_t) == 8, "size");\n',
                 'README.md': '__signed_size_t\n'}
        self.assertEqual(generate.sugar_spellings(files),
                         ['check/layout_check.c:1: _Static_assert(sizeof(__ptrdiff_t) == 8, "size");',
                          'include/stxmac/sdk/include/_stdio.h:1: extern __size_t fread(void *, __size_t, __size_t, FILE *);'])

    def test_the_sugar_names_are_clangs(self):
        import expansion
        import language_words
        self.assertEqual(expansion.WORDS['sugar'], ['__ptrdiff_t', '__signed_size_t', '__size_t'])
        text = ('StringRef PredefinedSugarType::getName(Kind KD) {\n  switch (KD) {\n  case Kind::SizeT:\n'
                '    return "__size_t";\n  case Kind::PtrdiffT:\n    return "__ptrdiff_t";\n  }\n}\n'
                'StringRef Other::getName() {\n  return "other";\n}\n')
        self.assertEqual(language_words.sugar(text), {'__size_t', '__ptrdiff_t'})

    def test_declarations_are_read_with_the_types_the_sdk_writes(self):
        # The AST dump the model reads asks for no builtin signatures (-fno-builtin), so a library
        # function's type is its declaration's.
        seen = []
        real = probes.run
        probes.run = lambda command, **keywords: seen.append(command)
        try:
            toolchain = probes.Toolchain('/llvm/bin/clang', '/sdk', '14.0', '/llvm/bin')
            probes.ast_dump(toolchain, 'arm64', 'c', pathlib.Path('/w/u.h'), pathlib.Path('/w/ast.json'))
        finally:
            probes.run = real
        self.assertIn('-fno-builtin', seen[0])
        self.assertIn('-ast-dump=json', seen[0])


class TreeCompileTests(unittest.TestCase):
    def files(self, declared: bool) -> dict:
        header = ('typedef int stxmac_test_t;\n' if declared else '') + 'extern stxmac_test_t stxmac_test_value;\n'
        files = {'include/stxmac/test.h': header}
        for unit in generate.COMPILE_UNITS:
            files[unit[0]] = '#include <stxmac/test.h>\n'
        return files

    def test_every_unit_compiles_for_every_architecture_and_an_error_fails(self):
        toolchain = probes.Toolchain('/llvm/bin/clang', '/sdk', '14.0', '/llvm/bin')
        commands = []

        def runner(command):
            commands.append(command)
            if command[-1].endswith('layout_check.c') and '-target' in command and 'x86_64' in command[command.index('-target') + 1]:
                return 1, command[-1] + ':1:8: error: unknown type name \'stxmac_test_t\'\n1 error generated.\n'
            return 0, ''
        with tempfile.TemporaryDirectory() as folder:
            tree = pathlib.Path(folder) / 'tree'
            failures = generate.compile_tree(toolchain, ['arm64', 'x86_64'], '15.4', self.files(False), tree,
                                             b'/* supplement */\n', runner)
            self.assertTrue((tree / 'include/stxmac/supplement.h').is_file())
            self.assertTrue((tree / 'include/stxmac/test.h').is_file())
            settings = json.loads((pathlib.Path(folder) / 'tree-sysroot/SDKSettings.json').read_text(encoding='utf-8'))
            self.assertEqual(settings['Version'], '15.4')
        self.assertEqual(failures, ["x86_64 check/layout_check.c: check/layout_check.c:1:8: error: unknown type name 'stxmac_test_t'"])
        self.assertEqual(len(commands), 2 * len(generate.COMPILE_UNITS))
        languages = {(command[command.index('-target') + 1].split('-')[0], command[command.index('-x') + 1]) for command in commands}
        self.assertEqual(languages, {(arch, language) for arch in ('arm64', 'x86_64')
                                     for language in ('c', 'objective-c', 'c++', 'objective-c++')})
        for command in commands:
            self.assertIn('-fsyntax-only', command)
            self.assertIn('-nostdinc', command)
            self.assertIn(str(tree / 'include'), command)
        # A unit that exits nonzero with no error line still fails.
        with tempfile.TemporaryDirectory() as folder:
            failures = generate.compile_tree(toolchain, ['arm64'], '15.4', {'check/layout_check.c': ''},
                                             pathlib.Path(folder) / 'tree', None, lambda command: (134, 'crashed\n'))
        self.assertEqual(failures, ['arm64 check/layout_check.c: exit 134: crashed'])

    def test_every_public_header_is_compiled_by_itself_in_each_of_its_languages(self):
        toolchain = probes.Toolchain('/llvm/bin/clang', '/sdk', '14.0', '/llvm/bin')
        commands = []

        def runner(command):
            commands.append(command)
            unit = pathlib.Path(command[-1])
            if '<a.h>' in unit.read_text(encoding='utf-8') and command[command.index('-x') + 1] == 'c':
                return 1, '%s:2:10: error: unknown type name \'UInt32\'\n' % command[-1]
            return 0, ''
        with tempfile.TemporaryDirectory() as folder:
            tree = pathlib.Path(folder) / 'tree'
            failures = generate.compile_tree(toolchain, ['arm64'], '15.4', {'include/a.h': '', 'include/b.h': ''},
                                             tree, None, runner, wrappers={'a.h': {'c', 'objc'}, 'b.h': {'plain'}})
        self.assertEqual(failures, ["arm64 <a.h> alone (c): alone/c/00000.c:2:10: error: unknown type name 'UInt32'"])
        languages = sorted(command[command.index('-x') + 1] for command in commands)
        self.assertEqual(languages, ['c', 'c++', 'objective-c++'])
        # The control: without wrappers only the check units compile (here none).
        commands.clear()
        with tempfile.TemporaryDirectory() as folder:
            self.assertEqual(generate.compile_tree(toolchain, ['arm64'], '15.4', {'include/a.h': ''},
                                                   pathlib.Path(folder) / 'tree', None, runner), [])
        self.assertEqual(commands, [])

    def test_a_fragment_that_does_not_stand_alone_is_compiled_through_its_includer(self):
        # The class: a fragment that does not stand alone as its SDK header does not (IOHIDBase.h
        # uses CFIndex and leaves CoreFoundation to its includer). The generator marks it, and
        # compiles it through an includer as the tree census does (marker.unit_text), so a
        # fragment the generator passes the census passes too.
        import types
        graph = fragments_module().Graph()
        graph.indirect = {SDK + 'Inner.h': '__OUTER_INCLUDED__'}
        run = types.SimpleNamespace(placed={('arm64', 'c'): {SDK + 'X.h': [], SDK + 'Inner.h': [], SDK + 'Y.h': []},
                                            ('arm64', 'plain'): {SDK + 'X.h': []}},
                                    keep={SDK + 'X.h', SDK + 'Inner.h'}, graphs={('arm64', 'c'): graph,
                                                                               ('arm64', 'plain'): graph})
        found = generate.Run.fragment_languages(run)
        # Y.h is not written; Inner.h is, and is compiled (alone where it has no marker).
        self.assertEqual(found, {'stxmac/sdk/include/X.h': (SDK + 'X.h', {'c', 'plain'}),
                                 'stxmac/sdk/include/Inner.h': (SDK + 'Inner.h', {'c'})})
        fragment = ('#ifndef X_H\n#define X_H\n\n#include <stxmac/supplement.h>\n\n'
                    'typedef void (*callback)(CFIndex);\n\n#endif\n')
        includer = '#ifndef U_H\n#define U_H\ntypedef long CFIndex;\n#include <stxmac/sdk/include/X.h>\n#endif\n'
        toolchain = probes.Toolchain('/llvm/bin/clang', '/sdk', '14.0', '/llvm/bin')
        # (the SDK's header stands alone, an includer is written, failures)
        for sdk_alone, with_includer, expected in ((0, True, 1), (1, True, 0), (1, False, 1)):
            files = {'include/stxmac/sdk/include/X.h': fragment, 'include/stxmac/sdk/include/Inner.h': ''}
            if with_includer:
                files['include/stxmac/sdk/include/U.h'] = includer

            def runner(command):
                unit = pathlib.Path(command[-1]).read_text(encoding='utf-8')
                if '-isysroot' in command and command[command.index('-isysroot') + 1] == '/the-sdk':
                    return sdk_alone, ''  # the SDK's own header by itself
                if ('X.h' in unit and 'typedef long CFIndex' not in unit and
                        command[command.index('-x') + 1] == 'c'):
                    return 1, "%s:2:10: error: unknown type name 'CFIndex'\n" % command[-1]
                return 0, ''
            with tempfile.TemporaryDirectory() as folder:
                failures = generate.compile_tree(toolchain, ['arm64'], '15.4', files, pathlib.Path(folder) / 'tree',
                                                 None, runner, fragments_alone=found, sdk='/the-sdk')
            self.assertEqual(len(failures), expected, failures)
            marked = marker.MARKER.search(files['include/stxmac/sdk/include/X.h'])
            if sdk_alone == 0:
                # Held to standing alone, as its SDK header does: reported, never marked.
                self.assertTrue(failures[0].startswith('arm64 <stxmac/sdk/include/X.h> alone (c): '), failures)
                self.assertIsNone(marked)
            elif with_includer:
                self.assertEqual(marked.groups(), ('not alone', 'stxmac/sdk/include/U.h', 'stxmac/sdk/include/X.h'))
                # The census reads the same unit: the includer with the fragment in place of its include.
                text, fault = marker.unit_text(files.get, 'include/stxmac/sdk/include/X.h',
                                               files['include/stxmac/sdk/include/X.h'])
                self.assertIsNone(fault)
                self.assertLess(text.index('typedef long CFIndex'), text.index('typedef void (*callback)'))
            else:
                # The control: no fragment includes it, so nothing it can be read through.
                self.assertIn('no fragment includes it', failures[0])

    def test_a_read_through_chain_ends_at_a_fragment_with_no_marker(self):
        # The class: a marker naming an includer that is itself marked (dispatch/base.h named
        # dispatch/block.h, read only through dispatch/dispatch.h). The unit follows each marker
        # to the first fragment with none; the includers with no marker are offered first.
        base = 'B\n' + marker.marker_line('indirect-only', 'd/block.h', 'd/base.h') + '\nint base;\n'
        block = ('K\n' + marker.marker_line('indirect-only', 'd/dispatch.h', 'd/block.h') +
                 '\n#include <d/base.h>\nint block;\n')
        dispatch = '#define INDIRECT\n#include <d/block.h>\nint dispatch;\n'
        files = {'include/d/base.h': base, 'include/d/block.h': block, 'include/d/dispatch.h': dispatch}
        text, fault = marker.unit_text(files.get, 'include/d/base.h', base)
        self.assertIsNone(fault)
        self.assertTrue(text.startswith('#line 1 "include/d/dispatch.h"\n#define INDIRECT'), text)
        self.assertLess(text.index('int base;'), text.index('int block;'))
        self.assertLess(text.index('int block;'), text.index('int dispatch;'))
        self.assertNotIn('#include <d/block.h>', text)
        # The control: a cycle of markers is a fault, with the file read alone.
        files['include/d/dispatch.h'] = marker.marker_line('indirect-only', 'd/base.h', 'd/dispatch.h') + '\n' + \
            '#include <d/block.h>\n'
        files['include/d/base.h'] = base + '#include <d/dispatch.h>\n'
        text, fault = marker.unit_text(files.get, 'include/d/base.h', files['include/d/base.h'])
        self.assertIn('is read through itself', fault)
        self.assertTrue(text.startswith('#line 1 "include/d/base.h"\n'))
        # Offered first: the includer with no marker.
        files = {'include/d/base.h': base, 'include/d/block.h': block,
                 'include/d/dispatch.h': '#include <d/base.h>\n#include <d/block.h>\n'}
        self.assertEqual(marker.includers(files, 'd/base.h'), ['d/dispatch.h', 'd/block.h'])

    @unittest.skipUnless(os.environ.get('STXMAC_LLVM_BIN'), 'set STXMAC_LLVM_BIN to LLVM 23.1.7 bin (the M4)')
    def test_a_fragment_that_leaves_out_its_include_fails_compiled_alone(self):
        # Real clang (the M4): AIFF.h's fragment through its wrapper, by itself, in C. The control
        # is the same fragment without the include: the umbrella unit compiles, the wrapper alone not.
        llvm = os.environ['STXMAC_LLVM_BIN']
        toolchain = probes.Toolchain(llvm + '/clang', '', '14.0', llvm)
        _, files, _ = FragmentTests().guarded_include_case()
        files['include/AIFF.h'] = '#pragma once\n#include <stxmac/sdk/include/AIFF.h>\n'
        broken = dict(files)
        broken['include/stxmac/sdk/include/AIFF.h'] = re.sub(
            r'#ifndef __MACTYPES__\n#include <MacTypes.h>\n#endif\n', '',
            files['include/stxmac/sdk/include/AIFF.h'])
        for tree_files, expected in ((files, 0), (broken, 1)):
            with tempfile.TemporaryDirectory() as folder:
                failures = generate.compile_tree(toolchain, ['arm64'], '15.4', tree_files, pathlib.Path(folder) / 'tree',
                                                 b'/* supplement */\n', wrappers={'AIFF.h': {'c'}, 'Umb.h': {'c'}})
            self.assertEqual(len(failures), expected, failures)
            self.assertTrue(all(failure.startswith('arm64 <AIFF.h> alone (c)') for failure in failures), failures)

    @unittest.skipUnless(os.environ.get('STXMAC_LLVM_BIN'), 'set STXMAC_LLVM_BIN to LLVM 23.1.7 bin (the M4)')
    def test_a_fragment_with_an_undeclared_type_fails_the_compile(self):
        # Real clang: on the M4 only (never on the laptop). The negative control declares the type.
        llvm = os.environ['STXMAC_LLVM_BIN']
        toolchain = probes.Toolchain(llvm + '/clang', '', '14.0', llvm)
        for declared in (False, True):
            with tempfile.TemporaryDirectory() as folder:
                failures = generate.compile_tree(toolchain, ['arm64', 'x86_64'], '15.4', self.files(declared),
                                                 pathlib.Path(folder) / 'tree', None)
            if declared:
                self.assertEqual(failures, [])
            else:
                self.assertEqual(len(failures), 2 * len(generate.COMPILE_UNITS), failures)
                self.assertTrue(all("unknown type name 'stxmac_test_t'" in failure for failure in failures), failures)


class TreeAgreementTests(unittest.TestCase):
    """gen30: the checks and the facts program compiled against the tree name only what it writes."""

    def models(self):
        built = model.Model()
        built.add(record('user', []), SDK + 'sys/user.h', 1)
        built.add(record('holder', [('u', 'struct user'), ('n', 'int')], record_id='0x11'), SDK + 'h.h', 1)
        built.add(record('plain', [('n', 'int'), ('p', 'struct user *')], record_id='0x12'), SDK + 'h.h', 5)
        built.add({'kind': 'TypedefDecl', 'name': 'user_t', 'type': {'qualType': 'struct user'}}, SDK + 'h.h', 9)
        built.add({'kind': 'TypedefDecl', 'name': 'CGColorRef', 'type': {'qualType': 'struct CGColor *'}}, SDK + 'c.h', 1)
        built.add(record('xucred', [('cr_version', 'u_int'), ('cr_groups', 'gid_t[16]')], record_id='0x13'), SDK + 'u.h', 1)
        return built

    def test_an_empty_record_is_not_asserted_in_c(self):
        built = self.models()
        for spelled in ('struct user', 'struct holder', 'user_t', 'struct user [4]', 'const struct user'):
            self.assertTrue(generate.c_layout_differs(spelled, built), spelled)
        # Negative controls: records with members, and pointers to the empty one.
        for spelled in ('struct plain', 'struct user *', 'CGColorRef', 'int', 'struct xucred'):
            self.assertFalse(generate.c_layout_differs(spelled, built), spelled)

    def run_with_blocks(self, built, blocks):
        run = generate.Run.__new__(generate.Run)
        run.pin = {'architectures': ['arm64']}
        run.models = {('arm64', 'objc'): built, ('arm64', 'c'): built}
        run.facts = {'arm64': {'values': {'size:CGColorRef': ('int', 8), 'size:struct plain': ('int', 16),
                                          'size:struct user': ('int', 1), 'align:user_t': ('int', 1),
                                          'offset:struct holder:n': ('int', 4)}}}
        run.variant_blocks = {('arm64', 'c'): blocks}
        return run

    def test_each_layout_check_asserts_only_what_its_tree_declares(self):
        # CGColorRef is in C's model and in no C fragment; struct user's 1 byte is C++'s.
        built = self.models()
        blocks = {('record', 'struct plain'): None, ('record', 'struct user'): None, ('record', 'struct holder'): None,
                  ('typedef', 'user_t'): None}
        text = self.run_with_blocks(built, blocks).layout_check('c')
        self.assertIn('_Static_assert(sizeof(struct plain) == 16, "size");', text)
        for absent in ('CGColorRef', 'struct user', 'user_t', 'struct holder'):
            self.assertNotIn(absent, text, absent)
        # The negative control: declared by the C tree, CGColorRef is asserted.
        blocks[('typedef', 'CGColorRef')] = None
        self.assertIn('sizeof(CGColorRef) == 8', self.run_with_blocks(built, blocks).layout_check('c'))

    def test_each_layout_check_uses_the_written_value_macros_in_expressions(self):
        # The class: a value macro written with its body dropped (`#define NULL`) compiles until an
        # expression uses it. Each integer macro the facts observed is asserted at its value, and
        # NULL and the null forms are compared with a pointer, in every language. The negative
        # control: a macro observed as no integer (a string) and a FORMS one are not asserted.
        built = self.models()
        run = self.run_with_blocks(built, {})
        run.variant_blocks[('arm64', 'plain')] = {}
        run.facts['arm64']['values'].update({'macro:EDOM': ('int', 33), 'macro:WIDE': ('int', 1 << 63),
                                             'macro:SOME_NAME': ('string', 'x'), 'macro:__DARWIN_NULL': ('int', 0)})
        for language in ('c', 'plain'):
            text = run.layout_check(language)
            assertion = 'static_assert' if language == 'plain' else '_Static_assert'
            self.assertIn('#ifdef EDOM\n%s((EDOM) == 33, "macro value");\n#endif' % assertion, text)
            self.assertIn('%s((WIDE) == 9223372036854775808ull, "macro value");' % assertion, text)
            self.assertIn('#ifdef NULL\n    found += pointer == (NULL);\n#endif', text)
            self.assertIn('    found += pointer == (__DARWIN_NULL);', text)
            self.assertNotIn('SOME_NAME', text)
            self.assertNotIn('(__DARWIN_NULL) ==', text)

    def test_a_field_alias_is_the_sdks_designator(self):
        built = self.models()
        xucred = built.records['struct xucred']
        self.assertEqual(generate.field_alias(('', 'cr_groups[0]'), xucred, built), 'cr_groups[0]')
        self.assertEqual(generate.field_alias(('', ' cr_version '), xucred, built), 'cr_version')
        holder = built.records['struct holder']
        self.assertEqual(generate.field_alias(('', 'u . x'), holder, built), 'u.x')
        # Negative controls: a function-like macro, an expression, a member of another record.
        self.assertEqual(generate.field_alias(('(x)', 'cr_groups[x]'), xucred, built), '')
        self.assertEqual(generate.field_alias(('', '(cr_groups[0] + 1)'), xucred, built), '')
        self.assertEqual(generate.field_alias(('', 'ifr_ifru.ifru_addr'), xucred, built), '')
        self.assertEqual(generate.field_alias(None, xucred, built), '')

    def test_the_facts_program_names_only_written_macros(self):
        statements = ['stxmac_u("macro:FILESEC_GUID", (__UINT64_TYPE__)(FILESEC_GUID), (FILESEC_GUID) < 0);',
                      'stxmac_u("member:cr_gid", __builtin_offsetof(struct xucred, cr_gid), 0);',
                      'stxmac_u("membersize:cr_gid", sizeof(((struct xucred *)0)->cr_gid), 0);',
                      'stxmac_p("macro:XPC_BOOL_TRUE", (__bridge const void *)(XPC_BOOL_TRUE));',
                      '{ %s k; stxmac_b("form:EV_SET:0", &k, sizeof k); }',
                      'stxmac_u("size:struct xucred", sizeof(struct xucred), 0);',
                      'stxmac_u("enum:NSCaseInsensitiveSearch", (__UINT64_TYPE__)(NSCaseInsensitiveSearch), 0);']
        kept = generate.written_statements(statements, {'cr_gid'})
        self.assertEqual(kept, statements[1:3] + statements[5:])
        self.assertEqual(generate.written_statements(statements, {'cr_gid', 'FILESEC_GUID', 'XPC_BOOL_TRUE', 'EV_SET'}),
                         statements)
        self.assertEqual(generate.written_statements(statements, None), statements)

    def test_ns_options_in_objcxx_selects_its_enumerators(self):
        # gen31: in Objective-C++ NS_OPTIONS is `typedef NSUInteger X; enum : X { ... };`, one
        # expansion at the macro's line. Naming X selected the typedef and not the enum, so the tree
        # wrote no NSKeyValueObservingOptionNew in a .mm. Negative control: an anonymous enum of the
        # type from another line (NSStringEncoding's `enum : NSStringEncoding` after its typedef) is
        # no companion.
        built = model.Model()
        built.add({'kind': 'TypedefDecl', 'name': 'NSUInteger', 'type': {'qualType': 'unsigned long'}}, SDK + 'o.h', 1)
        built.add({'kind': 'TypedefDecl', 'name': 'NSStringCompareOptions', 'type': {'qualType': 'NSUInteger'}},
                  SDK + 'NSString.h', 49)
        built.add({'kind': 'EnumDecl', 'id': '0x1', 'fixedUnderlyingType': {'qualType': 'NSStringCompareOptions'},
                   'inner': [{'kind': 'EnumConstantDecl', 'name': 'NSCaseInsensitiveSearch'},
                             {'kind': 'EnumConstantDecl', 'name': 'NSLiteralSearch'}]}, SDK + 'NSString.h', 49)
        built.add({'kind': 'TypedefDecl', 'name': 'NSStringEncoding', 'type': {'qualType': 'NSUInteger'}},
                  SDK + 'NSString.h', 69)
        built.add({'kind': 'EnumDecl', 'id': '0x2', 'fixedUnderlyingType': {'qualType': 'NSStringEncoding'},
                   'inner': [{'kind': 'EnumConstantDecl', 'name': 'NSASCIIStringEncoding'}]}, SDK + 'NSString.h', 70)
        selection = model.select(built, {'NSStringCompareOptions', 'NSStringEncoding'})
        self.assertIn('enum@NSCaseInsensitiveSearch', selection.enums)
        self.assertNotIn('enum@NSASCIIStringEncoding', selection.enums)
        blocks = emitted(built, {'NSStringCompareOptions'})[('arm64', 'objc')]
        self.assertIn(('enum', 'enum@NSCaseInsensitiveSearch'), blocks)

    def test_enumerators_of_every_variants_enums_are_observed(self):
        # NS_OPTIONS: Objective-C names its enumerators in `enum NSStringCompareOptions : NSUInteger`,
        # Objective-C++ in an anonymous enum the selection may not hold; objc-c wrote `{ }`.
        objc, objc_c = model.Model(), model.Model()
        constants = [{'kind': 'EnumConstantDecl', 'name': name} for name in ('NSCaseInsensitiveSearch', 'NSLiteralSearch')]
        objc.add({'kind': 'EnumDecl', 'id': '0x1', 'fixedUnderlyingType': {'qualType': 'NSUInteger'}, 'inner': constants},
                 SDK + 'NSString.h', 2)
        objc_c.add({'kind': 'EnumDecl', 'id': '0x2', 'name': 'NSStringCompareOptions',
                    'fixedUnderlyingType': {'qualType': 'NSUInteger'},
                    'inner': constants + [{'kind': 'EnumConstantDecl', 'name': 'COnly'}]}, SDK + 'NSString.h', 2)
        run = generate.Run.__new__(generate.Run)
        run.models = {('arm64', 'objc'): objc, ('arm64', 'objc-c'): objc_c}
        run.selections = {('arm64', 'objc'): model.select(objc, set()),
                          ('arm64', 'objc-c'): model.select(objc_c, {'NSStringCompareOptions'})}
        # COnly is declared in no Objective-C++ reading: the facts program cannot read it.
        self.assertEqual(run.fact_enumerators('arm64'), ['NSCaseInsensitiveSearch', 'NSLiteralSearch'])
        run.selections[('arm64', 'objc-c')] = model.select(objc_c, set())
        self.assertEqual(run.fact_enumerators('arm64'), [])

    def test_cxx_units_read_the_c_library_through_libcxx(self):
        toolchain = probes.Toolchain('/llvm/bin/clang', '/sdk', '14.0', '/llvm/bin')
        for unit in generate.COMPILE_UNITS:
            command = generate.compile_command(toolchain, 'arm64', unit, pathlib.Path('/w/tree'), pathlib.Path('/w/s'), '/r')
            libcxx = '/llvm/include/c++/v1' in command
            self.assertEqual(libcxx, unit[1].endswith('++'), unit[0])
            if libcxx:
                self.assertLess(command.index('/llvm/include/c++/v1'), command.index('/w/tree/include'))


class PublicIncludeTests(unittest.TestCase):
    """An SDK include of a header we write a wrapper of is written as the SDK writes it (<math.h>),
    so the include path resolves it as it resolves the SDK's: libc++'s math.h first in C++."""

    def tree(self, extra_math: str = '') -> dict:
        import fragments
        math = (SDK + 'math.h', [('code',)])
        size_t = (SDK + 'sys/_types/_size_t.h', [('code',)])
        cf = (SDK + 'cf.h', [('include', 'math.h', math), ('include', 'sys/_types/_size_t.h', size_t), ('code',)])
        listings = {header: fragments.parse_listing(listing_text(tree))
                    for header, tree in (('cf.h', cf), ('math.h', math))}
        graph = fragments.build_graph(listings)
        graphs = {variant: graph for variant in emit.VARIANTS}
        built = model.Model()
        for name, file in (('stxmac_math_t', 'math.h'), ('stxmac_size_t', 'sys/_types/_size_t.h'), ('stxmac_cf_t', 'cf.h')):
            built.add({'kind': 'TypedefDecl', 'name': name, 'type': {'qualType': 'double'}}, SDK + file, 1)
        blocks = emitted(built, {'stxmac_math_t', 'stxmac_size_t', 'stxmac_cf_t'})
        files, placed, keep = fragments.render(graphs, blocks)
        for header in ('cf.h', 'math.h'):
            files['include/' + header] = fragments.wrapper_text(header, graphs, keep)
        if extra_math:
            path = 'include/stxmac/sdk/include/math.h'
            files[path] = files[path].replace('\n#endif\n', '\n%s\n#endif\n' % extra_math)
        return files

    def test_a_public_target_is_included_by_its_public_name(self):
        files = self.tree()
        cf = files['include/stxmac/sdk/include/cf.h']
        self.assertIn('#include <math.h>', cf)
        # The negative control: an internal header has no wrapper; its fragment is included.
        self.assertIn('#include <stxmac/sdk/include/sys/_types/_size_t.h>', cf)
        self.assertNotIn('#include <stxmac/sdk/include/math.h>', cf)
        self.assertIn('#include <stxmac/sdk/include/math.h>', files['include/math.h'])

    @unittest.skipUnless(os.environ.get('STXMAC_LLVM_BIN'), 'set STXMAC_LLVM_BIN to LLVM 23.1.7 bin (the M4)')
    def test_libcxx_math_after_a_fragment_that_includes_math(self):
        # gen30's facts_check.mm: CoreFoundation's fragment included the math.h fragment directly,
        # so libc++'s math.h never undefined isgreater; <complex.h> -> <cmath> then failed in
        # __math/traits.h. Through <math.h> it compiles; a C unit reads the same headers alike.
        llvm = os.environ['STXMAC_LLVM_BIN']
        toolchain = probes.Toolchain(llvm + '/clang', '', '14.0', llvm)
        # The SDK math.h's names libc++'s math.h reads (FP_NAN ...), and the macro it must undefine.
        files = self.tree('#define FP_NAN 1\n#define FP_INFINITE 2\n#define FP_ZERO 3\n#define FP_NORMAL 4\n'
                          '#define FP_SUBNORMAL 5\n#define isgreater(x, y) __builtin_isgreater((x), (y))')
        # <cmath>, the part of complex.h's chain that failed (<complex> itself reads the whole C
        # library, wide characters included, which this tree does not hold).
        files['check/layout_check.cpp'] = '#include <cf.h>\n#include <cmath>\nstxmac_cf_t stxmac_v;\n'
        files['check/layout_check.c'] = ('#include <cf.h>\n#include <math.h>\n'
                                         'int stxmac_g(void) { return isgreater(1.0, 2.0); }\nstxmac_cf_t stxmac_v;\n')
        with tempfile.TemporaryDirectory() as folder:
            failures = generate.compile_tree(toolchain, ['arm64'], '15.4', files, pathlib.Path(folder) / 'tree',
                                             b'#pragma once\n')
        self.assertEqual(failures, [])


class CheckOutputTests(unittest.TestCase):
    def test_a_failed_check_prints_the_first_differences(self):
        with tempfile.TemporaryDirectory() as folder:
            out = pathlib.Path(folder)
            (out / 'a.h').write_text('#define X ((CFUUIDRef)0x10331b4d0l)\n', encoding='utf-8')
            text = generate.check_diffs(out, {'a.h': '#define X ((CFUUIDRef)0x1051aa490l)\n', 'b.h': ''}, ['a.h', 'b.h'])
            self.assertIn('-#define X ((CFUUIDRef)0x10331b4d0l)', text)
            self.assertIn('+#define X ((CFUUIDRef)0x1051aa490l)', text)
            self.assertIn('--- committed/a.h', text)


class LayoutPragmaTests(unittest.TestCase):
    def test_a_mac68k_record_is_written_under_the_pragma(self):
        # F12: `#pragma options align=mac68k` reaches us as AlignMac68kAttr; the negative control: a
        # record without it is written bare.
        built = model.Model()
        for name, attributes in (('Mac68k', [{'kind': 'AlignMac68kAttr', 'implicit': True}]), ('Plain', [])):
            built.add({'kind': 'RecordDecl', 'name': name, 'tagUsed': 'struct', 'completeDefinition': True,
                       'inner': attributes + [{'kind': 'FieldDecl', 'name': 'a', 'type': {'qualType': 'short'}},
                                              {'kind': 'FieldDecl', 'name': 'b', 'type': {'qualType': 'long'}}]},
                      SDK + 'm.h', 1 if name == 'Mac68k' else 5)
            built.add({'kind': 'FunctionDecl', 'name': 'use_' + name, 'type': {'qualType': 'void (struct %s *)' % name}},
                      SDK + 'm.h', 9)
        blocks = emitted(built, {'use_Mac68k', 'use_Plain'})[emit.VARIANTS[0]]
        text = blocks[('record', 'struct Mac68k')].text
        self.assertTrue(text.startswith('#pragma options align=mac68k\n') and text.endswith('\n#pragma options align=reset'))
        self.assertNotIn('#pragma', blocks[('record', 'struct Plain')].text)


class FragmentTests(unittest.TestCase):
    def graphs(self, trees: dict) -> dict:
        import fragments
        listings = {header: fragments.parse_listing(listing_text(tree)) for header, tree in trees.items()}
        graph = fragments.build_graph(listings)
        return {variant: graph for variant in emit.VARIANTS}

    def test_a_file_is_supplied_by_the_reading_that_reads_most_of_it(self):
        # sys/_types/_size_t.h: `#ifndef _SIZE_T` skips its body after clang's stddef.h, so the
        # first header in order (a.h) reads none of it; b.h reads it whole, and the graph holds
        # the whole (its define, its include, its typedef's line). Negative control: readings of
        # equal reach keep the first header.
        import fragments
        size_t = SDK + 'sys/_types/_size_t.h'
        types = (SDK + 'machine/_types.h', [('code',)])
        skipped = (SDK + 'a.h', [('include', 'sys/_types/_size_t.h', (size_t, [('blank',)]))])
        whole = (SDK + 'b.h', [('include', 'sys/_types/_size_t.h',
                                (size_t, [('define', '_SIZE_T', ''), ('include', 'machine/_types.h', types), ('code',)]))])
        listings = {'a.h': fragments.parse_listing(listing_text(skipped)),
                    'b.h': fragments.parse_listing(listing_text(whole))}
        graph = fragments.build_graph(listings)
        self.assertEqual(graph.supplier[size_t], 'b.h')
        self.assertEqual([name for _, name, _ in graph.defines[size_t]], ['_SIZE_T'])
        self.assertEqual([target for _, target in graph.includes[size_t]], [types[0]])
        equal = {'a.h': fragments.parse_listing(listing_text(whole)),
                 'b.h': fragments.parse_listing(listing_text((SDK + 'b.h', whole[1])))}
        self.assertEqual(fragments.build_graph(equal).supplier[size_t], 'a.h')

    def test_a_wrapper_exposes_a_name_only_when_its_sdk_header_reaches_it(self):
        # Headers h0..h7: h<i> declares t<i> at line 2 and includes h<i+1> at line 1 when i is even, so
        # each even header reaches the next one and nothing else. Every name and header is in one
        # family: a wrapper that declares the family (system.h) exposes them all.
        import fragments
        count = 8

        def tree(index: int, expanded: set) -> tuple:
            path = SDK + 'h%d.h' % index
            items = []
            if index % 2 == 0 and index + 1 < count:
                child = index + 1
                items.append(('include', 'h%d.h' % child, None if child in expanded else tree(child, expanded | {child})))
            else:
                items.append(('code',))
            items.append(('code',))
            return path, items

        built = model.Model()
        for index in range(count):
            built.add({'kind': 'TypedefDecl', 'name': 't%d' % index, 'type': {'qualType': 'int'}},
                      SDK + 'h%d.h' % index, 2)
            built.add({'kind': 'FunctionDecl', 'name': 'f%d' % index, 'type': {'qualType': 't%d (void)' % index}},
                      SDK + 'h%d.h' % index, 2)
        graphs = self.graphs({'h%d.h' % index: tree(index, {index}) for index in range(count)})
        blocks = emitted(built, {'f%d' % index for index in range(count)})
        files, placed, keep = fragments.render(graphs, blocks)
        for index in range(count):
            files['include/h%d.h' % index] = fragments.wrapper_text('h%d.h' % index, graphs, keep)
        for index in range(count):
            reach = {index, index + 1} if index % 2 == 0 and index + 1 < count else {index}
            self.assertEqual(visible(files, 'include/h%d.h' % index),
                             {'%s%d' % (kind, item) for item in reach for kind in ('t', 'f')}, index)
        self.assertEqual(fragments.reach_failures(graphs[emit.VARIANTS[0]], placed[emit.VARIANTS[0]],
                                                  blocks[emit.VARIANTS[0]], ['h%d.h' % index for index in range(count)]), [])
        # The negative control: the shape before fragments, every wrapper including the one header that
        # declares the whole family, exposes every name through every wrapper.
        family = {'include/stxmac/system.h': '\n'.join(fragments.flatten(files, path) for path in sorted(files)
                                                       if path.startswith('include/stxmac/sdk/'))}
        family.update({'include/h%d.h' % index: '#pragma once\n#include <stxmac/system.h>\n' for index in range(count)})
        self.assertNotEqual(visible(family, 'include/h0.h'), {'t0', 'f0', 't1', 'f1'})
        self.assertEqual(len(visible(family, 'include/h7.h')), 2 * count)

    def test_a_skipped_include_resolves_to_the_file_its_spelling_entered(self):
        import fragments
        common = (SDK + 'common.h', [('code',)])
        second = (SDK + 'second.h', [('include', 'common.h', None), ('code',)])
        graphs = self.graphs({'first.h': (SDK + 'first.h', [('include', 'common.h', common),
                                                             ('include', 'second.h', second)])})
        graph = graphs[emit.VARIANTS[0]]
        self.assertEqual(graph.includes[SDK + 'second.h'], [(1, SDK + 'common.h')])
        self.assertEqual(graph.includes[SDK + 'first.h'], [(1, SDK + 'common.h'), (2, SDK + 'second.h')])
        self.assertEqual(graph.roots, {'first.h': SDK + 'first.h'})

    def test_an_include_in_the_middle_of_a_header_keeps_the_header_order(self):
        # a.h: before_t at line 1, #include <b.h> at line 2, after_t (an alias of b_t) at line 3; b.h
        # includes a.h back (skipped: the cycle the guard breaks).
        import fragments
        b = (SDK + 'b.h', [('include', 'a.h', None), ('code',)])
        graphs = self.graphs({'a.h': (SDK + 'a.h', [('code',), ('include', 'b.h', b), ('code',)])})
        built = model.Model()
        for name, spelling, file, line in (('before_t', 'int', 'a.h', 1), ('b_t', 'before_t', 'b.h', 2),
                                           ('after_t', 'b_t', 'a.h', 3)):
            built.add({'kind': 'TypedefDecl', 'name': name, 'type': {'qualType': spelling}}, SDK + file, line)
        blocks = emitted(built, {'after_t'})
        files, placed, keep = fragments.render(graphs, blocks)
        text = files['include/stxmac/sdk/include/a.h']
        positions = [text.index(item) for item in ('typedef int before_t;', '#include <stxmac/sdk/include/b.h>',
                                                   'typedef b_t after_t;')]
        self.assertEqual(positions, sorted(positions))
        # b.h's `#include <a.h>` names a public header of ours: written as the SDK writes it.
        self.assertIn('#include <a.h>', files['include/stxmac/sdk/include/b.h'])
        variant = emit.VARIANTS[0]
        self.assertEqual(fragments.reach_failures(graphs[variant], placed[variant], blocks[variant], ['a.h']), [])
        # The negative control: b_t's header placed before a.h's include of it (at the top) leaves
        # before_t undeclared when b.h's b_t is read.
        moved = {key: [(0, 'include', SDK + 'b.h', None)] + [item for item in items if item[1] != 'include']
                 for key, items in placed[variant].items() if key == SDK + 'a.h'}
        moved[SDK + 'b.h'] = placed[variant][SDK + 'b.h']
        self.assertEqual(fragments.reach_failures(graphs[variant], moved, blocks[variant], ['a.h']),
                         ['typedef b_t in include/b.h needs typedef before_t, which <a.h> does not declare before it'])

    def test_a_forward_declaration_stands_in_every_header_that_makes_it(self):
        import fragments
        built = model.Model()
        users = ['glob.h', 'fts.h', 'ftw.h']
        for index, header in enumerate(users):
            built.add({'kind': 'RecordDecl', 'name': 'stat', 'tagUsed': 'struct', 'id': '0x%x' % (index + 1)},
                      SDK + header, 1)
            built.add({'kind': 'FunctionDecl', 'name': 'use_%d' % index,
                       'type': {'qualType': 'int (struct stat *)'}}, SDK + header, 2)
        built.add(record('stat', [('st_mode', 'int')], record_id='0x10'), SDK + 'sys/stat.h', 1)
        graphs = self.graphs({header: (SDK + header, [('code',), ('code',)]) for header in users} |
                             {'sys/stat.h': (SDK + 'sys/stat.h', [('code',)])})
        blocks = emitted(built, {'use_0', 'use_1', 'use_2'})
        files, placed, keep = fragments.render(graphs, blocks)
        for header in users:
            self.assertIn('struct stat;', files['include/stxmac/sdk/include/' + header], header)
        self.assertIn('struct stat {', files['include/stxmac/sdk/include/sys/stat.h'])
        self.assertEqual(fragments.repeat_failures(blocks[emit.VARIANTS[0]], {}), [])

    def test_repeats_hold_only_where_the_sdk_may_repeat_and_agree(self):
        import fragments
        one, two = SDK + 'one.h', SDK + 'two.h'

        def block(kind, name, signatures, definition=False):
            return emit.Block(kind, name, 'x', sites=[(one, 3, signatures[0]), (two, 5, signatures[1])],
                              definition=definition)
        # gen22: NSEC_PER_SEC in mach/clock_types.h and dispatch/time.h, one body, one site without
        # an #ifndef. F7 by the census's rule (census.f7_verdicts): the same body holds; so does a
        # different body under the macro's own #ifndef at every site. The negative control: two
        # unprotected different bodies (OPEN).
        allowed = [block('macro-value', 'MAXPATHLEN', ('h1', 'h1')), block('fwd-class', 'NSString', ('', '')),
                   block('macro-value', 'UNGUARDED', ('h1', 'h1')), block('macro-value', 'DIFFERS', ('h1', 'h2')),
                   block('function', 'getopt', ('int (int)', 'int (int)')),
                   block('typedef', 'size_t', ('__darwin_size_t', '__darwin_size_t'))]
        guarded = {('MAXPATHLEN', one): True, ('MAXPATHLEN', two): True, ('DIFFERS', one): True, ('DIFFERS', two): True,
                   ('UNGUARDED', one): True}
        self.assertEqual(fragments.repeat_failures({item.key: item for item in allowed}, guarded), [])
        refused = {
            'macro-value OPEN': block('macro-value', 'OPEN', ('h1', 'h2')),
            'record struct stat': block('record', 'struct stat', ('', '')),
            'typedef point_t': block('typedef', 'point_t', ('struct point_t', 'struct point_t'), True),
            'function f': block('function', 'f', ('int (int)', 'long (int)')),
            'helper g': block('helper', 'g', ('int (int) {}', 'int (int) {}'), True),
            'enum color': block('enum', 'color', ('', '')),
        }
        for label, item in refused.items():
            failures = fragments.repeat_failures({item.key: item}, guarded)
            self.assertEqual(len(failures), 1, (label, failures))
            self.assertIn(item.name, failures[0])

    def test_a_container_is_defined_only_where_its_members_are(self):
        # clang writes the definition's superclass (a protocol's adopted protocols) on every forward
        # declaration, before the definition or after it.
        built = model.Model()
        appkit = '/sdk/System/Library/Frameworks/AppKit.framework/Headers/'
        quartz = '/sdk/System/Library/Frameworks/QuartzCore.framework/Headers/'
        method = {'kind': 'ObjCMethodDecl', 'name': 'invalidate', 'returnType': {'qualType': 'void'}}
        for file, line, inner in ((appkit + 'NSView.h', 5, []), (quartz + 'CADisplayLink.h', 10, [method]),
                                  (appkit + 'NSWindow.h', 7, [])):
            built.add({'kind': 'ObjCInterfaceDecl', 'name': 'CADisplayLink', 'super': {'name': 'NSObject'},
                       'inner': inner}, file, line)
        for file, line, inner in ((appkit + 'NSApplication.h', 20, []), (appkit + 'NSApplication.h', 90, [method]),
                                  (appkit + 'NSAlert.h', 3, [])):
            built.add({'kind': 'ObjCProtocolDecl', 'name': 'NSApplicationDelegate', 'protocols': [{'name': 'NSObject'}],
                       'inner': inner}, file, line)
        self.assertEqual([site[:2] for site in built.sites_of('class', 'CADisplayLink')], [(quartz + 'CADisplayLink.h', 10)])
        self.assertEqual([site[:2] for site in built.sites_of('fwd-class', 'CADisplayLink')],
                         [(appkit + 'NSView.h', 5), (appkit + 'NSWindow.h', 7)])
        self.assertEqual([site[:2] for site in built.sites_of('protocol', 'NSApplicationDelegate')],
                         [(appkit + 'NSApplication.h', 90)])
        self.assertEqual([site[:2] for site in built.sites_of('fwd-protocol', 'NSApplicationDelegate')],
                         [(appkit + 'NSApplication.h', 20), (appkit + 'NSAlert.h', 3)])

    def test_a_tag_no_header_defines_is_declared_by_its_mentions(self):
        # `typedef struct os_log_s *os_log_t;` and `extern struct os_log_s _os_log_default;`: C and C++
        # declare the tag where a declaration names it; nothing defines it.
        import fragments
        log = SDK + 'os/log.h'
        built = model.Model()
        built.add({'kind': 'RecordDecl', 'name': 'os_log_s', 'tagUsed': 'struct', 'id': '0x20'}, log, 2)
        built.add({'kind': 'TypedefDecl', 'name': 'os_log_t', 'type': {'qualType': 'struct os_log_s *'}}, log, 2)
        built.add({'kind': 'VarDecl', 'name': '_os_log_default', 'type': {'qualType': 'struct os_log_s'},
                   'storageClass': 'extern'}, log, 3)
        built.add({'kind': 'FunctionDecl', 'name': 'os_log_create', 'type': {'qualType': 'os_log_t (const char *)'}},
                  log, 4)
        graphs = self.graphs({'os/log.h': (log, [('code',)] * 4)})
        blocks = emitted(built, {'os_log_create', '_os_log_default'})
        variant = emit.VARIANTS[0]
        self.assertNotIn(('record', 'struct os_log_s'), blocks[variant])
        files, placed, keep = fragments.render(graphs, blocks)
        text = files['include/stxmac/sdk/include/os/log.h']
        self.assertNotIn('struct os_log_s {', text)
        self.assertLess(text.index('struct os_log_s;'), text.index('typedef struct os_log_s *os_log_t;'))
        self.assertEqual(fragments.reach_failures(graphs[variant], placed[variant], blocks[variant], ['os/log.h']), [])
        self.assertEqual(fragments.unsited(graphs[variant], blocks[variant]), [])

    def test_one_lines_declarations_keep_the_expansions_order(self):
        # DISPATCH_DECL(dispatch_data) on one line: the protocol, then the typedef that names it.
        import fragments
        data = SDK + 'dispatch/data.h'
        built = model.Model()
        built.add({'kind': 'ObjCProtocolDecl', 'name': 'OS_dispatch_object'}, data, 3)
        built.add({'kind': 'ObjCProtocolDecl', 'name': 'OS_dispatch_data', 'protocols': [{'name': 'OS_dispatch_object'}]},
                  data, 4)
        built.add({'kind': 'TypedefDecl', 'name': 'dispatch_data_t', 'type': {'qualType': 'NSObject<OS_dispatch_data> *'}},
                  data, 4)
        graphs = self.graphs({'dispatch/data.h': (data, [('code',)] * 4)})
        blocks = emitted(built, {'dispatch_data_t'})
        files, placed, keep = fragments.render(graphs, blocks)
        variant = ('arm64', 'objc')
        text = files['include/stxmac/sdk/include/dispatch/data.h']
        self.assertLess(text.index('@protocol OS_dispatch_data\n'),
                        text.index('typedef NSObject<OS_dispatch_data> *dispatch_data_t;'))
        self.assertEqual(fragments.reach_failures(graphs[variant], placed[variant], blocks[variant],
                                                  ['dispatch/data.h']), [])

    def test_two_paths_of_one_file_are_one_fragment(self):
        # usr/include/pthread.h is a link to pthread/pthread.h: the preprocessor reads the file once,
        # under whichever name it meets first.
        import fragments
        real = SDK + 'pthread/pthread.h'
        link = SDK + 'pthread.h'
        canonical = lambda path: real if path == link else path  # noqa: E731
        inner = (link, [('define', 'PTHREAD_ONCE_INIT', '{0x30B1BCBA, {0}}'), ('code',)])
        listings = {'pthread.h': fragments.parse_listing(listing_text(inner)),
                    'pthread/introspection.h': fragments.parse_listing(listing_text(
                        (SDK + 'pthread/introspection.h', [('include', 'pthread/pthread.h', (real, inner[1]))])))}
        graph = fragments.build_graph(listings, canonical=canonical)
        self.assertEqual(graph.roots['pthread.h'], real)
        self.assertNotIn(link, graph.includes)
        self.assertEqual(fragments.macro_sites(graph)['PTHREAD_ONCE_INIT'], [(real, 1, mock_hash('{0x30B1BCBA, {0}}'))])

    def test_clangs_own_headers_are_no_macro_site(self):
        import fragments
        graph = fragments.Graph()
        graph.defines = {'/x/lib/clang/21/include/__float_infinity_nan.h': [(5, 'NAN', 'a')],
                         SDK + 'math.h': [(70, 'NAN', 'b')]}
        self.assertEqual(fragments.macro_sites(graph), {'NAN': [(SDK + 'math.h', 70, 'b')]})

    # --- the model's own faults on the first SDK runs ---------------------------------------------
    def objc_blocks(self, built: model.Model, tokens: set) -> dict:
        selection = model.select(built, tokens)
        emitter = emit.Emitter(built, selection, FACTS, 'arm64', 'objc', {}, {}, None)
        emitter.build()
        return emitter.blocks

    def test_an_enum_with_a_fixed_type_is_complete_at_its_opaque_declaration(self):
        # NS_ENUM: `typedef enum X : NSInteger X; enum X : NSInteger { ... };` on one line.
        import fragments
        header = SDK + 'NSObjCRuntime.h'
        built = model.Model()
        built.add({'kind': 'TypedefDecl', 'name': 'NSInteger', 'type': {'qualType': 'long'}}, header, 1)
        opaque = {'kind': 'EnumDecl', 'name': 'NSComparisonResult', 'id': '0x30',
                  'fixedUnderlyingType': {'qualType': 'NSInteger'}}
        built.add(opaque, header, 3)
        built.add({'kind': 'TypedefDecl', 'name': 'NSComparisonResult', 'type': {'qualType': 'enum NSComparisonResult'}},
                  header, 3)
        built.add(dict(opaque, id='0x31', inner=[{'kind': 'EnumConstantDecl', 'name': 'NSOrderedSame'}]), header, 3)
        built.add({'kind': 'FunctionDecl', 'name': 'compare', 'type': {'qualType': 'NSComparisonResult (void)'}},
                  header, 4)
        graphs = self.graphs({'NSObjCRuntime.h': (header, [('code',)] * 4)})
        blocks = emitted(built, {'compare'})
        files, placed, keep = fragments.render(graphs, blocks)
        variant = emit.VARIANTS[0]
        text = files['include/stxmac/sdk/include/NSObjCRuntime.h']
        positions = [text.index(item) for item in ('enum NSComparisonResult : NSInteger;',
                                                   'typedef enum NSComparisonResult NSComparisonResult;',
                                                   'enum NSComparisonResult : NSInteger {')]
        self.assertEqual(positions, sorted(positions))
        self.assertEqual(fragments.reach_failures(graphs[variant], placed[variant], blocks[variant], ['NSObjCRuntime.h']), [])
        # The negative control: with no opaque declaration the typedef needs the body, which comes after it.
        bare = model.Model()
        bare.add({'kind': 'TypedefDecl', 'name': 'NSInteger', 'type': {'qualType': 'long'}}, header, 1)
        bare.add({'kind': 'TypedefDecl', 'name': 'NSComparisonResult', 'type': {'qualType': 'enum NSComparisonResult'}},
                 header, 3)
        bare.add(dict(opaque, id='0x31', inner=[{'kind': 'EnumConstantDecl', 'name': 'NSOrderedSame'}]), header, 3)
        bare.add({'kind': 'FunctionDecl', 'name': 'compare', 'type': {'qualType': 'NSComparisonResult (void)'}},
                 header, 4)
        blocks = emitted(bare, {'compare'})
        files, placed, keep = fragments.render(graphs, blocks)
        self.assertEqual(fragments.reach_failures(graphs[variant], placed[variant], blocks[variant], ['NSObjCRuntime.h']),
                         ['typedef NSComparisonResult in include/NSObjCRuntime.h needs enum NSComparisonResult, '
                          'which <NSObjCRuntime.h> does not declare before it'])

    def test_a_macro_binds_at_use_so_its_names_need_only_be_emitted(self):
        # gen22: mem_alloc's form names calloc, which <rpc/xdr.h> does not declare: a macro binds
        # where it is used, so what it names must be in the variant's emitted set, nowhere in
        # particular. The negative control: a name the variant does not emit fails.
        import fragments
        xdr = (SDK + 'rpc/xdr.h', [('define', 'mem_alloc', 'calloc(1, n)')])
        stdlib = (SDK + 'stdlib.h', [('code',)])
        graphs = self.graphs({'rpc/xdr.h': xdr, 'stdlib.h': stdlib})
        variant = emit.VARIANTS[0]
        built = model.Model()
        built.add({'kind': 'FunctionDecl', 'name': 'calloc', 'type': {'qualType': 'void *(unsigned long, unsigned long)'}},
                  stdlib[0], 1)
        blocks = emitted(built, {'calloc'})[variant]
        form = emit.Block('form', 'mem_alloc', '#define mem_alloc(n) calloc ( 1 , n )', {('function', 'calloc')},
                          sites=fragments.macro_sites(graphs[variant])['mem_alloc'])
        blocks[form.key] = form
        placed = fragments.place(graphs[variant], blocks)
        self.assertEqual(fragments.reach_failures(graphs[variant], placed, blocks, ['rpc/xdr.h', 'stdlib.h']), [])
        unplaced = {key: items for key, items in placed.items()}
        unplaced[stdlib[0]] = [item for item in placed[stdlib[0]] if item[2] != ('function', 'calloc')]
        self.assertEqual(fragments.reach_failures(graphs[variant], unplaced, blocks, ['rpc/xdr.h']),
                         ['form mem_alloc needs function calloc, which the variant does not emit'])

    def test_a_container_follows_its_body_and_names_itself(self):
        # NSCursor.h: @interface at line 22, a typedef its methods use at line 111 inside the body,
        # @end at line 146; its methods return NSCursor *.
        import fragments
        header = SDK + 'NSCursor.h'
        built = model.Model()
        method = {'kind': 'ObjCMethodDecl', 'name': 'cursorForPosition:', 'returnType': {'qualType': 'NSCursor *'},
                  'inner': [{'kind': 'ParmVarDecl', 'type': {'qualType': 'NSCursorPosition'}}]}
        cursor = {'kind': 'ObjCInterfaceDecl', 'name': 'NSCursor', 'inner': [method],
                  'range': {'begin': {'col': 1}, 'end': {'line': 146}}}
        built.add(cursor, header, 22)
        built.add({'kind': 'TypedefDecl', 'name': 'NSCursorPosition', 'type': {'qualType': 'unsigned long'}}, header, 111)
        graphs = {variant: graph for variant, graph in self.graphs({'NSCursor.h': (header, [('code',)] * 146)}).items()}
        variant = ('arm64', 'objc')
        blocks = {variant: self.objc_blocks(built, {'NSCursor', 'cursorForPosition'})}
        self.assertNotIn(('fwd-class', 'NSCursor'), blocks[variant][('class', 'NSCursor')].deps)
        placed = {variant: fragments.place(graphs[variant], blocks[variant])}
        self.assertEqual(fragments.reach_failures(graphs[variant], placed[variant], blocks[variant], ['NSCursor.h']), [])
        order = [item[2] for item in placed[variant][header]]
        self.assertEqual(order, [('fwd-class', 'NSCursor'), ('typedef', 'NSCursorPosition'), ('class', 'NSCursor')])
        # The negative control: a container without its range sits at its @interface line, before the typedef.
        built = model.Model()
        built.add(dict(cursor, range={}), header, 22)
        built.add({'kind': 'TypedefDecl', 'name': 'NSCursorPosition', 'type': {'qualType': 'unsigned long'}}, header, 111)
        blocks = {variant: self.objc_blocks(built, {'NSCursor', 'cursorForPosition'})}
        placed = {variant: fragments.place(graphs[variant], blocks[variant])}
        self.assertEqual(fragments.reach_failures(graphs[variant], placed[variant], blocks[variant], ['NSCursor.h']),
                         ['class NSCursor in include/NSCursor.h needs typedef NSCursorPosition, which <NSCursor.h> '
                          'does not declare before it'])

    def test_a_protocol_list_names_protocols_where_a_class_has_the_name_too(self):
        built = model.Model()
        header = SDK + 'NSAccessibility.h'
        method = lambda returns: {'kind': 'ObjCMethodDecl', 'name': 'accessibilityParent',  # noqa: E731
                                  'returnType': {'qualType': returns}}
        built.add({'kind': 'ObjCProtocolDecl', 'name': 'NSAccessibilityElement', 'inner': [method('id')]}, header, 1)
        built.add({'kind': 'ObjCInterfaceDecl', 'name': 'NSAccessibilityElement', 'inner': [method('id')]}, header, 2)
        for returns, protocol, klass in (('id<NSAccessibilityElement>', True, False),
                                         ('NSAccessibilityElement<NSAccessibilityElement> *', True, True),
                                         ('NSArray<NSAccessibilityElement *> *', False, True),
                                         ('NSAccessibilityElement *', False, True)):
            selection = model.select(built, {'NSAccessibilityElement', 'accessibilityParent'})
            keys = emit.Resolver(built, selection).declared(returns)
            self.assertEqual((('fwd-protocol', 'NSAccessibilityElement') in keys,
                              ('fwd-class', 'NSAccessibilityElement') in keys), (protocol, klass), returns)

    def test_the_compilers_own_objc_classes_need_no_declaration_before_a_use(self):
        built = model.Model()
        built.add({'kind': 'ObjCInterfaceDecl', 'name': 'Protocol'}, SDK + 'objc/runtime.h', 1)
        method = {'kind': 'ObjCMethodDecl', 'name': 'conformsToProtocol:', 'returnType': {'qualType': 'BOOL'},
                  'inner': [{'kind': 'ParmVarDecl', 'name': 'aProtocol', 'type': {'qualType': 'Protocol *'}}]}
        built.add({'kind': 'ObjCProtocolDecl', 'name': 'NSObject', 'inner': [method]}, SDK + 'objc/NSObject.h', 1)
        selection = model.select(built, {'NSObject', 'conformsToProtocol', 'Protocol'})
        self.assertIn('Protocol', selection.classes | selection.forward_classes)
        self.assertNotIn(('fwd-class', 'Protocol'), emit.Resolver(built, selection).declared('Protocol *'))

    # --- the SDK's order-dependent content ----------------------------------------------------------
    def order_case(self, alone: dict, umbrella_tree: tuple, probe_trees: Callable, files_verified=lambda *a: True,
                   sources: Optional[dict] = None, construct: Optional[set] = None, written=()):
        """The graph after order_conditions; with `construct` (the declaration lines), after
        conditions.construct too (every file's text from `sources`, '' when not given)."""
        import fragments
        listings = {header: fragments.parse_listing(listing_text(tree)) for header, tree in alone.items()}
        graph = fragments.build_graph(listings)
        umbrella = fragments.parse_listing(listing_text(umbrella_tree))

        def probe(header, macros):
            return fragments.parse_listing(listing_text(probe_trees(header, set(macros))))
        source = (lambda file: sources[file].split('\n')) if sources is not None else None
        fragments.order_conditions(graph, umbrella, probe, files_verified, lambda file, item, here: True, source, written)
        if construct is not None:
            import conditions
            self.notes = conditions.construct(graph, lambda file: sources.get(file, '').split('\n'), set(), {},
                                              written, construct)
        return graph

    def test_an_include_decided_by_an_earlier_headers_guard_is_written_under_it(self):
        # xlocale.h includes xlocale/_ctype.h at line 2 only after ctype.h (`#ifdef _CTYPE_H_`).
        import fragments
        ctype = (SDK + 'ctype.h', [('define', '_CTYPE_H_', ''), ('code',)])
        inner = (SDK + 'xlocale/_ctype.h', [('code',)])

        def xlocale(guards):
            return (SDK + 'xlocale.h', [('define', '_XLOCALE_H_', '')] +
                    ([('include', 'xlocale/_ctype.h', inner)] if '_CTYPE_H_' in guards else [('blank',)]))
        umbrella = ('/w/umbrella.h', [('include', 'ctype.h', ctype), ('include', 'xlocale.h', xlocale({'_CTYPE_H_'}))])
        graph = self.order_case({'ctype.h': ctype, 'xlocale.h': xlocale(set())}, umbrella,
                                lambda header, macros: xlocale(macros))
        self.assertEqual(graph.cases, [])
        self.assertEqual(graph.conditions, {(SDK + 'xlocale.h', 'include', (2, SDK + 'xlocale/_ctype.h')): ('ifdef', '_CTYPE_H_')})
        self.assertEqual(graph.guards, {SDK + 'ctype.h': '_CTYPE_H_'})
        built = model.Model()
        built.add({'kind': 'FunctionDecl', 'name': 'isalnum_l', 'type': {'qualType': 'int (int)'}}, SDK + 'xlocale/_ctype.h', 1)
        built.add({'kind': 'FunctionDecl', 'name': 'isalnum', 'type': {'qualType': 'int (int)'}}, SDK + 'ctype.h', 2)
        graphs = {variant: graph for variant in emit.VARIANTS}
        blocks = emitted(built, {'isalnum_l', 'isalnum'})
        files, placed, keep = fragments.render(graphs, blocks)
        self.assertIn('#ifdef _CTYPE_H_\n#include <stxmac/sdk/include/xlocale/_ctype.h>\n#endif',
                      files['include/stxmac/sdk/include/xlocale.h'])
        self.assertIn('#define _CTYPE_H_\n', files['include/stxmac/sdk/include/ctype.h'])
        self.assertEqual(fragments.guard_failures(files, graphs), [])
        for header in ('xlocale.h', 'ctype.h'):
            files['include/' + header] = fragments.wrapper_text(header, graphs, keep)
        files['include/both.h'] = '#include <ctype.h>\n#include <xlocale.h>\n'
        files['include/reversed.h'] = '#include <xlocale.h>\n#include <ctype.h>\n'
        self.assertNotIn('isalnum_l', preprocessed(files, 'include/xlocale.h'))
        self.assertIn('isalnum_l', preprocessed(files, 'include/both.h'))
        self.assertNotIn('isalnum_l', preprocessed(files, 'include/reversed.h'))
        # The negative control: a fragment that does not define the guard the condition tests.
        broken = dict(files)
        broken['include/stxmac/sdk/include/ctype.h'] = broken['include/stxmac/sdk/include/ctype.h'].replace(
            '#define _CTYPE_H_\n', '')
        self.assertEqual(fragments.guard_failures(broken, graphs),
                         ['condition on _CTYPE_H_: the fragment of include/ctype.h does not define it'])

    def test_a_declaration_present_only_after_an_earlier_header_is_written_under_its_guard(self):
        # rpc/xdr.h line 3: xdrstdio_create, under `#ifdef _STDIO_H_`.
        stdio = (SDK + 'stdio.h', [('define', '_STDIO_H_', ''), ('code',)])

        def xdr(guards):
            return (SDK + 'rpc/xdr.h', [('define', '_RPC_XDR_H', ''), ('code',)] +
                    ([('code',)] if '_STDIO_H_' in guards else [('blank',)]))
        umbrella = ('/w/umbrella.h', [('include', 'stdio.h', stdio), ('include', 'rpc/xdr.h', xdr({'_STDIO_H_'}))])
        graph = self.order_case({'stdio.h': stdio, 'rpc/xdr.h': xdr(set())}, umbrella, lambda header, macros: xdr(macros))
        self.assertEqual(graph.conditions[(SDK + 'rpc/xdr.h', 'line', 3)], ('ifdef', '_STDIO_H_'))

    def test_a_declaration_present_only_alone_is_written_under_ifndef_and_may_differ_from_its_twin(self):
        # zconf.h line 2: `typedef unsigned char Byte;` under `#if !defined(__MACTYPES__)`; MacTypes.h
        # says `typedef UInt8 Byte;`. The two never stand together.
        import fragments
        mactypes = (SDK + 'MacTypes.h', [('define', '__MACTYPES__', ''), ('code',)])

        def zconf(guards):
            return (SDK + 'zconf.h', [('define', 'ZCONF_H', '')] +
                    ([('blank',)] if '__MACTYPES__' in guards else [('code',)]) + [('code',)])
        zlib = lambda guards: (SDK + 'zlib.h', [('include', 'zconf.h', zconf(guards))])  # noqa: E731
        umbrella = ('/w/umbrella.h', [('include', 'MacTypes.h', mactypes), ('include', 'zlib.h', zlib({'__MACTYPES__'}))])
        graph = self.order_case({'MacTypes.h': mactypes, 'zlib.h': zlib(set())}, umbrella,
                                lambda header, macros: zlib(macros))
        self.assertEqual(graph.cases, [])
        self.assertEqual(graph.conditions[(SDK + 'zconf.h', 'line', 2)], ('ifndef', '__MACTYPES__'))
        built = model.Model()
        built.add({'kind': 'TypedefDecl', 'name': 'UInt8', 'type': {'qualType': 'unsigned char'}}, SDK + 'MacTypes.h', 2)
        built.add({'kind': 'TypedefDecl', 'name': 'Byte', 'type': {'qualType': 'UInt8'}}, SDK + 'MacTypes.h', 2)
        self.assertTrue(built.add_extra({'kind': 'TypedefDecl', 'name': 'Byte', 'type': {'qualType': 'unsigned char'}},
                                        SDK + 'zconf.h', 2))
        built.add({'kind': 'TypedefDecl', 'name': 'Bytef', 'type': {'qualType': 'Byte'}}, SDK + 'zconf.h', 3)
        graphs = {variant: graph for variant in emit.VARIANTS}
        blocks = emitted(built, {'Bytef', 'Byte'})
        variant = emit.VARIANTS[0]
        files, placed, keep = fragments.render(graphs, blocks)
        self.assertIn('#ifndef __MACTYPES__\ntypedef unsigned char Byte;\n#endif',
                      without_linkage(files['include/stxmac/sdk/include/zconf.h']))
        self.assertEqual(fragments.repeat_failures(blocks[variant], {}, graph), [])
        self.assertEqual(fragments.reach_failures(graph, placed[variant], blocks[variant], ['zlib.h', 'MacTypes.h']), [])
        # The negative control: the same two spellings with no condition between them.
        self.assertEqual(fragments.repeat_failures(blocks[variant], {}, fragments.Graph()),
                         ['typedef Byte: declared differently in include/MacTypes.h, include/zconf.h'])

    def test_what_no_single_guard_decides_is_a_case_never_a_condition(self):
        # A feature macro (_USE_EXTENDED_LOCALES_), two guards together, either of two guards.
        def header(rule):
            def tree(guards):
                return (SDK + 'stdlib.h', [('define', '_STDLIB_H_', '')] + ([('code',)] if rule(guards) else
                                                                             [('blank',)]))
            return tree
        early = [(SDK + 'a.h', [('define', '_A_H_', '')]), (SDK + 'b.h', [('define', '_B_H_', '')])]
        rules = {'no header guard decides it': lambda guards: False,
                 'only a combination': lambda guards: {'_A_H_', '_B_H_'} <= guards,
                 'either of two': lambda guards: bool({'_A_H_', '_B_H_'} & guards)}
        for reason, rule in rules.items():
            tree = header(rule)
            umbrella = ('/w/umbrella.h', [('include', 'a.h', early[0]), ('include', 'b.h', early[1]),
                                          ('include', 'stdlib.h', (SDK + 'stdlib.h', [('define', '_STDLIB_H_', ''), ('code',)]))])
            graph = self.order_case({'stdlib.h': tree(set())}, umbrella, lambda name, macros: tree(macros))
            self.assertEqual(graph.conditions, {}, reason)
            self.assertEqual(len(graph.cases), 1, reason)
            self.assertIn(reason, graph.cases[0])

    def test_different_definitions_of_one_macro_stand_apart_only_under_exclusive_conditions(self):
        import fragments
        one, two = SDK + '_mb_cur_max.h', SDK + '_stdlib.h'
        block = emit.Block('macro-value', 'MB_CUR_MAX', 'x', sites=[(one, 3, 'h1'), (two, 9, 'h2')])
        graph = fragments.Graph()
        graph.guards = {one: '_MB_CUR_MAX_H_'}
        graph.conditions = {(two, 'define', (9, 'MB_CUR_MAX')): ('ifndef', '_MB_CUR_MAX_H_')}
        self.assertEqual(fragments.repeat_failures({block.key: block}, {}, graph), [])
        # The negative controls: two unprotected bodies that are not exclusive fail, and a condition
        # on a third header's guard is no exclusion. (Under their own #ifndef both hold: F7.)
        guarded = {('MB_CUR_MAX', one): True, ('MB_CUR_MAX', two): True}
        self.assertEqual(fragments.repeat_failures({block.key: block}, guarded, fragments.Graph()), [])
        guarded = {}
        self.assertEqual(len(fragments.repeat_failures({block.key: block}, guarded, fragments.Graph())), 1)
        graph.conditions = {(two, 'define', (9, 'MB_CUR_MAX')): ('ifndef', '_XLOCALE_H_')}
        self.assertEqual(len(fragments.repeat_failures({block.key: block}, guarded, graph)), 1)

    # --- a macro the SDK defines in two ways -------------------------------------------------------
    def mb_cur_max(self, undef: bool = True):
        """_stdlib.h: `extern int __mb_cur_max;` and `#define MB_CUR_MAX __mb_cur_max` under its own
        #ifndef; _mb_cur_max.h (which xlocale.h reaches): ___mb_cur_max, then `#undef MB_CUR_MAX`
        and `#define MB_CUR_MAX (___mb_cur_max())`."""
        import fragments
        stdlib = (SDK + '_stdlib.h', [('define', '_STDLIB_H_', ''), ('code',), ('define', 'MB_CUR_MAX', '__mb_cur_max')])
        maximum = (SDK + '_mb_cur_max.h', [('define', '__MB_CUR_MAX_H_', ''), ('code',)] +
                   ([('undef', 'MB_CUR_MAX')] if undef else [('blank',)]) +
                   [('define', 'MB_CUR_MAX', '(___mb_cur_max())')])
        graph = fragments.build_graph({'stdlib.h': fragments.parse_listing(listing_text(stdlib)),
                                       'xlocale.h': fragments.parse_listing(listing_text(maximum))})
        built = model.Model()
        built.add({'kind': 'VarDecl', 'name': '__mb_cur_max', 'type': {'qualType': 'int'}, 'storageClass': 'extern'},
                  stdlib[0], 2)
        built.add({'kind': 'FunctionDecl', 'name': '___mb_cur_max', 'type': {'qualType': 'int (void)'}}, maximum[0], 2)
        variant = emit.VARIANTS[0]
        blocks = emitted(built, {'__mb_cur_max', '___mb_cur_max'})[variant]
        form = emit.Block('form', 'MB_CUR_MAX', '#define MB_CUR_MAX ((size_t)___mb_cur_max())',
                          {('function', '___mb_cur_max')}, sites=fragments.macro_sites(graph)['MB_CUR_MAX'])
        blocks[form.key] = form
        run = generate.Run.__new__(generate.Run)
        run.graphs = {variant: graph}
        run.models = {variant: built}
        final = fragments.Listing()
        final.final = {'MB_CUR_MAX': mock_hash('(___mb_cur_max())')}
        run.umbrella_listing = lambda wanted: final
        guarded = {('MB_CUR_MAX', stdlib[0]): True, ('MB_CUR_MAX', maximum[0]): False}
        self.assertEqual(run.macro_site_texts(variant, blocks, guarded), [])
        graphs = {each: graph for each in emit.VARIANTS}
        files, placed, keep = fragments.render(graphs, {each: blocks for each in emit.VARIANTS})
        for header in ('stdlib.h', 'xlocale.h'):
            files['include/' + header] = fragments.wrapper_text(header, graphs, keep)
        files['include/forward.h'] = '#include <stdlib.h>\n#include <xlocale.h>\n'
        files['include/backward.h'] = '#include <xlocale.h>\n#include <stdlib.h>\n'
        return graph, blocks, guarded, placed, files

    def test_a_definition_after_the_sdks_undef_replaces_another_in_every_order(self):
        import fragments
        graph, blocks, guarded, placed, files = self.mb_cur_max()
        self.assertIn('#ifndef MB_CUR_MAX\n#define MB_CUR_MAX __mb_cur_max\n#endif',
                      files['include/stxmac/sdk/include/_stdlib.h'])
        self.assertIn('#undef MB_CUR_MAX\n#define MB_CUR_MAX ((size_t)___mb_cur_max())',
                      files['include/stxmac/sdk/include/_mb_cur_max.h'])
        notes = []
        self.assertEqual(fragments.repeat_failures(blocks, guarded, graph, notes), [])
        self.assertEqual(notes, [])  # the negative control: protected at every site, no report line
        self.assertEqual(fragments.reach_failures(graph, placed[emit.VARIANTS[0]], blocks, ['stdlib.h', 'xlocale.h']), [])
        # As the SDK: the variable alone, the function after xlocale.h in either order.
        self.assertIn('= MB_CUR_MAX __mb_cur_max', preprocessed(files, 'include/stdlib.h'))
        for unit in ('include/forward.h', 'include/backward.h'):
            self.assertIn('= MB_CUR_MAX ((size_t)___mb_cur_max())', preprocessed(files, unit))
        # The negative control: the same redefinition with neither the #undef nor the own #ifndef
        # fails F7 (census.f7_verdicts: differ-open), and the text it would write redefines the macro.
        # (With _stdlib.h's own #ifndef kept, the census classes it differ-single-open, covered.)
        graph, blocks, guarded, placed, files = self.mb_cur_max(undef=False)
        notes = []
        self.assertEqual(fragments.repeat_failures(blocks, guarded, graph, notes), [])
        # Covered as the SDK's own behaviour (ruled 2026-12-25): one report line, and every site as
        # the SDK has it: _stdlib.h keeps its own #ifndef, _mb_cur_max.h has no #undef to keep.
        self.assertEqual(notes, ['macro MB_CUR_MAX: differ-single-open, unprotected in include/_mb_cur_max.h among '
                                 'include/_mb_cur_max.h, include/_stdlib.h; every site as the SDK writes it'])
        self.assertIn('#ifndef MB_CUR_MAX\n#define MB_CUR_MAX __mb_cur_max\n#endif',
                      files['include/stxmac/sdk/include/_stdlib.h'])
        self.assertNotIn('#undef MB_CUR_MAX', files['include/stxmac/sdk/include/_mb_cur_max.h'])
        self.assertIn('\n#define MB_CUR_MAX ((size_t)___mb_cur_max())', files['include/stxmac/sdk/include/_mb_cur_max.h'])
        guarded[('MB_CUR_MAX', SDK + '_stdlib.h')] = False
        self.assertEqual(fragments.repeat_failures(blocks, guarded, graph),
                         ['macro MB_CUR_MAX: defined differently in include/_mb_cur_max.h, include/_stdlib.h, without '
                          'an #ifndef guard or an #undef before it in include/_mb_cur_max.h, include/_stdlib.h'])
        with self.assertRaises(AssertionError):
            preprocessed(files, 'include/forward.h')

    def test_what_a_macros_own_ifndef_holds_is_written_under_it(self):
        # _stdlib.h line 2, `extern int __mb_cur_max;`, stands under `#ifndef MB_CUR_MAX`: it is read
        # alone and not after _mb_cur_max.h. The macro's own #ifndef decides it; no header's guard does.
        import fragments
        maximum = (SDK + '_mb_cur_max.h', [('define', '__MB_CUR_MAX_H_', ''), ('define', 'MB_CUR_MAX', '(m())')])

        def stdlib(macros):
            body = [('blank',), ('blank',)] if 'MB_CUR_MAX' in macros else \
                [('code',), ('define', 'MB_CUR_MAX', '__mb_cur_max')]
            return (SDK + '_stdlib.h', [('define', '_STDLIB_H_', '')] + body)
        umbrella = ('/w/umbrella.h', [('include', 'xlocale.h', maximum), ('include', 'stdlib.h', stdlib({'MB_CUR_MAX'}))])
        graph = self.order_case({'stdlib.h': stdlib(set()), 'xlocale.h': maximum}, umbrella,
                                lambda header, macros: stdlib(macros))
        self.assertEqual(graph.cases, [])
        self.assertEqual(graph.conditions, {(SDK + '_stdlib.h', 'line', 2): ('ifndef', 'MB_CUR_MAX')})
        self.assertEqual((graph.own, graph.guards), ({'MB_CUR_MAX'}, {}))
        self.assertEqual(fragments.guard_failures({}, {emit.VARIANTS[0]: graph}), [])
        # Only a condition the text writes needs a holder: on 5124e3f1 every condition did, written
        # or not (AF_INET6, CF_CONSUMED). The negative control: written, it needs its holder.
        graph.own = set()
        self.assertEqual(fragments.guard_failures({'include/x.h': 'int x;\n'}, {emit.VARIANTS[0]: graph}), [])
        self.assertEqual(fragments.guard_failures({'include/x.h': '#ifndef MB_CUR_MAX\nint x;\n#endif\n'},
                                                  {emit.VARIANTS[0]: graph}),
                         ['condition on MB_CUR_MAX: no fragment of ours defines it at its SDK site (arm64 objc)'])

    def test_the_readme_names_the_configuration_it_holds_for(self):
        features = {'arm64 objc': {'_USE_EXTENDED_LOCALES_': None, '__DARWIN_C_LEVEL': '900000L'},
                    'arm64 plain': {'_USE_EXTENDED_LOCALES_': None, '__DARWIN_C_LEVEL': '900000L'}}
        text = generate.readme_text(features, {'sdk': '15', 'architectures': ['arm64', 'x86_64'],
                                               'minimum_macos': '14.0'})
        self.assertIn('| `_USE_EXTENDED_LOCALES_` | undefined | undefined |', text)
        self.assertIn('| `__DARWIN_C_LEVEL` | `900000L` | `900000L` |', text)
        self.assertIn('is outside what this tree describes', text)

    def test_what_clangs_headers_declare_is_declared_where_the_sdk_includes_them(self):
        # sys/random.h: `#include <stddef.h>` (clang's), then getentropy(void *, size_t). size_t's own
        # SDK site is elsewhere (sys/_types/_size_t.h), which this header does not reach.
        import fragments
        clang = '/toolchain/lib/clang/23/include/'
        stddef = (clang + 'stddef.h', [('code',)])
        random = (SDK + 'sys/random.h', [('include', 'stddef.h', stddef), ('code',)])
        own = (SDK + 'sys/_types/_size_t.h', [('code',)])
        other = (SDK + 'sys/types.h', [('include', 'sys/_types/_size_t.h', own)])
        graphs = self.graphs({'sys/random.h': random, 'sys/types.h': other})
        built = model.Model()
        built.add({'kind': 'TypedefDecl', 'name': 'size_t', 'type': {'qualType': 'unsigned long'}}, clang + 'stddef.h', 1)
        built.add({'kind': 'TypedefDecl', 'name': 'size_t', 'type': {'qualType': 'unsigned long'}}, own[0], 1)
        built.add({'kind': 'FunctionDecl', 'name': 'getentropy', 'type': {'qualType': 'int (void *, size_t)'}},
                  random[0], 2)
        self.assertEqual(built.resource, {clang + 'stddef.h': {('typedef', 'size_t')}})
        variant = emit.VARIANTS[0]
        blocks = emitted(built, {'getentropy', 'size_t'})
        files, placed, keep = fragments.render(graphs, blocks)
        text = files['include/stxmac/sdk/include/sys/random.h']
        self.assertLess(text.index('#include <stddef.h>'), text.index('getentropy'))
        self.assertNotIn('size_t;', text)
        self.assertEqual(fragments.reach_failures(graphs[variant], placed[variant], blocks[variant], ['sys/random.h'],
                                                  built.resource), [])
        # The negative control: without what clang's header declares, size_t is not declared first.
        self.assertEqual(fragments.reach_failures(graphs[variant], placed[variant], blocks[variant], ['sys/random.h']),
                         ['function getentropy in include/sys/random.h needs typedef size_t, which <sys/random.h> '
                          'does not declare before it'])

    def test_an_include_absent_because_its_target_is_already_included_is_written_always(self):
        # CoreServices.h line 2: `#ifndef __COREFOUNDATION__ #include <CoreFoundation/CoreFoundation.h>`.
        core = (SDK + 'CoreFoundation.h', [('define', '__COREFOUNDATION__', ''), ('code',)])
        alone = (SDK + 'CoreServices.h', [('define', '__CORESERVICES__', ''), ('include', 'CoreFoundation.h', core)])
        skipped = (SDK + 'CoreServices.h', [('define', '__CORESERVICES__', ''), ('blank',)])
        never = lambda header, macros: skipped  # noqa: E731
        graph = self.order_case({'CoreServices.h': alone, 'CoreFoundation.h': core},
                                ('/w/umbrella.h', [('include', 'CoreFoundation.h', core), ('include', 'CoreServices.h', skipped)]),
                                never)
        self.assertEqual((graph.cases, graph.conditions), ([], {}))
        self.assertIn((2, SDK + 'CoreFoundation.h'), graph.includes[SDK + 'CoreServices.h'])
        # The negative controls: the target read only after, or never, is no such include.
        for umbrella in (('/w/umbrella.h', [('include', 'CoreServices.h', skipped), ('include', 'CoreFoundation.h', core)]),
                         ('/w/umbrella.h', [('include', 'CoreServices.h', skipped)])):
            graph = self.order_case({'CoreServices.h': alone, 'CoreFoundation.h': core}, umbrella, never)
            self.assertEqual(len(graph.cases), 1)
            self.assertIn('the include of include/CoreFoundation.h at line 2', graph.cases[0])

    def guarded_include_case(self, condition: str = '__MACTYPES__', around: Optional[tuple] = None):
        """AIFF.h writes `#ifndef __MACTYPES__` / `#include <MacTypes.h>` (line 4), and every reading
        reaches AIFF.h through Umb.h, which includes MacTypes.h first: no listing shows the include.
        (graph, files, keep)."""
        import fragments
        mactypes = (SDK + 'MacTypes.h', [('blank',), ('define', '__MACTYPES__', ''), ('code',), ('blank',)])
        aiff = (SDK + 'AIFF.h', [('blank',), ('define', '__AIFF__', ''), ('blank',), ('blank',), ('blank',),
                                 ('code',), ('blank',)])
        umb = (SDK + 'Umb.h', [('include', 'MacTypes.h', mactypes), ('include', 'AIFF.h', aiff)])
        sources = {SDK + 'MacTypes.h': '#ifndef __MACTYPES__\n#define __MACTYPES__\ntypedef unsigned int UInt32;\n'
                                       '#endif\n',
                   SDK + 'AIFF.h': '#ifndef __AIFF__\n#define __AIFF__\n%s\n#include <MacTypes.h>\n%s\n'
                                   'extern UInt32 aiff_size;\n#endif\n' % (around or ('#ifndef %s' % condition, '#endif')),
                   SDK + 'Umb.h': '#include <MacTypes.h>\n#include <AIFF.h>\n'}
        graph = self.order_case({'Umb.h': umb, 'MacTypes.h': mactypes}, ('/w/umbrella.h', [('include', 'Umb.h', umb)]),
                                self.no_probe, sources=sources,
                                construct={(SDK + 'MacTypes.h', 3), (SDK + 'AIFF.h', 6)})
        built = model.Model()
        built.add({'kind': 'TypedefDecl', 'name': 'UInt32', 'type': {'qualType': 'unsigned int'}}, SDK + 'MacTypes.h', 3)
        built.add({'kind': 'VarDecl', 'name': 'aiff_size', 'storageClass': 'extern', 'type': {'qualType': 'UInt32'}},
                  SDK + 'AIFF.h', 6)
        graphs = {variant: graph for variant in emit.VARIANTS}
        files, placed, keep = fragments.render(graphs, emitted(built, {'aiff_size', 'UInt32'}))
        for header in ('Umb.h', 'MacTypes.h'):
            files['include/' + header] = fragments.wrapper_text(header, graphs, keep)
        return graph, files, graphs

    def test_an_include_under_its_targets_guard_that_no_reading_shows_is_written_under_it(self):
        import fragments
        graph, files, graphs = self.guarded_include_case()
        self.assertEqual(graph.cases, [])
        aiff = files['include/stxmac/sdk/include/AIFF.h']
        self.assertIn('#ifndef __MACTYPES__\n#include <MacTypes.h>\n#endif', aiff)
        self.assertIn('#define __MACTYPES__\n', files['include/stxmac/sdk/include/MacTypes.h'])
        self.assertEqual(fragments.guard_failures(files, graphs), [])
        # The fragment by itself reads UInt32 before aiff_size, as the SDK header by itself does...
        alone = preprocessed(files, 'include/stxmac/sdk/include/AIFF.h')
        self.assertIn('UInt32;', alone)
        self.assertLess(alone.index('UInt32;'), alone.index('aiff_size'))
        # ...and the umbrella reads MacTypes.h once (the guard holds after it).
        umbrella = preprocessed(files, 'include/Umb.h')
        self.assertEqual(umbrella.count('UInt32;'), 1)
        # The negative control: an #ifndef of a macro that is not the target's guard is not kept as
        # written; it folds as any condition does (SOME_SETTING is undefined in every reading).
        graph, files, _ = self.guarded_include_case('SOME_SETTING')
        self.assertNotIn('SOME_SETTING', files['include/stxmac/sdk/include/AIFF.h'])
        self.assertIn('\n#include <MacTypes.h>\n', files['include/stxmac/sdk/include/AIFF.h'])
        self.assertEqual(graph.text_guarded, {})

    def test_an_include_every_reading_had_already_read_is_written_where_it_can_hold(self):
        # IOHIDBase.h: a plain include of CoreFoundation.h, which every reading has read before, so
        # no listing records it; the fragment alone needs it as the SDK header alone does.
        for around, written in ((('/* plain */', '/* end */'), '\n#include <MacTypes.h>\n'),
                                (('#if 1', '#endif'), '\n#include <MacTypes.h>\n')):
            graph, files, _ = self.guarded_include_case(around=around)
            self.assertEqual(graph.cases, [])
            aiff = files['include/stxmac/sdk/include/AIFF.h']
            self.assertIn(written, aiff, around)
            self.assertNotIn('#ifndef __MACTYPES__\n#include', aiff)  # a plain include stays plain
            self.assertEqual(graph.text_guarded, {})
            alone = preprocessed(files, 'include/stxmac/sdk/include/AIFF.h')
            self.assertLess(alone.index('UInt32;'), alone.index('aiff_size'))
        # The negative control: under a condition that folds false the SDK header never includes it.
        graph, files, _ = self.guarded_include_case(around=('#if 0', '#endif'))
        self.assertNotIn('MacTypes.h', files['include/stxmac/sdk/include/AIFF.h'])

    # --- the SDK's own directive, read from its text --------------------------------------------------
    def no_probe(self, header, macros):
        raise AssertionError('a directive read from the text needs no probe')

    def test_the_sdks_single_directive_is_written_and_its_macro_defined_at_its_line(self):
        # xlocale.h: `#ifdef ___WCTYPE_H_` around its include of xlocale/___wctype.h. ___wctype.h
        # defines ___WCTYPE_H_ at line 3, its second macro inside its guard `#ifndef __WCTYPE_H_`.
        import fragments
        inner = (SDK + 'xlocale/___wctype.h', [('code',)])
        wctype = (SDK + '___wctype.h', [('blank',), ('define', '__WCTYPE_H_', ''), ('define', '___WCTYPE_H_', ''),
                                         ('code',), ('blank',)])
        xlocale = lambda present: (SDK + 'xlocale.h', [('code',), ('blank',),  # noqa: E731
                                                       ('include', 'xlocale/___wctype.h', inner) if present else ('blank',),
                                                       ('blank',)])
        sources = {SDK + 'xlocale.h': 'int a;\n#ifdef ___WCTYPE_H_\n#include <xlocale/___wctype.h>\n#endif\n',
                   SDK + '___wctype.h': '#ifndef __WCTYPE_H_\n#define __WCTYPE_H_\n#define ___WCTYPE_H_\nint b;\n#endif\n'}
        graph = self.order_case({'xlocale.h': xlocale(False), '___wctype.h': wctype},
                                ('/w/umbrella.h', [('include', '___wctype.h', wctype), ('include', 'xlocale.h', xlocale(True))]),
                                self.no_probe, sources=sources)
        self.assertEqual(graph.cases, [])
        self.assertEqual(graph.conditions, {(SDK + 'xlocale.h', 'include', (3, inner[0])): ('ifdef', '___WCTYPE_H_')})
        self.assertEqual(graph.defined_at, {SDK + '___wctype.h': [(3, '___WCTYPE_H_')]})
        built = model.Model()
        built.add({'kind': 'FunctionDecl', 'name': 'iswalnum_l', 'type': {'qualType': 'int (int)'}}, inner[0], 1)
        built.add({'kind': 'FunctionDecl', 'name': 'iswalnum', 'type': {'qualType': 'int (int)'}}, wctype[0], 4)
        graphs = {variant: graph for variant in emit.VARIANTS}
        blocks = emitted(built, {'iswalnum_l', 'iswalnum'})
        files, placed, keep = fragments.render(graphs, blocks)
        self.assertIn('#define ___WCTYPE_H_\n', files['include/stxmac/sdk/include/___wctype.h'])
        self.assertEqual(fragments.guard_failures(files, graphs), [])
        for header in ('xlocale.h', '___wctype.h'):
            files['include/' + header] = fragments.wrapper_text(header, graphs, keep)
        files['include/both.h'] = '#include <___wctype.h>\n#include <xlocale.h>\n'
        self.assertIn('iswalnum_l', preprocessed(files, 'include/both.h'))
        self.assertNotIn('iswalnum_l', preprocessed(files, 'include/xlocale.h'))
        # The negative control: the holder's fragment without the definition fails the holder check.
        broken = dict(files)
        broken['include/stxmac/sdk/include/___wctype.h'] = files['include/stxmac/sdk/include/___wctype.h'].replace(
            '#define ___WCTYPE_H_\n', '')
        self.assertEqual(fragments.guard_failures(broken, graphs),
                         ['condition on ___WCTYPE_H_: the fragment of include/___wctype.h does not define it'])

    def once_case(self, define_in_types: bool = True):
        # CTFont.h and ATSTypes.h: `#ifndef ATSFONTREF_DEFINED`, a declaration, `#define
        # ATSFONTREF_DEFINED 1`, `#endif`. Read alone (through AppKit.h) ATSTypes.h comes first; the
        # umbrella reads CTFont.h first.
        def header(name: str, present: bool, defines: bool = True):
            body = [('code',), ('define', 'ATSFONTREF_DEFINED', '1') if defines else ('blank',)] if present \
                else [('blank',), ('blank',)]
            return (SDK + name, [('code',), ('blank',)] + body + [('blank',)])
        text = 'int a;\n#ifndef ATSFONTREF_DEFINED\ntypedef unsigned int ATSFontRef;\n%s\n#endif\n'
        sources = {SDK + 'CTFont.h': text % '#define ATSFONTREF_DEFINED 1',
                   SDK + 'ATSTypes.h': text % ('#define ATSFONTREF_DEFINED 1' if define_in_types else '')}
        types = header('ATSTypes.h', True, define_in_types)
        appkit = (SDK + 'AppKit.h', [('include', 'ATSTypes.h', types),
                                     ('include', 'CTFont.h', header('CTFont.h', not define_in_types))])
        umbrella = ('/w/umbrella.h', [('include', 'CTFont.h', header('CTFont.h', True)),
                                      ('include', 'ATSTypes.h', header('ATSTypes.h', not define_in_types, define_in_types))])
        return self.order_case({'AppKit.h': appkit, 'ATSTypes.h': types}, umbrella, self.no_probe, sources=sources)

    def test_a_shared_once_macro_makes_two_definitions_exclusive(self):
        import fragments
        graph = self.once_case()
        self.assertEqual(graph.cases, [])
        self.assertEqual(graph.once, {(SDK + 'CTFont.h', 'ATSFONTREF_DEFINED'), (SDK + 'ATSTypes.h', 'ATSFONTREF_DEFINED')})
        built = model.Model()
        for name in ('CTFont.h', 'ATSTypes.h'):
            built.add({'kind': 'TypedefDecl', 'name': 'ATSFontRef', 'type': {'qualType': 'unsigned int'}}, SDK + name, 3)
        graphs = {variant: graph for variant in emit.VARIANTS}
        blocks = emitted(built, {'ATSFontRef'})
        files, placed, keep = fragments.render(graphs, blocks)
        for name in ('CTFont.h', 'ATSTypes.h'):
            self.assertIn('#ifndef ATSFONTREF_DEFINED\ntypedef unsigned int ATSFontRef;\n#define ATSFONTREF_DEFINED 1\n'
                          '#endif',
                          without_linkage(files['include/stxmac/sdk/include/' + name]))
            files['include/' + name] = '#include <stxmac/sdk/include/%s>\n' % name
        files['include/forward.h'] = '#include <CTFont.h>\n#include <ATSTypes.h>\n'
        files['include/backward.h'] = '#include <ATSTypes.h>\n#include <CTFont.h>\n'
        for unit in ('include/forward.h', 'include/backward.h'):
            self.assertEqual(preprocessed(files, unit).count('typedef unsigned int ATSFontRef;'), 1)
        record = emit.Block('record', 'struct ats', 'struct ats { int a; };', sites=[(SDK + 'CTFont.h', 3, ''),
                                                                                   (SDK + 'ATSTypes.h', 3, '')])
        record.definition = True
        self.assertEqual(fragments.repeat_failures({record.key: record}, {}, graph), [])
        # The negative control: ATSTypes.h's block without its #define is no once-block; the two
        # definitions may then both be read.
        graph = self.once_case(define_in_types=False)
        self.assertNotIn((SDK + 'ATSTypes.h', 'ATSFONTREF_DEFINED'), graph.once)
        self.assertEqual(fragments.repeat_failures({record.key: record}, {}, graph),
                         ['record struct ats: a definition in include/ATSTypes.h, include/CTFont.h'])

    def test_a_header_under_its_include_guard_keeps_its_content_reachable(self):
        # MacTypes.h: `#ifndef __MACTYPES__`, `#define __MACTYPES__`, its typedefs, `#endif`. zconf.h
        # tests __MACTYPES__ (`#if !defined(__MACTYPES__)` around Byte), so MacTypes.h holds the
        # macro, inside its own include guard: that guard is the fragment's guard, never a condition
        # on MacTypes.h's content (nor a once-block).
        import fragments
        sources = {SDK + 'MacTypes.h': '#ifndef __MACTYPES__\n#define __MACTYPES__\ntypedef unsigned char UInt8;\n#endif\n',
                   SDK + 'zconf.h': '#ifndef ZCONF_H\n#define ZCONF_H\n#if !defined(__MACTYPES__)\n'
                                    'typedef unsigned char Byte;\n#endif\ntypedef Byte Bytef;\n#endif\n',
                   SDK + 'Audio.h': '#include <MacTypes.h>\nextern void audio(UInt8);\n'}
        mactypes = (SDK + 'MacTypes.h', [('blank',), ('define', '__MACTYPES__', ''), ('code',), ('blank',)])
        zconf = lambda byte: (SDK + 'zconf.h', [('blank',), ('define', 'ZCONF_H', ''), ('blank',),  # noqa: E731
                                                ('code',) if byte else ('blank',), ('blank',), ('code',), ('blank',)])
        zlib = lambda byte: (SDK + 'zlib.h', [('include', 'zconf.h', zconf(byte))])  # noqa: E731
        audio = (SDK + 'Audio.h', [('include', 'MacTypes.h', mactypes), ('code',)])
        graph = self.order_case({'MacTypes.h': mactypes, 'zlib.h': zlib(True), 'Audio.h': audio},
                                ('/w/umbrella.h', [('include', 'MacTypes.h', mactypes), ('include', 'zlib.h', zlib(False))]),
                                self.no_probe, sources=sources)
        self.assertEqual(graph.cases, [])
        self.assertEqual(graph.conditions, {(SDK + 'zconf.h', 'line', 4): ('ifndef', '__MACTYPES__')})
        self.assertEqual(graph.once, set())
        built = model.Model()
        built.add({'kind': 'TypedefDecl', 'name': 'UInt8', 'type': {'qualType': 'unsigned char'}}, mactypes[0], 3)
        built.add_extra({'kind': 'TypedefDecl', 'name': 'Byte', 'type': {'qualType': 'unsigned char'}}, zconf(True)[0], 4)
        built.add({'kind': 'TypedefDecl', 'name': 'Bytef', 'type': {'qualType': 'Byte'}}, zconf(True)[0], 6)
        built.add({'kind': 'FunctionDecl', 'name': 'audio', 'type': {'qualType': 'void (UInt8)'}}, audio[0], 2)
        graphs = {variant: graph for variant in emit.VARIANTS}
        blocks = emitted(built, {'audio', 'Bytef'})
        files, placed, keep = fragments.render(graphs, blocks)
        variant = emit.VARIANTS[0]
        self.assertEqual(fragments.reach_failures(graph, placed[variant], blocks[variant],
                                                  ['MacTypes.h', 'zlib.h', 'Audio.h']), [])
        for header in ('MacTypes.h', 'zlib.h', 'Audio.h'):
            files['include/' + header] = fragments.wrapper_text(header, graphs, keep)
        self.assertIn('typedef unsigned char UInt8;', preprocessed(files, 'include/Audio.h'))
        files['include/both.h'] = '#include <Audio.h>\n#include <zlib.h>\n'
        self.assertNotIn('typedef unsigned char Byte;', preprocessed(files, 'include/both.h'))
        self.assertIn('typedef unsigned char Byte;', preprocessed(files, 'include/zlib.h'))
        # The guard is told from a once-block by what stands outside it.
        self.assertEqual(fragments.include_guard(sources[SDK + 'MacTypes.h'].split('\n')), (1, 4, '__MACTYPES__'))
        self.assertIsNone(fragments.include_guard(('int a;\n' + sources[SDK + 'MacTypes.h']).split('\n')))

    def size_t_case(self, outer: str):
        # sys/_types/_size_t.h:50, `typedef __darwin_size_t size_t;` inside `#ifndef _SIZE_T` (a
        # once-block), inside the #else of `#if USE_CLANG_STDDEF`, which the header itself defines
        # from __has_feature(modules). The umbrella reads clang's <__stddef_size_t.h> first, which
        # defines _SIZE_T too.
        text = ('#if defined(__has_feature) && __has_feature(modules)\n#define USE_CLANG_STDDEF 1\n#else\n'
                '#define USE_CLANG_STDDEF 0\n#endif\n#if %s\nint clang_branch;\n#else\n#ifndef _SIZE_T\n'
                '#define _SIZE_T\ntypedef unsigned long size_t;\n#endif\n#endif\n' % outer)
        sizes = lambda present: (SDK + 'sys/_types/_size_t.h',  # noqa: E731
                                 [('blank',)] * 3 + [('define', 'USE_CLANG_STDDEF', '0')] + [('blank',)] * 5 +
                                 ([('define', '_SIZE_T', ''), ('code',)] if present else [('blank',), ('blank',)]) +
                                 [('blank',)] * 2)
        clang = ('/toolchain/lib/clang/23/include/__stddef_size_t.h', [('define', '_SIZE_T', ''), ('code',)])
        appkit = (SDK + 'AppKit.h', [('include', 'sys/_types/_size_t.h', sizes(True))])
        umbrella = ('/w/umbrella.h', [('include', '__stddef_size_t.h', clang), ('include', 'AppKit.h',
                                      (SDK + 'AppKit.h', [('include', 'sys/_types/_size_t.h', sizes(False))]))])
        return self.order_case({'AppKit.h': appkit}, umbrella, self.no_probe,
                               sources={SDK + 'sys/_types/_size_t.h': text})

    def test_an_outer_block_fixed_by_the_header_itself_does_not_decide(self):
        graph = self.size_t_case('USE_CLANG_STDDEF')
        self.assertEqual(graph.cases, [])
        self.assertEqual(graph.conditions[(SDK + 'sys/_types/_size_t.h', 'line', 11)], ('ifndef', '_SIZE_T'))
        self.assertIn((SDK + 'sys/_types/_size_t.h', '_SIZE_T'), graph.once)
        # The negative control: an outer block on a macro the header does not define is pending (a
        # case unless the directives written by construction decide it: test_conditions_by_construction).
        graph = self.size_t_case('OTHER_CONDITION')
        self.assertEqual(graph.conditions, {})
        self.assertTrue(graph.pending and all('nested conditions decide it together' in case for _, _, case in graph.pending))

    def test_one_name_under_two_once_blocks_one_of_them_clangs_is_reached_in_both_orders(self):
        # sys/_types/_size_t.h: `#ifndef _SIZE_T`, `#define _SIZE_T`, `#include <machine/_types.h>`,
        # `typedef __darwin_size_t size_t;`, `#endif`; clang's <__stddef_size_t.h>: `#if
        # !defined(_SIZE_T)`, `#define _SIZE_T`, `typedef __SIZE_TYPE__ size_t;`. Whichever comes first
        # defines _SIZE_T and declares size_t; the block is tested once, at its directive.
        import fragments
        text = ('#if defined(__has_feature) && __has_feature(modules)\n#define USE_CLANG_STDDEF 1\n#else\n'
                '#define USE_CLANG_STDDEF 0\n#endif\n#if USE_CLANG_STDDEF\nint clang_branch;\n#else\n#ifndef _SIZE_T\n'
                '#define _SIZE_T\n#include <machine/_types.h>\ntypedef __darwin_size_t size_t;\n#endif\n#endif\n')
        machine = (SDK + 'machine/_types.h', [('code',)])
        sizes = lambda present: (SDK + 'sys/_types/_size_t.h',  # noqa: E731
                                 [('blank',)] * 3 + [('define', 'USE_CLANG_STDDEF', '0')] + [('blank',)] * 5 +
                                 ([('define', '_SIZE_T', ''), ('include', 'machine/_types.h', machine), ('code',)]
                                  if present else [('blank',)] * 3) + [('blank',)] * 2)
        clang = lambda present: ('/toolchain/lib/clang/23/include/__stddef_size_t.h',  # noqa: E731
                                 [('define', '_SIZE_T', ''), ('code',)] if present else [('blank',), ('blank',)])
        sdk_first = lambda: (SDK + 'a_sdk.h', [('include', 'sys/_types/_size_t.h', sizes(True)),  # noqa: E731
                                               ('include', '__stddef_size_t.h', clang(False)), ('code',)])
        clang_first = lambda: (SDK + 'b_clang.h', [('include', '__stddef_size_t.h', clang(True)),  # noqa: E731
                                                   ('include', 'sys/_types/_size_t.h', sizes(False)), ('code',)])
        umbrella = ('/w/umbrella.h', [('include', 'b_clang.h', clang_first()),
                                      ('include', 'a_sdk.h', (SDK + 'a_sdk.h', [('include', 'sys/_types/_size_t.h', sizes(False)),
                                                                                ('include', '__stddef_size_t.h', clang(False)),
                                                                                ('code',)]))])
        graph = self.order_case({'a_sdk.h': sdk_first(), 'b_clang.h': clang_first()}, umbrella, self.no_probe,
                                sources={SDK + 'sys/_types/_size_t.h': text})
        self.assertEqual(graph.cases, [])
        built = model.Model()
        built.add({'kind': 'TypedefDecl', 'name': '__darwin_size_t', 'type': {'qualType': 'unsigned long'}}, machine[0], 1)
        built.add({'kind': 'TypedefDecl', 'name': 'size_t', 'type': {'qualType': '__darwin_size_t'}}, sizes(True)[0], 12)
        built.add({'kind': 'TypedefDecl', 'name': 'size_t', 'type': {'qualType': 'unsigned long'}}, clang(True)[0], 2)
        built.add({'kind': 'FunctionDecl', 'name': 'use_a', 'type': {'qualType': 'void (size_t)'}}, SDK + 'a_sdk.h', 3)
        built.add({'kind': 'FunctionDecl', 'name': 'use_b', 'type': {'qualType': 'void (size_t)'}}, SDK + 'b_clang.h', 3)
        graphs = {variant: graph for variant in emit.VARIANTS}
        blocks = emitted(built, {'use_a', 'use_b'})
        files, placed, keep = fragments.render(graphs, blocks)
        self.assertIn('#ifndef _SIZE_T\n#define _SIZE_T\n#include <stxmac/sdk/include/machine/_types.h>\n'
                      'typedef __darwin_size_t size_t;\n#endif',
                      without_linkage(files['include/stxmac/sdk/include/sys/_types/_size_t.h']))
        variant = emit.VARIANTS[0]
        self.assertEqual(fragments.reach_failures(graph, placed[variant], blocks[variant], ['a_sdk.h', 'b_clang.h'],
                                                  built.resource), [])
        files['include/a_sdk.h'] = fragments.wrapper_text('a_sdk.h', graphs, keep)
        self.assertIn('typedef __darwin_size_t size_t;', preprocessed(files, 'include/a_sdk.h'))
        # The negative control: without what clang's header declares, the clang-first order reaches
        # no size_t (the SDK's block is skipped there, as the compiler skips it).
        self.assertEqual(fragments.reach_failures(graph, placed[variant], blocks[variant], ['a_sdk.h', 'b_clang.h']),
                         ['function use_b in include/b_clang.h needs typedef size_t, which <b_clang.h> does not '
                          'declare before it'])

    def test_an_indirect_only_header_is_written_with_our_error_and_reached_through_its_includer(self):
        # F4: d/i.h stands in `#ifndef __D_INDIRECT__` / `#error`, d.h defines the macro first. Our
        # fragment writes the directive with our own message; d.h's fragment defines the macro at its
        # SDK line. The negative control: without that definition the reach fails.
        import fragments
        sources = {SDK + 'd.h': '#define __D_INDIRECT__\n#include <d/i.h>\nint d;\n',
                   SDK + 'd/i.h': '#ifndef __D_INDIRECT__\n#error "SDK text"\n#endif\nint i;\n'}
        inner = (SDK + 'd/i.h', [('blank',), ('blank',), ('blank',), ('code',)])
        outer = (SDK + 'd.h', [('define', '__D_INDIRECT__', ''), ('include', 'd/i.h', inner), ('code',)])
        graph = self.order_case({'d.h': outer}, ('/w/umbrella.h', [('include', 'd.h', outer)]), self.no_probe,
                                sources=sources, construct={(SDK + 'd.h', 3), (SDK + 'd/i.h', 4)})
        self.assertEqual(graph.indirect, {SDK + 'd/i.h': '__D_INDIRECT__'})
        self.assertIn((1, '__D_INDIRECT__'), graph.defined_at[SDK + 'd.h'])
        built = model.Model()
        built.add({'kind': 'FunctionDecl', 'name': 'use_i', 'type': {'qualType': 'void (void)'}}, SDK + 'd/i.h', 4)
        built.add({'kind': 'FunctionDecl', 'name': 'use_d', 'type': {'qualType': 'void (void)'}}, SDK + 'd.h', 3)
        graphs = {variant: graph for variant in emit.VARIANTS}
        blocks = emitted(built, {'use_i', 'use_d'})
        files, placed, keep = fragments.render(graphs, blocks)
        text = files['include/stxmac/sdk/include/d/i.h']
        self.assertIn('#ifndef __D_INDIRECT__\n#error "<include/d/i.h> is read only through <include/d.h>, which defines '
                      '__D_INDIRECT__ first"\n#endif', text)
        self.assertNotIn('SDK text', text)
        self.assertIn('#define __D_INDIRECT__', files['include/stxmac/sdk/include/d.h'])
        # stxlib#47: the marker the tree census reads, naming the fragment that includes this one and
        # the name it includes it by (proofs/b1/tools/census.py reads it through d.h).
        self.assertIn('\n// stxmac indirect-only: read through <stxmac/sdk/include/d.h>, which includes it as '
                      '<stxmac/sdk/include/d/i.h>\n', text)
        self.assertIn('#include <stxmac/sdk/include/d/i.h>', files['include/stxmac/sdk/include/d.h'])
        self.assertNotIn('indirect-only', files['include/stxmac/sdk/include/d.h'])
        variant = emit.VARIANTS[0]
        self.assertEqual(fragments.reach_failures(graph, placed[variant], blocks[variant], ['d.h']), [])
        graph.defined_at[SDK + 'd.h'] = []
        files, placed, keep = fragments.render(graphs, blocks)
        self.assertTrue(any('reaches it without __D_INDIRECT__' in failure for failure in
                            fragments.reach_failures(graph, placed[variant], blocks[variant], ['d.h'])))

    def test_a_need_selection_reads_what_clangs_header_declares_under_it(self):
        # F11d: `#define __need_size_t` then `#include <stddef.h>`: clang's header declares size_t
        # alone. The reach reads the selection's declarations; the negative control: a selection
        # whose declarations lack size_t leaves the use unreached.
        import fragments
        clang = '/toolchain/lib/clang/23/include/stddef.h'
        sources = {SDK + 'n.h': '#define __need_size_t\n#include <stddef.h>\nvoid use_n(size_t);\n', clang: ''}
        stddef = (clang, [('code',)])
        tree = (SDK + 'n.h', [('define', '__need_size_t', ''), ('include', 'stddef.h', stddef), ('code',)])
        graph = self.order_case({'n.h': tree}, ('/w/umbrella.h', [('include', 'n.h', tree)]), self.no_probe,
                                sources=sources, construct={(SDK + 'n.h', 3)})
        self.assertEqual(graph.selections, {(SDK + 'n.h', 2): frozenset({'__need_size_t'})})
        self.assertIn((1, '__need_size_t'), graph.defined_at[SDK + 'n.h'])
        built = model.Model()
        built.add({'kind': 'TypedefDecl', 'name': 'size_t', 'type': {'qualType': 'unsigned long'}}, clang, 1)
        # The SDK's own size_t elsewhere (sys/_types/_size_t.h), which n.h does not reach.
        built.add({'kind': 'TypedefDecl', 'name': 'size_t', 'type': {'qualType': 'unsigned long'}}, SDK + 'z.h', 1)
        built.add({'kind': 'FunctionDecl', 'name': 'use_n', 'type': {'qualType': 'void (size_t)'}}, SDK + 'n.h', 3)
        graphs = {variant: graph for variant in emit.VARIANTS}
        blocks = emitted(built, {'use_n'})
        files, placed, keep = fragments.render(graphs, blocks)
        self.assertIn('#define __need_size_t\n#include <stddef.h>', without_linkage(files['include/stxmac/sdk/include/n.h']))
        variant = emit.VARIANTS[0]
        need = frozenset({'__need_size_t'})
        self.assertEqual(fragments.reach_failures(graph, placed[variant], blocks[variant], ['n.h'],
                                                  {(clang, need): {('typedef', 'size_t')}}), [])
        self.assertTrue(fragments.reach_failures(graph, placed[variant], blocks[variant], ['n.h'],
                                                 {(clang, need): {('typedef', 'ptrdiff_t')}, clang: {('typedef', 'size_t')}}))

    def test_a_compound_directive_is_written_folded(self):
        # F4c: `#if defined(_B_H_) && defined(_C_H_) && __LP64__`: the configuration term folds to its
        # value, the two guards stay, and their holders define them. The negative control: a
        # directive on configuration and an undefined macro (Q6) only is fixed: no condition.
        sources = {SDK + 'a.h': ('int a;\n#if defined(_B_H_) && defined(_C_H_) && __LP64__\nint b;\n#endif\n'
                                 '#if __LP64__ || defined(NOWHERE)\nint c;\n#endif\n'),
                   SDK + 'b.h': '#ifndef _B_H_\n#define _B_H_\n#endif\n', SDK + 'c.h': '#ifndef _C_H_\n#define _C_H_\n#endif\n'}
        early = (SDK + 'b.h', [('define', '_B_H_', '')])
        late = (SDK + 'c.h', [('define', '_C_H_', '')])
        tree = lambda present: (SDK + 'a.h', [('code',), ('blank',), ('code',) if present else ('blank',),  # noqa: E731
                                              ('blank',), ('blank',), ('code',)])
        import conditions
        import fragments
        umbrella = ('/w/umbrella.h', [('include', 'b.h', early), ('include', 'c.h', late), ('include', 'a.h', tree(True))])
        graph = self.order_case({'a.h': tree(False), 'b.h': early, 'c.h': late}, umbrella, self.no_probe, sources=sources)
        self.assertEqual(len(graph.pending), 1)
        conditions.construct(graph, lambda file: sources.get(file, '').split('\n'), {'__LP64__'}, {'__LP64__': '1'}, (),
                             {(SDK + 'a.h', 3), (SDK + 'a.h', 6), (SDK + 'a.h', 1)},
                             [fragments.parse_listing(listing_text(umbrella))])
        condition = graph.conditions[(SDK + 'a.h', 'line', 3)]
        self.assertEqual(condition[0], 'if')
        self.assertEqual(condition[1], 'defined(_B_H_) && defined(_C_H_) && 1')
        self.assertNotIn((SDK + 'a.h', 'line', 6), graph.conditions)
        self.assertNotIn((SDK + 'a.h', 'line', 1), graph.conditions)
        self.assertEqual(graph.guards, {SDK + 'b.h': '_B_H_', SDK + 'c.h': '_C_H_'})
        self.assertEqual(graph.cases, [])

    def folded(self, sources: dict, trees: dict, umbrella: tuple, lines: set, values: Optional[dict] = None):
        """The graph of `trees` (each public header alone) after conditions.construct, with the
        umbrella's listing among the readings."""
        import conditions
        import fragments
        graph = self.order_case(trees, umbrella, self.no_probe, sources=sources)
        values = values or {}
        conditions.construct(graph, lambda file: sources.get(file, '').split('\n'), set(values), values, (), lines,
                             [fragments.parse_listing(listing_text(umbrella))])
        return graph

    def test_a_configuration_condition_on_sdk_values_folds_away(self):
        # F1: AvailabilityMacros.h's `MAC_OS_X_VERSION_MAX_ALLOWED >= MAC_OS_X_VERSION_10_7` and
        # os/log.h's `__OS_LOG_OS_FEATURES_AT_LEAST(10_13, ...)`: every term is defined, to one body,
        # before every reading enters the header. Evaluated per variant, never written. Written on
        # 5124e3f1 (which then failed the reach with "a value ... cannot evaluate").
        sources = {
            SDK + 'v.h': '#define VERSION_10_7 1070\n#define VERSION_MAX VERSION_ALLOWED\n#define VERSION_ALLOWED 150000\n'
                         '#define __MAC_10_13 101300\n#define AT_LEAST(m, i) (VERSION_MAX >= __MAC_##m)\n',
            SDK + 'a.h': '#include <v.h>\n#if VERSION_MAX >= VERSION_10_7\nint a;\n#endif\n#if AT_LEAST(10_13, 11_0)\n'
                         'int b;\n#endif\n#if !(VERSION_MAX > VERSION_ALLOWED)\nint c;\n#endif\n'}
        versions = (SDK + 'v.h', [('define', 'VERSION_10_7', '1070'), ('define', 'VERSION_MAX', 'VERSION_ALLOWED'),
                                  ('define', 'VERSION_ALLOWED', '150000'), ('define', '__MAC_10_13', '101300'),
                                  ('define', 'AT_LEAST(m, i)', '(VERSION_MAX >= __MAC_##m)')])
        tree = (SDK + 'a.h', [('include', 'v.h', versions), ('blank',), ('code',), ('blank',), ('blank',), ('code',),
                              ('blank',), ('blank',), ('code',)])
        lines = {(SDK + 'a.h', 3), (SDK + 'a.h', 6), (SDK + 'a.h', 9)}
        graph = self.folded(sources, {'a.h': tree}, ('/w/umbrella.h', [('include', 'a.h', tree)]), lines)
        self.assertEqual(graph.cases, [])
        self.assertEqual({key: value for key, value in graph.conditions.items() if key[0] == SDK + 'a.h'}, {})
        # The negative controls: a value macro another header defines in one order only is written
        # as the SDK writes it (gen22, ruled 2026-12-25), and its definition at its SDK line in our
        # form; under `defined` it stays, as the order decides it.
        graph = self.late_value('2')
        self.assertEqual(graph.conditions.get((SDK + 'a.h', 'line', 5)), ('ifdef', 'LATE_VALUE'))
        self.assertEqual(graph.conditions.get((SDK + 'a.h', 'line', 2)), ('if', 'LATE_VALUE > 1'))
        self.assertEqual(graph.cases, [])

    def late_value(self, body: str, condition: str = 'LATE_VALUE > 1', more: str = ''):
        sources = {SDK + 'a.h': '#if %s\nint a;\n#endif\n#ifdef LATE_VALUE\nint b;\n#endif\n' % condition,
                   SDK + 'l.h': '#define LATE_VALUE %s\n%s' % (body, more)}
        defines = [('define', 'LATE_VALUE', body)] + [('define',) + tuple(line[len('#define '):].split(' ', 1))
                                                       for line in more.split('\n') if line]
        late = (SDK + 'l.h', defines)
        alone = (SDK + 'a.h', [('blank',), ('blank',), ('blank',), ('blank',), ('blank',)])
        both = (SDK + 'a.h', [('blank',), ('code',), ('blank',), ('blank',), ('code',)])
        return self.folded(sources, {'a.h': alone, 'l.h': late},
                           ('/w/umbrella.h', [('include', 'l.h', late), ('include', 'a.h', both)]),
                           {(SDK + 'a.h', 2), (SDK + 'a.h', 5)})

    def test_a_value_read_differing_between_orders_is_written_with_every_definition_it_reads(self):
        # gen22: 516 folding faults (DEBUG_ASSERT_PRODUCTION_CODE, __WORDSIZE, CA_GNUC, ...). The
        # term stays as the SDK writes it; every definition of every macro it reads (LATE_VALUE's
        # body reads INNER) is written at its SDK line, in our form. The negative control: a
        # definition with no form of ours (a token the form cannot read) stays a folding fault.
        import fragments
        graph = self.late_value('(INNER + 1)', more='#define INNER 4\n')
        self.assertEqual(graph.cases, [])
        self.assertEqual(graph.conditions.get((SDK + 'a.h', 'line', 2)), ('if', 'LATE_VALUE > 1'))
        self.assertEqual(graph.value_read, {'LATE_VALUE', 'INNER'})
        self.assertEqual(sorted(graph.defined_at.get(SDK + 'l.h', [])), [(1, 'LATE_VALUE'), (2, 'INNER')])
        self.assertEqual(fragments.macro_text(graph, SDK + 'l.h', 1, 'LATE_VALUE'), '#define LATE_VALUE ( INNER + 1 )')
        self.assertEqual(fragments.macro_text(graph, SDK + 'l.h', 2, 'INNER'), '#define INNER 4')
        # A function-like term keeps its call as written, its argument included.
        graph = self.late_value('', condition='HAS(deprecated) && 1', more='#define HAS(x) __has_attribute(x)\n')
        self.assertEqual(graph.cases, [])
        self.assertNotIn('LATE_VALUE', graph.value_read)
        self.assertEqual(graph.conditions.get((SDK + 'a.h', 'line', 2)), ('if', 'HAS ( deprecated ) && 1'))
        self.assertEqual(fragments.macro_text(graph, SDK + 'l.h', 2, 'HAS'), '#define HAS(x) __has_attribute ( x )')
        # __has_ptrcheck: a compiler test's name that the SDK defines itself (cdefs.h's fallback) is
        # read as the SDK reads it (here our configuration's value), never "a compiler test this
        # generator does not read".
        graph = self.late_value('', condition='defined(__has_ptrcheck) && __has_ptrcheck',
                                more='#define __has_ptrcheck 0\n')
        self.assertFalse([case for case in graph.cases if 'folding fault' in case], graph.cases)
        graph = self.late_value('2', condition='LATE_VALUE')
        self.assertEqual(graph.conditions.get((SDK + 'a.h', 'line', 2)), ('if', 'LATE_VALUE'))
        graph = self.late_value('2 `')
        self.assertTrue(any('no form of ours' in case for case in graph.cases), graph.cases)

    def test_a_compiler_test_inside_a_wrapper_reads_the_callers_argument(self):
        # gen23: 88 faults "__has_attribute(attribute): the compiler gave no answer" from CGBase.h's
        # `#define __CG_HAS_COMPILER_ATTRIBUTE(attribute) __has_attribute(attribute)`, called as
        # `__CG_HAS_COMPILER_ATTRIBUTE(visibility)`: the test was read with the parameter's name.
        # The argument goes in first, through a wrapper of a wrapper too; the census probes the
        # tests so formed. The negative control: an unknown attribute folds to 0.
        import census
        source = ('#define HAS_ATTRIBUTE(attribute) __has_attribute(attribute)\n'
                  '#define HAS_EXTENSION(x) __has_extension(x)\n#define BOTH(a, e) (HAS_ATTRIBUTE(a) && HAS_EXTENSION(e))\n'
                  '#if BOTH(visibility, cxx_static_assert)\nint a;\n#endif\n'
                  '#if HAS_ATTRIBUTE(not_an_attribute)\nint b;\n#endif\n')
        sources = {SDK + 'w.h': source}
        bodies = {'HAS_ATTRIBUTE': {('(attribute)', '__has_attribute(attribute)')},
                  'HAS_EXTENSION': {('(x)', '__has_extension(x)')},
                  'BOTH': {('(a, e)', '(HAS_ATTRIBUTE(a) && HAS_EXTENSION(e))')}}
        self.assertEqual(census.wrapped_tests(['BOTH(visibility, cxx_static_assert)', 'HAS_ATTRIBUTE(not_an_attribute)'],
                                              bodies),
                         {'__has_attribute(visibility)', '__has_extension(cxx_static_assert)',
                          '__has_attribute(not_an_attribute)'})
        tree = (SDK + 'w.h', [('define', 'HAS_ATTRIBUTE(attribute)', '__has_attribute(attribute)'),
                              ('define', 'HAS_EXTENSION(x)', '__has_extension(x)'),
                              ('define', 'BOTH(a, e)', '(HAS_ATTRIBUTE(a) && HAS_EXTENSION(e))'),
                              ('blank',), ('code',), ('blank',), ('blank',), ('blank',)])
        values = {'__has_attribute(visibility)': '1', '__has_extension(cxx_static_assert)': '1',
                  '__has_attribute(not_an_attribute)': '0'}
        graph = self.folded(sources, {'w.h': tree}, ('/w/umbrella.h', [('include', 'w.h', tree)]),
                            {(SDK + 'w.h', 5), (SDK + 'w.h', 8)}, values)
        self.assertEqual(graph.cases, [])
        self.assertNotIn((SDK + 'w.h', 'line', 5), graph.conditions)
        self.assertNotIn((SDK + 'w.h', 'line', 8), graph.conditions)
        import conditions
        folder = conditions.Folder(graph, {SDK + 'w.h': census.HeaderText(SDK + 'w.h', source.split('\n'))},
                                   set(values), values)
        self.assertEqual(folder.fold('BOTH(visibility, cxx_static_assert)', 'if', SDK + 'w.h', 4), (True, True, set()))
        self.assertEqual(folder.fold('HAS_ATTRIBUTE(not_an_attribute)', 'if', SDK + 'w.h', 7), (True, False, set()))

    def test_a_definition_no_reading_takes_is_no_event(self):
        # gen22's holders: zconf.h's `#define MAXSEG_64K` under SYS16BIT and CFBase.h's
        # _CF_TYPED_ALLOC under CF_BUILDING_CF: no reading takes them, so `#ifdef MAXSEG_64K`
        # reads alike in every order and folds away. The negative control: a definition a reading
        # takes still decides the line.
        sources = {SDK + 'z.h': '#ifdef SYS16BIT\n#define MAXSEG_64K\n#endif\n#ifdef MAXSEG_64K\nint a;\n#endif\n'
                                '#define TAKEN 1\n#ifdef TAKEN\nint b;\n#endif\n'}
        tree = (SDK + 'z.h', [('blank',), ('blank',), ('blank',), ('blank',), ('blank',), ('blank',),
                              ('define', 'TAKEN', '1'), ('blank',), ('code',)])
        graph = self.folded(sources, {'z.h': tree}, ('/w/umbrella.h', [('include', 'z.h', tree)]),
                            {(SDK + 'z.h', 5), (SDK + 'z.h', 9)})
        self.assertEqual(graph.cases, [])
        self.assertNotIn((SDK + 'z.h', 'line', 5), graph.conditions)
        self.assertNotIn((SDK + 'z.h', 'line', 9), graph.conditions)

    def test_one_item_under_two_conditions_in_two_variants_merges_in_a_total_order(self):
        # Eight variants: C writes a line bare where C++ writes it under `#ifdef M` (their readings
        # fold it differently). The two items tie on line and rank and differ only in the condition,
        # None against a tuple: 47d38d2c's heap compared them and crashed. The order is total and the
        # same whatever order the items come in; condition_splits names the item.
        import fragments
        bare = (5, 'block', ('typedef', 't'), None)
        guarded = (5, 'block', ('typedef', 't'), ('ifdef', 'M'))
        first = (2, 'include', SDK + 'x.h', None)
        orders = set()
        for items in ([bare, guarded, first], [guarded, first, bare]):
            rank = {item: 0 for item in items}
            rank[first] = 0
            orders.add(tuple(fragments.merged_order(items, rank, [[first, bare], [first, guarded]])))
        self.assertEqual(orders, {(first, bare, guarded)})
        placed = {('arm64', 'c'): {SDK + 'a.h': [first, bare]}, ('arm64', 'plain'): {SDK + 'a.h': [first, guarded]}}
        self.assertEqual(fragments.condition_splits(placed),
                         ["block ('typedef', 't') at line 5 of include/a.h: #ifdef M in arm64 plain; bare in arm64 c"])
        # The negative control: one condition in every variant is no split.
        placed[('arm64', 'plain')][SDK + 'a.h'] = [first, bare]
        self.assertEqual(fragments.condition_splits(placed), [])

    def test_a_written_macro_holds_every_condition_that_names_it(self):
        # gen29: Foundation's `#if !defined(MIN)` stands over `#define __NSMIN_IMPL__`, a definition
        # not ours, and MIN (a FORMS form, written by its own block at its SDK sites) is defined
        # first in the umbrella (sys/param.h) and not when NSObjCRuntime.h is read alone. Its
        # condition names MIN, and our MIN block holds it. Negative control: a macro not written
        # by us that a condition names still needs a holder.
        import conditions
        import fragments
        param = (SDK + 'sys/param.h', [('blank',), ('define', '_SYS_PARAM_H_', ''), ('blank',), ('define', 'MIN', 'p'),
                                       ('blank',), ('blank',)])

        def runtime(macros):
            body = [('blank',)] * 3 if 'MIN' in macros else \
                [('blank',), ('define', '__NSMIN_IMPL__', 'q'), ('define', 'MIN', '__NSMIN_IMPL__')]
            return (SDK + 'NSObjCRuntime.h', body + [('blank',)])
        sources = {SDK + 'sys/param.h': '#ifndef _SYS_PARAM_H_\n#define _SYS_PARAM_H_\n#ifndef MIN\n#define MIN p\n'
                                        '#endif\n#endif',
                   SDK + 'NSObjCRuntime.h': '#if !defined(MIN)\n#define __NSMIN_IMPL__ q\n#define MIN __NSMIN_IMPL__\n#endif'}
        umbrella = fragments.parse_listing(listing_text(('/w/umbrella.h', [('include', 'sys/param.h', param),
                                                                           ('include', 'NSObjCRuntime.h', runtime({'MIN'}))])))
        files = {'include/stxmac/sdk/include/NSObjCRuntime.h': '#if !defined(MIN)\n#endif\n'}
        for written, failures in (({'MIN'}, []),
                                  (set(), ['condition on MIN: no fragment of ours defines it at its SDK site (arm64 objc)'])):
            graph = fragments.build_graph({'NSObjCRuntime.h': fragments.parse_listing(listing_text(runtime(set()))),
                                           'sys/param.h': fragments.parse_listing(listing_text(param))})
            conditions.construct(graph, lambda file: sources.get(file, '').split('\n'), set(), {}, written, set(),
                                 [umbrella])
            self.assertEqual(graph.conditions[(SDK + 'NSObjCRuntime.h', 'define', (2, '__NSMIN_IMPL__'))], ('ifndef', 'MIN'))
            self.assertEqual(graph.own, written)
            self.assertEqual(fragments.guard_failures(files, {emit.VARIANTS[0]: graph}), failures)

    def test_a_holder_defines_a_tested_macro_in_our_form(self):
        # A holder's definition at its SDK line: an integer value, the definition's tokens where
        # its body is not empty (NULL was written `#define NULL`, for the SDK's `__DARWIN_NULL`),
        # and the bare definition only where the SDK's is bare (the negative control: a guard).
        import fragments
        graph = fragments.Graph()
        graph.defines = {SDK + 'a.h': [(1, 'DONE', 'd1'), (2, 'CF_CONSUMED', 'd2'), (3, 'F', 'd3'),
                                       (4, 'NULL', 'd4'), (5, 'A_H_GUARD', 'd5'), (6, 'G', 'd6')]}
        graph.bodies = {'d1': ('', '(0x10)'), 'd2': ('', '__attribute__((cf_consumed))'), 'd3': ('(x)', '1'),
                        'd4': ('', '__DARWIN_NULL'), 'd5': ('', ''), 'd6': ('(x)', '')}
        self.assertEqual(fragments.macro_text(graph, SDK + 'a.h', 1, 'DONE'), '#define DONE 16')
        self.assertEqual(fragments.macro_text(graph, SDK + 'a.h', 2, 'CF_CONSUMED'),
                         '#define CF_CONSUMED __attribute__ ( ( cf_consumed ) )')
        self.assertEqual(fragments.macro_text(graph, SDK + 'a.h', 3, 'F'), '#define F(x) 1')
        self.assertEqual(fragments.macro_text(graph, SDK + 'a.h', 4, 'NULL'), '#define NULL __DARWIN_NULL')
        self.assertEqual(fragments.macro_text(graph, SDK + 'a.h', 5, 'A_H_GUARD'), '#define A_H_GUARD')
        self.assertEqual(fragments.macro_text(graph, SDK + 'a.h', 6, 'G'), '#define G(x)')
        # Read as a value where its definitions differ between orders (graph.value_read): even an
        # integer body is written as its tokens.
        graph.value_read = {'DONE'}
        self.assertEqual(fragments.macro_text(graph, SDK + 'a.h', 1, 'DONE'), '#define DONE ( 0x10 )')

    def test_no_macro_is_written_empty_where_the_sdks_body_is_not(self):
        # The class: an object-like macro whose SDK body is not empty, written `#define X` by any
        # path (a holder, or a block of ours), in any variant, is a generator fault. The negative
        # control: a guard, whose SDK body is empty, written bare, is none.
        import types
        import fragments
        graph = fragments.Graph()
        graph.defines = {SDK + 'n.h': [(3, 'NULL', 'd1'), (1, 'N_H', 'd2'), (5, 'VALUE', 'd3')]}
        graph.bodies = {'d1': ('', '__DARWIN_NULL'), 'd2': ('', ''), 'd3': ('', '( 7 )')}
        variant = emit.VARIANTS[0]
        placed = {variant: {SDK + 'n.h': [(1, 'define', 'N_H', None), (3, 'define', 'NULL', None),
                                          (5, 'macro-value', ('macro', 'VALUE'), None)]}}
        written = types.SimpleNamespace(site_texts={}, text='#define VALUE 7')
        self.assertEqual(fragments.empty_body_failures({variant: graph}, placed, {variant: {('macro', 'VALUE'): written}}),
                         [])
        dropped = types.SimpleNamespace(site_texts={}, text='#define VALUE')
        self.assertEqual(fragments.empty_body_failures({variant: graph}, placed, {variant: {('macro', 'VALUE'): dropped}}),
                         ["macro VALUE at line 5 of include/n.h: the SDK's body is not empty and ours is (%s %s)" % variant])

    def test_a_tested_macro_is_held_by_clangs_header_or_by_our_own_block(self):
        # gen22: `condition on NULL` (clang's stddef.h defines it) and `condition on nil` (a FORMS
        # null form beyond roots.txt, written by its own block): neither has a fragment of ours as
        # holder. The negative control: a tested macro an SDK header defines with no holder fails.
        import fragments
        graph = fragments.Graph()
        leaf = '/toolchain/lib/clang/23/include/__stddef_null.h'
        graph.defines = {SDK + 'MacTypes.h': [(5, 'LATER', 'd1')], leaf: [(3, 'NULL', 'd2')]}
        graph.conditions = {(SDK + 'MacTypes.h', 'line', 9): ('ifndef', 'NULL'),
                            (SDK + 'MacTypes.h', 'line', 10): ('ifndef', 'nil'),
                            (SDK + 'MacTypes.h', 'line', 11): ('if', 'HAS ( deprecated ) && LATER')}
        graph.resource_held = {'NULL'}
        graph.own = {'nil'}
        files = {'include/stxmac/sdk/include/MacTypes.h': '#ifndef NULL\n#ifndef nil\n#if HAS ( deprecated ) && LATER\n'}
        graphs = {emit.VARIANTS[0]: graph}
        # `deprecated` and HAS: no file defines them, so they read alike in every order.
        later = ['condition on LATER: no fragment of ours defines it at its SDK site (arm64 objc)']
        self.assertEqual(fragments.guard_failures(files, graphs), later)
        # gen23, one variant: NULL's definition is in __stddef_null.h, a leaf of clang's headers (no
        # key of graph.includes), and no holder was recorded for it. Its definition there holds it.
        graph.resource_held = set()
        self.assertEqual(fragments.guard_failures(files, graphs), later)
        # The negative control: NULL defined by an SDK header with no holder of ours fails.
        graph.defines[SDK + 'sys/_types/_null.h'] = graph.defines.pop(leaf)
        self.assertEqual(len(fragments.guard_failures(files, graphs)), 2)
        run_ = generate.Run.__new__(generate.Run)
        run_.tokens = {'NULL'}
        self.assertIn('nil', run_.written_macros())
        self.assertNotIn('nil', run_.tokens)

    def test_lines_follow_elided_locations(self):
        nodes = [{'id': '0x2', 'kind': 'TypedefDecl', 'name': 'a_t', 'type': {'qualType': 'int'},
                  'loc': {'file': SDK + 'a.h', 'line': 7}},
                 {'id': '0x3', 'kind': 'TypedefDecl', 'name': 'b_t', 'type': {'qualType': 'int'}, 'loc': {'col': 3}},
                 {'id': '0x4', 'kind': 'TypedefDecl', 'name': 'c_t', 'type': {'qualType': 'int'}, 'loc': {'line': 9}},
                 {'id': '0x5', 'kind': 'TypedefDecl', 'name': 'd_t', 'type': {'qualType': 'int'},
                  'loc': {'spellingLoc': {'file': SDK + 'm.h', 'line': 40}, 'expansionLoc': {'file': SDK + 'b.h', 'line': 2}}}]
        found = [(node['name'], file, line) for node, file, line in ast_stream.iter_located(dump(nodes), model.Model.wants)]
        self.assertEqual(found, [('a_t', SDK + 'a.h', 7), ('b_t', SDK + 'a.h', 7), ('c_t', SDK + 'a.h', 9),
                                 ('d_t', SDK + 'b.h', 2)])


class ScanTests(unittest.TestCase):
    def test_comments_and_literals_name_nothing(self):
        text = 'int a; // NSView\n/* NSWindow */ char *s = "NSButton"; id t = @"NSMenu"; char c = \'x\';\nNSApp;'
        names = set(scan.IDENTIFIER.findall(scan.strip_comments_and_strings(text)))
        self.assertTrue({'a', 'NSApp', 's', 't', 'c'} <= names)
        self.assertFalse({'NSView', 'NSWindow', 'NSButton', 'NSMenu'} & names)

    def test_an_include_directive_names_no_identifier(self):
        # `#include <__fwd/complex.h>` and `#include <__assert>` (libc++) put complex and __assert in
        # roots.txt, which Q9 then failed for want of a form. The negative control: a use stays.
        names = scan.identifiers('#include <__fwd/complex.h>\n#  include <__assert>\n#import <AppKit/AppKit.h>\n'
                                 'double _Complex z = I;\n')
        self.assertFalse({'complex', '__assert', '__fwd', 'AppKit', 'h'} & names)
        self.assertTrue({'double', '_Complex', 'z', 'I'} <= names)

    def test_another_platforms_file_is_not_facing_in_any_source(self):
        # compiler-rt's builtins/hexagon/*.S (setbit) and sanitizer_stoptheworld_linux_libcdep.cpp
        # (WIFSTOPPED), in a source whose every file faces. The negative control: a posix file faces.
        for path in ('compiler-rt/lib/builtins/hexagon/dfdiv.S', 'lib/sanitizer_stoptheworld_linux_libcdep.cpp',
                     'lib/sanitizer_platform_limits_netbsd.cpp'):
            self.assertTrue(scan.other_platform(path), path)
        for path in ('lib/sanitizer_platform_limits_posix.cpp', 'lib/sanitizer_mac.cpp', 'src/elfin.cpp'):
            self.assertFalse(scan.other_platform(path), path)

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

    def test_every_source_stxlib_compiles_is_scanned(self):
        # The class: a test, fuzz target, bench or tool STXlib's CMake compiles for macOS whose
        # directory is no scan root, so its system names never reach the generated declarations
        # (tests/stream_lock_tests.cpp's flockfile and funlockfile, macos-cross 2026-12-29).
        repository = HERE.parents[1]
        sources = json.loads((HERE / 'sources.json').read_text(encoding='utf-8'))
        stxlib = next(source for source in sources['sources'] if source['name'] == 'stxlib')
        scripts = [(repository / 'CMakeLists.txt').read_text(encoding='utf-8')]
        scripts += [path.read_text(encoding='utf-8') for path in sorted((repository / 'cmake').glob('*.cmake'))]
        self.assertEqual(scan.compiled_outside_roots(scripts, stxlib['roots'], stxlib.get('exclude', [])), [])
        # Negative controls: a directory no root reaches is named, through a variable too; a root
        # names a directory, not a prefix of a name; a comment compiles nothing; an excluded
        # directory is excluded on purpose.
        script = ('add_executable(a extra/one.cpp)\nadd_executable(b tests/${name}.cpp)\n'
                  'add_executable(c srcx/two.mm) # src/fine.cpp\n# extra/commented.cpp\n'
                  'add_library(d src/hosted/windows/w.cpp)\n')
        self.assertEqual(scan.compiled_outside_roots([script], ['src', 'tests/'], ['src/hosted/windows/']),
                         ['extra/one.cpp', 'srcx/two.mm'])
        self.assertEqual(scan.compiled_outside_roots([script], ['src'], []),
                         ['extra/one.cpp', 'srcx/two.mm', 'tests/${name}.cpp'])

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

    def test_a_strict_link_refuses_every_symbol_no_library_exports(self):
        # The class: an object's undefined symbol is defined by another input, allowed by -U, or
        # mapped by the table; anything else is named before the linker runs.
        undefined = {'_stat', '__dyld_get_image_slide', '___asan_hook', '_own_helper', '_malloc_zones',
                     '___dso_handle', 'section$start$__DATA$__sancov_guards'}
        defined = {'_own_helper'}
        command = ['clang', '-Wl,-U,___asan_hook', '-Xlinker', '-U', '-Xlinker', '___other', 'a.o']
        allowed = link_by_name.allowed_undefined(command)
        self.assertEqual(allowed, {'___asan_hook', '___other'})
        self.assertEqual(link_by_name.uncovered(self.TABLE, 'arm64', undefined, defined, allowed),
                         ['__dyld_get_image_slide', '_malloc_zones'])
        table = json.loads(json.dumps(self.TABLE))
        table['symbols']['arm64'].update({'__dyld_get_image_slide': '/usr/lib/libSystem.B.dylib',
                                          '_malloc_zones': '/usr/lib/libSystem.B.dylib'})
        self.assertEqual(link_by_name.uncovered(table, 'arm64', undefined, defined, allowed), [])
        # Negative control: without the -U the hook is refused too.
        self.assertEqual(link_by_name.uncovered(table, 'arm64', undefined, defined, set()), ['___asan_hook'])


class BindTableTests(unittest.TestCase):
    def test_every_bind_names_its_library_weak_imports_included(self):
        text = '\n'.join([
            'Bind table:',
            'segment      section          address     type       addend dylib            symbol',
            '__DATA_CONST __const          0x100005DE0 pointer         0 libSystem        _os_sync_wait_on_address (weak_import)',
            '__DATA_CONST __const          0x100008CC0 pointer         0 libSystem        _os_unfair_lock_lock',
            'Lazy bind table:',
            'segment  section            address     dylib            symbol',
            '__DATA   __la_symbol_ptr    0x100010000 AppKit           _NSApplicationMain',
        ])
        self.assertEqual(probes.parse_binds(text), {'_os_sync_wait_on_address': 'libSystem',
                                                    '_os_unfair_lock_lock': 'libSystem',
                                                    '_NSApplicationMain': 'AppKit'})
        # Negative control: the header lines bind nothing.
        self.assertEqual(probes.parse_binds('segment section address type addend dylib symbol'), {})


class SystemExportTests(unittest.TestCase):
    """The names libSystem's stub and its re-exported libraries' stubs list, and the roots they select."""
    STUBS = {
        '/usr/lib/libSystem.B.dylib': """--- !tapi-tbd
tbd-version:     4
targets:         [ x86_64-macos, arm64e-macos ]
install-name:    '/usr/lib/libSystem.B.dylib'
reexported-libraries:
  - targets:         [ x86_64-macos, arm64e-macos ]
    libraries:       [ '/usr/lib/system/libsystem_c.dylib',
                       '/usr/lib/system/libsystem_malloc.dylib' ]
exports:
  - targets:         [ x86_64-macos ]
    symbols:         [ 'R8289209$_close' ]
  - targets:         [ x86_64-macos, arm64e-macos ]
    symbols:         [ ___crashreporter_info__ ]
...
""",
        '/usr/lib/system/libsystem_c.dylib': """--- !tapi-tbd
tbd-version:     4
targets:         [ x86_64-macos, arm64e-macos ]
install-name:    '/usr/lib/system/libsystem_c.dylib'
exports:
  - targets:         [ arm64e-macos, x86_64-macos ]
    symbols:         [ _realpath, '_realpath$DARWIN_EXTSN', _tsearch,
                       _tdelete ]
  - targets:         [ x86_64-macos ]
    symbols:         [ '_realpath$UNIX2003' ]
reexports:
  - targets:         [ arm64e-macos ]
    symbols:         [ _arm_only ]
...
""",
        '/usr/lib/system/libsystem_malloc.dylib': """--- !tapi-tbd
tbd-version:     4
targets:         [ x86_64-macos, arm64e-macos ]
install-name:    '/usr/lib/system/libsystem_malloc.dylib'
exports:
  - targets:         [ x86_64-macos, arm64e-macos ]
    symbols:         [ _malloc_num_zones, _malloc_zones ]
    thread-local-symbols: [ _tls_thing ]
...
""",
    }

    def test_exports_follow_the_reexported_libraries_per_architecture(self):
        arm = probes.tbd_exports(self.STUBS.__getitem__, 'arm64')
        self.assertEqual(arm, {'___crashreporter_info__', '_realpath', '_realpath$DARWIN_EXTSN', '_tsearch',
                               '_tdelete', '_arm_only', '_malloc_num_zones', '_malloc_zones', '_tls_thing'})
        intel = probes.tbd_exports(self.STUBS.__getitem__, 'x86_64')
        self.assertIn('_realpath$UNIX2003', intel)
        self.assertIn('R8289209$_close', intel)
        self.assertNotIn('_arm_only', intel)

    def test_roots_libsystem_exports_enter_the_symbols_probe(self):
        exported = probes.tbd_exports(self.STUBS.__getitem__, 'arm64')
        # __munmap is a root no SDK header declares; realpath one a header spells with $DARWIN_EXTSN.
        tokens = {'realpath', 'tsearch', 'malloc_zones', 'malloc_num_zones', 'tls_thing', 'NSView', 'stxlib_own'}
        self.assertEqual(generate.exported_roots(tokens, exported),
                         ['_malloc_num_zones', '_malloc_zones', '_realpath', '_tls_thing', '_tsearch'])
        # Negative control: a root no stub lists is not asked for.
        self.assertEqual(generate.exported_roots({'stxlib_own', '__munmap'}, exported), [])

    def test_a_stub_of_another_install_name_is_not_read_as_the_library(self):
        stubs = dict(self.STUBS)
        stubs['/usr/lib/system/libsystem_malloc.dylib'] = stubs['/usr/lib/system/libsystem_malloc.dylib'].replace(
            "install-name:    '/usr/lib/system/libsystem_malloc.dylib'", "install-name:    '/usr/lib/other.dylib'")
        self.assertNotIn('_malloc_zones', probes.tbd_exports(stubs.__getitem__, 'arm64'))


if __name__ == '__main__':
    unittest.main()
