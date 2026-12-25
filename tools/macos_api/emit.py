"""Writes STXlib's macOS API declarations from the selected model and the observed facts.

Every line written here is ours: our declarations, our order and layout,
our comments. Inputs are the model's names and type spellings (model.py),
the facts the probes observed (probes.py) and our own rules below. Apple's
header text, macro bodies and inline function bodies are never read.

Each variant (architecture x language) yields a set of blocks keyed by the
declaration. Each block carries its sites: every SDK header and line that
declares it (model.Model.sites, and the macro listings for macros), so that
fragments.py writes it in the fragment of each header that declares it, in
the header's order, under a condition on the architecture (`__aarch64__`,
`__x86_64__`) and the language (`__OBJC__`, `__cplusplus`) where the
variants' texts differ. `merge` orders blocks by their dependencies alone.

The languages: `objc` (Objective-C++), `plain` (C++), `c` (C) and `objc-c`
(Objective-C), each on both architectures: eight variants.
"""

import re
from typing import Iterable, Optional

import model as model_module

LANGUAGES = ('objc', 'plain', 'c', 'objc-c')
VARIANTS = tuple((arch, language) for arch in ('arm64', 'x86_64') for language in LANGUAGES)
ARCH_CONDITION = {'arm64': 'defined(__aarch64__)', 'x86_64': 'defined(__x86_64__)'}
# The languages Objective-C is read in, and those C++ is.
OBJC_LANGUAGES = frozenset({'objc', 'objc-c'})
CXX_LANGUAGES = frozenset({'objc', 'plain'})
LANGUAGE_CONDITION = {'objc': 'defined(__OBJC__) && defined(__cplusplus)',
                      'plain': '!defined(__OBJC__) && defined(__cplusplus)',
                      'c': '!defined(__OBJC__) && !defined(__cplusplus)',
                      'objc-c': 'defined(__OBJC__) && !defined(__cplusplus)'}
# A set of languages one test names.
LANGUAGE_SETS = {frozenset(LANGUAGES): None,
                 OBJC_LANGUAGES: 'defined(__OBJC__)', frozenset({'plain', 'c'}): '!defined(__OBJC__)',
                 CXX_LANGUAGES: 'defined(__cplusplus)', frozenset({'c', 'objc-c'}): '!defined(__cplusplus)',
                 frozenset({'objc', 'plain', 'c'}): '!(defined(__OBJC__) && !defined(__cplusplus))',
                 frozenset({'objc', 'plain', 'objc-c'}): '(defined(__OBJC__) || defined(__cplusplus))',
                 frozenset({'objc', 'c', 'objc-c'}): '(defined(__OBJC__) || !defined(__cplusplus))',
                 frozenset({'plain', 'c', 'objc-c'}): '!(defined(__OBJC__) && defined(__cplusplus))'}
RANK = {'fwd-tag': 0, 'fwd-enum': 0, 'fwd-class': 0, 'fwd-protocol': 0, 'macro-value': 1, 'typedef': 2, 'enum': 2,
        'record': 2, 'function': 3, 'variable': 3, 'protocol': 4, 'class': 5, 'category': 6,
        'macro-symbol': 7, 'helper': 8, 'form': 8}
SUFFIX = {'int': '', 'unsigned int': 'u', 'long': 'l', 'unsigned long': 'ul', 'long long': 'll',
          'unsigned long long': 'ull'}
UNSIGNED_TYPES = {'unsigned int', 'unsigned long', 'unsigned long long', 'unsigned char', 'unsigned short',
                  'bool', '_Bool'}
# Declared by clang itself in Objective-C; a plain C or C++ unit takes the typedefs the SDK gives them.
OBJC_BUILTIN_TYPES = {'id', 'SEL', 'Class', 'instancetype'}
PROTOCOL_LIST = re.compile(r'<([^<>*]*)>')
FORBIDDEN_TEXT = ('/Applications/', '.sdk/', 'unnamed struct', 'unnamed union', 'unnamed enum',
                  '(anonymous', 'Xcode', 'Copyright')


# Kinds a header may repeat: a forward declaration, an extern function or variable, a typedef that
# defines no tag. A macro repeats only under an #ifndef guard (fragments.repeat_failures).
REPEATABLE = {'fwd-tag', 'fwd-enum', 'fwd-class', 'fwd-protocol', 'function', 'variable', 'typedef'}


class Block:
    def __init__(self, kind: str, name: str, text: str, deps: Iterable[tuple] = (), domain: str = 'system',
                 framework: str = '', sites: Iterable[tuple] = (), definition: bool = False) -> None:
        self.kind = kind
        self.name = name
        self.text = text
        self.deps = set(deps)
        self.domain = domain
        self.framework = framework
        # [(SDK file, line, signature)]: where the SDK declares it; the signature is what every
        # repeat must agree on.
        self.sites = list(sites)
        # A definition (a record, enum, class, protocol or category body, a typedef that defines its
        # tag, an inline or static definition) is written once.
        self.definition = definition
        # {(file, line): text}, {(file, line): deps}: a repeat the SDK spells otherwise there (zconf.h's
        # `typedef unsigned char Byte;` beside MacTypes.h's UInt8), under an exclusive condition.
        self.site_texts: dict = {}
        self.site_deps: dict = {}
        # {(file, line)}: a macro's sites that stand under its own #ifndef in our text too.
        self.site_guarded: set = set()

    @property
    def key(self) -> tuple:
        return (self.kind, self.name)


# --- spelling helpers ------------------------------------------------------------------------------
def split_top(text: str, separator: str = ',') -> list:
    parts, depth, current = [], 0, []
    for character in text:
        if character in '([<{':
            depth += 1
        elif character in ')]>}':
            depth -= 1
        if character == separator and depth == 0:
            parts.append(''.join(current).strip())
            current = []
        else:
            current.append(character)
    if ''.join(current).strip():
        parts.append(''.join(current).strip())
    return parts


def matching_paren(text: str, start: int) -> int:
    depth = 0
    for index in range(start, len(text)):
        if text[index] == '(':
            depth += 1
        elif text[index] == ')':
            depth -= 1
            if depth == 0:
                return index
    raise ValueError('unbalanced parentheses in %r' % text)


def declarator(spelling: str, name: str) -> str:
    """A declaration of `name` with the type `spelling`: `T name`, `T name[N]`, `R (*name)(P)`, or
    `__typeof__(T) name` for any other shape."""
    text = spelling.strip()
    if '(' not in text and '[' not in text:
        return text + name if text.endswith('*') else '%s %s' % (text, name)
    array = re.fullmatch(r'([^()\[\]]+?)\s*((?:\[\d*\])+)', text)
    if array:
        return '%s %s%s' % (array.group(1), name, array.group(2))
    pointer = re.fullmatch(r'([^()\[\]]+?)\s*\(([*^])\s*(const)?\s*\)\s*(\([^()]*(?:\([^()]*\)[^()]*)*\))\s*(.*)', text)
    if pointer and '(' not in pointer.group(5):
        qualifier = 'const ' if pointer.group(3) else ''
        tail = (' ' + pointer.group(5)) if pointer.group(5) else ''
        return '%s (%s%s%s)%s%s' % (pointer.group(1).strip(), pointer.group(2), qualifier, name,
                                    pointer.group(4), tail)
    return '__typeof__(%s) %s' % (text, name)


def function_declarator(spelling: str, name: str) -> str:
    """`R name(P) attributes` for a function type `R (P) attributes` whose return type is plain;
    `__typeof__(T) name` otherwise. An empty list is `(void)`, so C reads it as C++ does."""
    text = spelling.strip()
    open_index = text.find('(')
    if open_index > 0:
        close_index = matching_paren(text, open_index)
        result = text[:open_index].rstrip()
        rest = text[close_index + 1:].strip()
        if '[' not in result and (not rest or rest.startswith('__attribute__')):
            parameters = text[open_index + 1:close_index].strip() or 'void'
            separator = '' if result.endswith('*') else ' '
            tail = (' ' + rest) if rest else ''
            return '%s%s%s(%s)%s' % (result, separator, name, parameters, tail)
    return '__typeof__(%s) %s' % (text.replace('()', '(void)'), name)


def int_literal(value: int, canonical: str = 'int') -> str:
    """An integer literal of the canonical type (or the narrowest that holds the value), usable in
    `#if`."""
    canonical = canonical.strip()
    suffix = SUFFIX.get(canonical)
    if suffix is None:
        if canonical in UNSIGNED_TYPES:
            suffix = 'u'
        else:
            suffix = ''
    if value < 0:
        if value == -(1 << 63):
            return '(-9223372036854775807ll - 1)'
        if value == -(1 << 31) and suffix == '':
            return '(-2147483647 - 1)'
        magnitude = -value
        if suffix == '' and magnitude > (1 << 31):
            suffix = 'll'
        return '(-%d%s)' % (magnitude, suffix)
    if suffix == '' and value > 0x7fffffff:
        suffix = 'u' if value <= 0xffffffff else ('ll' if value <= 0x7fffffffffffffff else 'ull')
    elif suffix == 'u' and value > 0xffffffff:
        suffix = 'ull'
    if value > 0xffff:
        return '0x%x%s' % (value, suffix)
    return '%d%s' % (value, suffix)


def float_literal(bits_hex: str, canonical: str) -> str:
    import struct
    value = struct.unpack('<d', bytes.fromhex(bits_hex)[::-1])[0]
    single = canonical.strip() == 'float'
    if value != value:
        return '__builtin_nanf("")' if single else '__builtin_nan("")'
    if value in (float('inf'), float('-inf')):
        text = '__builtin_inff()' if single else '__builtin_inf()'
        return text if value > 0 else '(-%s)' % text
    literal = float.hex(value)
    return '(%s%s)' % (literal, 'f' if single else '')


def string_literal(data: bytes) -> str:
    out = []
    for byte in data.rstrip(b'\0'):
        if byte in (0x22, 0x5c):
            out.append('\\' + chr(byte))
        elif 0x20 <= byte < 0x7f and byte != 0x3f:
            out.append(chr(byte))
        else:
            out.append('\\%03o' % byte)
    return '"%s"' % ''.join(out)


def objc_type(spelling: str) -> str:
    """A type as written in a method's parentheses."""
    return spelling.strip()


# --- dependencies -------------------------------------------------------------------------------------
class Resolver:
    """Maps the names a type spelling uses to the keys of the blocks that declare them."""

    def __init__(self, model: model_module.Model, selection: model_module.Selection) -> None:
        self.model = model
        self.selection = selection
        self.inline_typedefs = {}  # record or enum key -> typedef name that defines it inline
        for name in sorted(selection.typedefs):
            if not model_module.defines_tag(model, name):
                continue
            tag_id = model.typedefs[name]['tag_id']
            if tag_id in model.records_by_id and not model.records_by_id[tag_id].name:
                self.inline_typedefs[('record', tag_id)] = name
            elif tag_id in model.enums_by_id and not model.enums_by_id[tag_id]['name']:
                enum = model.enums_by_id[tag_id]
                if enum['enumerators']:
                    self.inline_typedefs[('enum', 'enum@' + enum['enumerators'][0])] = name

    def key_of(self, key: tuple) -> tuple:
        name = self.inline_typedefs.get(key)
        return ('typedef', name) if name else key

    def enum_key(self, name: str) -> tuple:
        """What a use of an enum needs: its opaque declaration where the SDK makes one (a fixed
        underlying type completes it: NS_ENUM's `typedef enum X : T X;`), else its definition."""
        key = self.key_of(('enum', name))
        enum = self.model.enums.get(name)
        if key[0] == 'enum' and enum and enum['fixed'] and self.model.sites_of('fwd-enum', name):
            return ('fwd-enum', name)
        return key

    def objc_builtins(self, spelling: str) -> set:
        """The typedefs a plain C or C++ unit needs for id, SEL and Class."""
        words = set(model_module.IDENTIFIER.findall(spelling)) & OBJC_BUILTIN_TYPES
        return {('typedef', name) for name in words & self.selection.typedefs}

    def declared(self, spelling: str) -> set:
        """Keys a declaration using this type needs declared before it (typedefs and enums)."""
        tags, names = model_module.type_references(spelling)
        keys = self.objc_builtins(spelling)
        for name in names:
            if name in self.selection.typedefs:
                keys.add(('typedef', name))
            elif name in self.selection.enums:
                keys.add(self.enum_key(name))
        for tag, name in tags:
            if tag == 'enum' and name in self.selection.enums:
                keys.add(self.enum_key(name))
        # Classes and protocols are forward-declared; the dependency puts the forward declaration
        # first and in the same header. A name in a protocol list (`id<NSAccessibilityElement>`,
        # `NSObject<NSCopying> *`: angle brackets that hold no pointer, unlike a generic's type
        # arguments) names a protocol, even where a class has the same name.
        qualified = set()
        for match in PROTOCOL_LIST.finditer(spelling):
            qualified |= set(model_module.IDENTIFIER.findall(match.group(1)))
        outside = model_module.type_references(PROTOCOL_LIST.sub(' ', spelling))[1]
        for name in names:
            protocol = name in self.selection.protocols or name in self.selection.forward_protocols
            if name in qualified and protocol:
                keys.add(('fwd-protocol', name))
            if name in qualified and protocol and name not in outside:
                continue
            if name in self.selection.classes or name in self.selection.forward_classes:
                keys.add(('fwd-class', name))
            elif protocol:
                keys.add(('fwd-protocol', name))
        return keys

    def complete(self, spelling: str, seen: Optional[set] = None) -> set:
        """Keys a value of this type needs complete: `declared` plus the record its base is, through
        typedefs."""
        keys = self.declared(spelling)
        if not model_module.base_needs_complete(spelling):
            return keys
        seen = seen if seen is not None else set()
        tags, names = model_module.base_names(spelling)
        for tag, name in tags:
            record_key = '%s %s' % (tag, name)
            # Only a definition completes a type; a tag no header defines is named, never completed.
            if record_key in self.selection.records and self.model.records[record_key].complete:
                keys.add(('record', record_key))
        for name in names:
            if name in self.selection.typedefs and name not in seen:
                seen.add(name)
                typedef = self.model.typedefs[name]
                if self.inline_typedefs.get(('record', typedef['tag_id'])) == name:
                    continue
                keys |= self.complete(typedef['type'], seen)
        return keys


# --- blocks of one variant --------------------------------------------------------------------------
class Emitter:
    def __init__(self, model: model_module.Model, selection: model_module.Selection, facts: dict,
                 arch: str, language: str, helpers: dict, forms: dict, macro_sites: Optional[dict] = None) -> None:
        self.model = model
        self.selection = selection
        self.facts = facts
        self.arch = arch
        self.language = language
        self.helpers = helpers
        self.forms = forms
        # {macro name: [(file, line, body hash)]} from the macro listings (fragments.Graph).
        self.macro_sites = macro_sites or {}
        # With listings, a macro no header of this variant defines is not this variant's.
        self.sited_macros = macro_sites is not None
        self.resolver = Resolver(model, selection)
        self.blocks: dict[tuple, Block] = {}
        self.gaps: list[str] = []

    def add(self, block: Block, sites: Optional[list] = None, definition: bool = False) -> None:
        block.deps.discard(block.key)
        if sites is not None:
            block.sites = list(sites)
        block.definition = block.definition or definition
        self.blocks[block.key] = block

    def sites(self, kind: str, key: str) -> list:
        return self.model.sites_of(kind, key)

    def value(self, key: str):
        return self.facts['values'].get(key)

    # Records ------------------------------------------------------------------------------------
    def record_body(self, record: model_module.Record, indent: str) -> list:
        lines = []
        # Tags this record's member list defines are written at file scope (C's rule); C++ names
        # them through the record too, as the SDK's C++ does (kinfo_proc::eproc). An anonymous
        # member holds no type in C++, so its tags are named at the record that holds it.
        if record.name or record.enclosing is None:
            for nested in scoped_tags(record):
                lines.extend(nested_alias_lines(nested, indent))
        for field in record.fields:
            if 'nested_named' in field:
                continue
            if 'record' in field:
                inner = field['record']
                body = self.record_body(inner, indent + '    ')
                name = '' if field.get('anonymous_member') else ' ' + field['name']
                lines.append('%s%s {' % (indent, inner.tag))
                lines.extend(body)
                lines.append('%s}%s;' % (indent, name))
                continue
            if field['bits'] is not None:
                if field['name']:
                    lines.append('%s%s : %d;' % (indent, declarator(field['type'], field['name']), field['bits']))
                else:
                    lines.append('%s%s : %d;' % (indent, field['type'], field['bits']))
                continue
            lines.append('%s%s;' % (indent, declarator(field['type'], field['name'])))
        return lines

    def record_text(self, record: model_module.Record, typedef_name: str = '') -> str:
        size_key = ('struct ' if record.tag == 'struct' else 'union ') + record.name if record.name else typedef_name
        align = self.value('align:' + size_key)
        head = record.tag
        if 'ObjCBoxableAttr' in record.attributes:
            head += ' STXMAC_BOXABLE'
        if typedef_name:
            head = 'typedef ' + head
        else:
            head += ' ' + record.name
        tail = ''
        if 'PackedAttr' in record.attributes:
            tail += ' __attribute__((packed))'
        if 'AlignedAttr' in record.attributes and align is not None:
            tail += ' __attribute__((aligned(%d)))' % align[1]
        if record.bases:
            head += '\n#ifdef __cplusplus\n    : %s\n#endif\n   ' % ', '.join('public ' + base.split()[-1] for base in record.bases)
        lines = [head + ' {'] + self.record_body(record, '    ') + ['}%s%s;' % (tail, ' ' + typedef_name if typedef_name else '')]
        if 'AlignMac68kAttr' in record.attributes:
            lines = ['#pragma options align=mac68k'] + lines + ['#pragma options align=reset']
        elif 'MaxFieldAlignmentAttr' in record.attributes and align is not None:
            lines = ['#pragma pack(push, %d)' % align[1]] + lines + ['#pragma pack(pop)']
        return '\n'.join(lines)

    def record_deps(self, record: model_module.Record) -> set:
        deps = set()
        for spelling, complete in record.references():
            deps |= self.resolver.complete(spelling) if complete else self.resolver.declared(spelling)
        return deps

    # Enums --------------------------------------------------------------------------------------
    def enumerator_lines(self, enum: dict) -> list:
        canonical = self.facts['canonical'].get(enum['fixed'] or '', enum['fixed'] or 'int')
        lines = []
        for name in enum['enumerators']:
            value = self.value('enum:' + name)
            if value is None:
                self.gaps.append('enumerator %s: no value observed' % name)
                continue
            lines.append('    %s = %s,' % (name, int_literal(value[1], canonical)))
        return lines

    def enum_text(self, enum: dict, typedef_name: str = '') -> str:
        fixed = (' : ' + enum['fixed']) if enum['fixed'] else ''
        lines = self.enumerator_lines(enum)
        if typedef_name:
            return '\n'.join(['typedef enum%s {' % fixed] + lines + ['} %s;' % typedef_name])
        name = (' ' + enum['name']) if enum['name'] else ''
        keyword = 'enum class' if enum['scoped'] else 'enum'
        return '\n'.join(['%s%s%s {' % (keyword, name, fixed)] + lines + ['};'])

    # Building -------------------------------------------------------------------------------------
    def build(self) -> None:
        model = self.model
        selection = self.selection
        domain = lambda path: model_module.domain_of(path)  # noqa: E731
        framework = lambda path: model_module.framework_of(path)  # noqa: E731
        for key in sorted(selection.records):
            record = model.records[key]
            # Where the SDK names the tag before (or without) its definition: `struct stat;`.
            if record.name and self.sites('fwd-tag', key):
                self.add(Block('fwd-tag', key, '%s %s;' % (record.tag, record.name), (), domain(record.file),
                               framework(record.file)), self.sites('fwd-tag', key))
        for name in sorted(selection.typedefs):
            if self.language in OBJC_LANGUAGES and name in OBJC_BUILTIN_TYPES:
                continue
            typedef = model.typedefs[name]
            tag_id = typedef['tag_id']
            definition = True
            if ('record', tag_id) in self.resolver.inline_typedefs and self.resolver.inline_typedefs[('record', tag_id)] == name:
                record = model.records_by_id[tag_id]
                text = self.record_text(record, name)
                deps = self.record_deps(record)
            elif tag_id in model.enums_by_id and self.resolver.inline_typedefs.get(
                    ('enum', 'enum@' + (model.enums_by_id[tag_id]['enumerators'] or [''])[0])) == name:
                enum = model.enums_by_id[tag_id]
                text = self.enum_text(enum, name)
                deps = self.resolver.declared(enum['fixed'] or '')
            else:
                definition = False
                text = 'typedef %s;' % declarator(typedef['type'], name)
                deps = self.resolver.declared(typedef['type'])
                tags, _ = model_module.type_references(typedef['type'])
                for tag, tag_name in tags:
                    if tag == 'enum' and tag_name in selection.enums:
                        deps.add(self.resolver.enum_key(tag_name))
            block = Block('typedef', name, text, deps, domain(typedef['file']), framework(typedef['file']))
            self.add(block, self.sites('typedef', name), definition)
            if not definition:
                for site in block.sites:
                    if site[2] and site[2] != typedef['type']:
                        block.site_texts[(site[0], site[1])] = 'typedef %s;' % declarator(site[2], name)
                        block.site_deps[(site[0], site[1])] = self.resolver.declared(site[2])
        for key in sorted(selection.records):
            record = model.records[key]
            if not record.name or not record.complete:
                # A tag no header defines (struct os_log_s): C and C++ declare it where a declaration
                # names it, so only the SDK's own `struct X;` lines are written (fwd-tag).
                continue
            self.add(Block('record', key, self.record_text(record), self.record_deps(record),
                           domain(record.file), framework(record.file)), self.sites('record', key), True)
        for key in sorted(selection.enums):
            if ('enum', key) in self.resolver.inline_typedefs:
                continue
            enum = model.enums[key]
            if enum['fixed'] and enum['name'] and self.sites('fwd-enum', key):
                self.add(Block('fwd-enum', key, 'enum %s : %s;' % (enum['name'], enum['fixed']),
                               self.resolver.declared(enum['fixed']), domain(enum['file']), framework(enum['file'])),
                         self.sites('fwd-enum', key))
            self.add(Block('enum', key, self.enum_text(enum), self.resolver.declared(enum['fixed'] or ''),
                           domain(enum['file']), framework(enum['file'])), self.sites('enum', key), True)
        for name in sorted(selection.functions):
            self.function_block(name)
        for name in sorted(selection.variables):
            self.variable_block(name)
        if self.language in OBJC_LANGUAGES:
            self.objc_blocks()
        for name, classification in sorted(self.facts['macros'].items()):
            self.macro_block(name, classification)
        for name, form in sorted(self.forms.items()):
            if self.sited_macros and name not in self.macro_sites:
                continue
            self.add(Block('form', name, form['text'], form.get('deps', ()), form.get('domain', 'system')),
                     self.macro_sites.get(name, []), True)

    def symbol_suffix(self, name: str) -> tuple[str, str]:
        """(asm label, weak attribute) of a C name on this architecture."""
        spelling = self.facts['spellings'].get(name)
        label = ''
        if spelling is not None and spelling != '_' + name:
            label = ' __asm__("%s")' % spelling
        weak = ' __attribute__((weak_import))' if spelling in self.facts['weak'] else ''
        return label, weak

    def function_block(self, name: str) -> None:
        function = self.model.functions[name]
        deps = self.resolver.declared(function['type'])
        if function['inline']:
            spelling = '_' + name
            if spelling in self.facts['exported']:
                text = 'extern %s;' % function_declarator(function['type'], name)
            elif name in self.helpers:
                helper = self.helpers[name]
                if self.language not in helper.get('languages', LANGUAGES):
                    return
                text = helper_text(name, function['type'], helper)
                deps |= {('typedef', item) for item in helper.get('needs', ()) if item in self.selection.typedefs}
                deps |= set(helper.get('deps', ()))
            else:
                self.gaps.append('inline function %s: not exported and no helper' % name)
                return
            helper = spelling not in self.facts['exported']
            self.add(Block('helper' if helper else 'function', name, text, deps,
                           model_module.domain_of(function['file']), model_module.framework_of(function['file'])),
                     self.sites('function', name), helper)
            return
        label, weak = self.symbol_suffix(name)
        attributes = ''.join(' __attribute__((%s))' % item for item in function['attributes'])
        text = 'extern %s%s%s%s;' % (function_declarator(function['type'], name), attributes, label, weak)
        self.add(Block('function', name, text, deps, model_module.domain_of(function['file']),
                       model_module.framework_of(function['file'])), self.sites('function', name))

    def variable_block(self, name: str) -> None:
        variable = self.model.variables[name]
        # An extern variable may be of an incomplete type (extern struct os_log_s _os_log_default); a
        # constant with a value needs its type complete.
        deps = self.resolver.complete(variable['type']) if variable['storage'] == 'static' else \
            self.resolver.declared(variable['type'])
        if variable['storage'] == 'static':
            value = self.value('static:' + name)
            if value is None:
                self.gaps.append('static constant %s: no value observed' % name)
                return
            canonical = self.facts['canonical'].get(variable['type'], variable['type'])
            if value[0] == 'int':
                literal = int_literal(value[1], canonical.replace('const ', ''))
            elif value[0] == 'float':
                literal = float_literal(value[1], canonical.replace('const ', ''))
            else:
                self.gaps.append('static constant %s: neither integer nor floating' % name)
                return
            spelling = variable['type'] if variable['type'].startswith('const') else 'const ' + variable['type']
            text = 'static %s = %s;' % (declarator(spelling, name), literal)
        else:
            label, weak = self.symbol_suffix(name)
            text = 'extern %s%s%s;' % (declarator(variable['type'], name), label, weak)
        self.add(Block('variable', name, text, deps, model_module.domain_of(variable['file']),
                       model_module.framework_of(variable['file'])), self.sites('variable', name),
                 variable['storage'] == 'static')

    # Objective-C ----------------------------------------------------------------------------------
    def member_lines(self, members: list, type_parameters: Iterable[str]) -> tuple[list, set]:
        lines, deps = [], set()
        for member in sorted(members, key=member_sort_key):
            if 'selector' in member:
                lines.append(method_text(member))
                deps |= self.signature_deps([member['returns']] + [p['type'] for p in member['parameters']],
                                            type_parameters)
            else:
                lines.append(property_text(member))
                deps |= self.signature_deps([member['type']], type_parameters)
        return lines, deps

    def signature_deps(self, spellings: list, type_parameters: Iterable[str]) -> set:
        deps = set()
        for spelling in spellings:
            deps |= self.resolver.complete(spelling)
        return deps

    def objc_blocks(self) -> None:
        model = self.model
        selection = self.selection
        for name in sorted(selection.forward_classes | selection.classes):
            entry = model.classes.get(name, {'file': '', 'type_parameters': []})
            deps = set()
            for item in entry['type_parameters']:
                deps |= self.resolver.declared(item['bound'])
            # At each `@class` of the SDK's; a class only named, not written, at its definition's too.
            sites = self.sites('fwd-class', name) + ([] if name in selection.classes else self.sites('class', name))
            if sites:
                self.add(Block('fwd-class', name, '@class %s%s;' % (name, type_parameter_text(entry['type_parameters'])),
                               deps, model_module.domain_of(entry['file']),
                               model_module.framework_of(entry['file'])), sites)
        for name in sorted(selection.forward_protocols | selection.protocols):
            entry = model.protocols.get(name, {'file': ''})
            sites = self.sites('fwd-protocol', name) + ([] if name in selection.protocols else self.sites('protocol', name))
            if sites:
                self.add(Block('fwd-protocol', name, '@protocol %s;' % name, (), model_module.domain_of(entry['file']),
                               model_module.framework_of(entry['file'])), sites)
        for name in sorted(selection.protocols):
            entry = model.protocols[name]
            adopted = [item for item in entry['protocols'] if item in selection.protocols]
            members, deps = self.member_lines(selection.members.get(('protocol', name), []), ())
            head = '@protocol %s' % name + (' <%s>' % ', '.join(adopted) if adopted else '')
            text = '\n'.join([head, '@optional'] + members + ['@end'])
            deps |= {('protocol', item) for item in adopted}
            deps.discard(('fwd-protocol', name))  # its members may name it: it is declared by now
            self.add(Block('protocol', name, text, deps, model_module.domain_of(entry['file']),
                           model_module.framework_of(entry['file'])), self.sites('protocol', name), True)
        for name in sorted(selection.classes - {'Protocol'}):
            entry = model.classes[name]
            parameters = [item['name'] for item in entry['type_parameters']]
            members, deps = self.member_lines(selection.members.get(('class', name), []), parameters)
            adopted = [item for item in entry['protocols'] if item in selection.protocols]
            head = '@interface %s%s' % (name, type_parameter_text(entry['type_parameters']))
            if entry['super']:
                head += ' : ' + entry['super']
                deps.add(('class', entry['super']))
            if adopted:
                head += ' <%s>' % ', '.join(adopted)
            deps |= {('protocol', item) for item in adopted}
            if entry['ivars']:
                head += ' {\n%s\n}' % '\n'.join('    %s;' % declarator(spelling, item) for item, spelling in entry['ivars'])
            prefix = []
            if not entry['super']:
                prefix.append('__attribute__((objc_root_class))')
            if ('_OBJC_CLASS_$_' + name) in self.facts['weak']:
                prefix.append('__attribute__((weak_import))')
            text = '\n'.join(prefix + [head] + members + ['@end'])
            deps.discard(('fwd-class', name))  # its methods may name it: it is declared by now
            self.add(Block('class', name, text, deps, model_module.domain_of(entry['file']),
                           model_module.framework_of(entry['file'])), self.sites('class', name), True)
        # One category of ours per category of the SDK's, in its header at its line: a later category of
        # a header may use what the header declares between the two.
        for index in sorted(selection.categories):
            category = model.categories[index]
            if category['class'] not in selection.classes:
                continue
            chosen = dedupe_members(selection.members.get(('category', index), []))
            protocols = [item for item in category['protocols'] if item in selection.protocols]
            if not chosen and not protocols:
                continue
            owner = model.classes[category['class']]
            members, deps = self.member_lines(chosen, [item['name'] for item in owner['type_parameters']])
            parameters = ', '.join(item['name'] for item in owner['type_parameters'])
            label = category['name'] or 'Extension%d' % category.get('line', 0)
            head = '@interface %s%s (Stxmac%s)' % (category['class'], '<%s>' % parameters if parameters else '', label)
            if protocols:
                head += ' <%s>' % ', '.join(protocols)
            deps |= {('protocol', item) for item in protocols} | {('class', category['class'])}
            key = '%s@%s:%d' % (category['class'], model_module.header_name(category['file']), category.get('line', 0))
            self.add(Block('category', key, '\n'.join([head] + members + ['@end']), deps,
                           model_module.domain_of(category['file']), model_module.framework_of(category['file'])),
                     [(category['file'], category.get('line', 0), '', category.get('order', 0))], True)

    # Macros -----------------------------------------------------------------------------------------
    def macro_block(self, name: str, classification: dict) -> None:
        if self.sited_macros and name not in self.macro_sites:
            return
        before = set(self.blocks)
        self.macro_block_text(name, classification)
        for key in set(self.blocks) - before:
            self.blocks[key].sites = list(self.macro_sites.get(name, []))

    def macro_block_text(self, name: str, classification: dict) -> None:
        kind = classification['kind']
        domain = classification.get('domain', 'system')
        value = self.value('macro:' + name)
        if kind == 'int' and value is not None and value[0] == 'int':
            text = '#define %s %s' % (name, int_literal(value[1], classification.get('canonical', 'int')))
            self.add(Block('macro-value', name, text, (), domain))
        elif kind == 'enum' and value is not None and value[0] == 'int':
            text = '#define %s ((%s)%s)' % (name, classification['type'], int_literal(value[1]))
            self.add(Block('macro-symbol', name, text, {('typedef', classification['type'])}, domain))
        elif kind == 'float' and value is not None and value[0] == 'float':
            text = '#define %s %s' % (name, float_literal(value[1], classification.get('canonical', 'double')))
            self.add(Block('macro-value', name, text, (), domain))
        elif kind == 'string' and value is not None and value[0] == 'string':
            self.add(Block('macro-value', name, '#define %s %s' % (name, string_literal(value[1])), (), domain))
        elif kind == 'null':
            # A null pointer constant (Run.prove_constants): the cast of 0, with the type's ARC and
            # nullability qualifiers in Objective-C, without them elsewhere.
            spelling = classification['type']
            if self.language in OBJC_LANGUAGES:
                text = '#define %s ((%s)0l)' % (name, spelling)
            else:
                text = '#define %s ((%s)0)' % (name, ' '.join(re.sub(
                    r'\b(__strong|__weak|__autoreleasing|__unsafe_unretained|_Nonnull|_Nullable|_Null_unspecified|'
                    r'__kindof)\b', ' ', spelling).split()))
            self.add(Block('macro-value', name, text, self.resolver.declared(spelling), domain))
        elif kind == 'pointer' and value is not None and value[0] == 'pointer':
            spelling = classification['type']
            if value[2]:
                symbol = value[2]
                offset = (' + %d' % value[3]) if value[3] else ''
                text = '#define %s ((%s)((const char *)&%s%s))' % (name, spelling, symbol, offset) if offset else \
                    '#define %s ((%s)&%s)' % (name, spelling, symbol)
                self.add(Block('macro-symbol', name, text, {('variable', symbol)}, domain))
            else:
                magnitude = value[1] if value[1] < (1 << 63) else value[1] - (1 << 64)
                self.add(Block('macro-value', name, '#define %s ((%s)%s)' % (name, spelling, int_literal(magnitude, 'long')),
                               (), domain))
        elif kind == 'object' and value is not None and value[0] == 'pointer' and value[2] and not value[3] \
                and '<' not in (classification.get('object_type') or classification['type']):
            # A typedef name only: a protocol-qualified spelling names no type in C++.
            spelling = classification.get('object_type') or classification['type']
            self.add(Block('macro-symbol', name, object_macro_text(name, spelling, value[2], self.language),
                           {('variable', value[2]), ('typedef', spelling)}, domain))
        elif kind == 'alias':
            symbol = classification['symbol']
            self.add(Block('macro-symbol', name, '#define %s %s' % (name, symbol), {('variable', symbol)}, domain))
        elif kind == 'call-lvalue':
            function = classification['function']
            self.add(Block('macro-symbol', name, '#define %s (*%s())' % (name, function), {('function', function)},
                           domain))
        elif kind == 'member':
            self.add(Block('macro-symbol', name, '#define %s %s' % (name, classification['path']),
                           {('record', classification['record'])}, domain))
        else:
            self.gaps.append('macro %s: %s' % (name, kind))


def scoped_tags(record: model_module.Record) -> list:
    """The named tags C++ scopes to `record`: those its member list defines, and those its
    anonymous members' lists define (cxx_record_name in generate.py names them the same way)."""
    found = []
    for field in record.fields:
        if 'nested_named' in field:
            found.append(field['nested_named'])
        elif 'record' in field and not field['record'].name:
            found.extend(scoped_tags(field['record']))
    return found


def nested_alias_lines(nested: model_module.Record, indent: str) -> list:
    """C++'s member name of a tag defined in a record's member list, which our headers define at
    file scope: `typedef ::eproc eproc;`, for C++ only."""
    return ['#ifdef __cplusplus', '%stypedef ::%s %s;' % (indent, nested.name, nested.name), '#endif']


def object_macro_text(name: str, spelling: str, symbol: str, language: str) -> str:
    """An exported Objective-C object's macro: its address as the object type, bridged in
    Objective-C (where the type is an object pointer), a plain cast in C and C++."""
    cast = '(__bridge %s)(void *)' % spelling if language in OBJC_LANGUAGES else '(%s)' % spelling
    return '#define %s (%s&%s)' % (name, cast, symbol)


def member_sort_key(member: dict) -> tuple:
    if 'selector' in member:
        return (1, member['selector'], not member['instance'])
    return (0, member['name'], 'class' in member['flags'])


def dedupe_members(members: list) -> list:
    seen, result = set(), []
    for member in members:
        key = ('m', member['selector'], member['instance']) if 'selector' in member else ('p', member['name'])
        if key not in seen:
            seen.add(key)
            result.append(member)
    return result


def method_text(method: dict) -> str:
    sign = '-' if method['instance'] else '+'
    pieces = method['selector'].split(':')
    text = '%s (%s)' % (sign, objc_type(method['returns']))
    if not method['parameters']:
        text += pieces[0]
    else:
        parts = []
        for index, parameter in enumerate(method['parameters']):
            attributes = ''.join(' __attribute__((%s)) ' % item for item in parameter['attributes'])
            parts.append('%s:(%s)%sarg%d' % (pieces[index], objc_type(parameter['type']), attributes, index))
        text += ' '.join(parts)
    if method['variadic']:
        text += ', ...'
    for attribute in method['attributes']:
        text += ' __attribute__((%s))' % attribute
    return text + ';'


def property_text(prop: dict) -> str:
    flags = list(prop['flags'])
    if prop['getter'] and prop['getter'] != prop['name']:
        flags.append('getter=' + prop['getter'])
    if prop['setter'] and prop['setter'].rstrip(':') != 'set' + prop['name'][:1].upper() + prop['name'][1:]:
        flags.append('setter=' + prop['setter'])
    attributes = ' (%s)' % ', '.join(flags) if flags else ''
    return '@property%s %s;' % (attributes, declarator(prop['type'], prop['name']))


def type_parameter_text(parameters: list) -> str:
    if not parameters:
        return ''
    parts = []
    for item in parameters:
        variance = {'covariant': '__covariant ', 'contravariant': '__contravariant '}.get(item['variance'], '')
        bound = '' if item['bound'] in ('id', '') else ' : ' + item['bound']
        parts.append(variance + item['name'] + bound)
    return '<%s>' % ', '.join(parts)


def helper_text(name: str, spelling: str, helper: dict) -> str:
    """Our inline definition of an SDK inline function that no library exports: the signature from
    the model, the body from our helper table."""
    open_index = spelling.find('(')
    close_index = matching_paren(spelling, open_index)
    result = spelling[:open_index].strip()
    parameters = split_top(spelling[open_index + 1:close_index])
    if parameters == ['void']:
        parameters = []
    names = ['stxmac_a%d' % index for index in range(len(parameters))]
    declared = ', '.join(declarator(item, names[index]) for index, item in enumerate(parameters)) or 'void'
    body = helper['body'].format(*names, result=result)
    guard_open, guard_close = '', ''
    if helper.get('condition'):
        guard_open, guard_close = '#if %s\n' % helper['condition'], '\n#endif'
    return '%sstatic inline %s %s(%s) {\n    %s\n}%s' % (guard_open, result, name, declared, body, guard_close)


# --- merging the variants -------------------------------------------------------------------------------
def language_condition(languages: Iterable[str]) -> Optional[str]:
    """The test that holds in exactly these languages (None: in every one)."""
    languages = frozenset(languages)
    if languages in LANGUAGE_SETS:
        return LANGUAGE_SETS[languages]
    if len(languages) == 1:
        return LANGUAGE_CONDITION[next(iter(languages))]
    return ' || '.join('(%s)' % LANGUAGE_CONDITION[language] for language in LANGUAGES if language in languages)


def condition_for(variants: set) -> Optional[str]:
    """The test that holds in exactly these variants: a language test, an architecture test, or
    per architecture both."""
    variants = set(variants)
    if variants == set(VARIANTS):
        return None
    by_arch = {arch: frozenset(language for other, language in variants if other == arch)
               for arch in ARCH_CONDITION if any(other == arch for other, _ in variants)}
    if len(by_arch) == len(ARCH_CONDITION) and len(set(by_arch.values())) == 1:
        return language_condition(next(iter(by_arch.values())))
    terms = []
    for arch, languages in by_arch.items():
        language = language_condition(languages)
        if language is None:
            terms.append(ARCH_CONDITION[arch])
        else:
            terms.append('%s && %s' % (ARCH_CONDITION[arch], '(%s)' % language if ' || ' in language else language))
    return terms[0] if len(terms) == 1 else ' || '.join('(%s)' % term for term in terms)


def topological(blocks: dict) -> list:
    """Keys in dependency order; ties by rank, then key. Dependencies on keys no variant emits are
    ignored (they are names the compiler provides)."""
    pending = {key: {dep for dep in block.deps if dep in blocks and dep != key} for key, block in blocks.items()}
    users: dict[tuple, set] = {key: set() for key in blocks}
    for key, deps in pending.items():
        for dep in deps:
            users[dep].add(key)
    import heapq
    ready = [(RANK.get(key[0], 9), key) for key, deps in pending.items() if not deps]
    heapq.heapify(ready)
    order = []
    while ready:
        _, key = heapq.heappop(ready)
        order.append(key)
        for user in sorted(users[key]):
            pending[user].discard(key)
            if not pending[user]:
                heapq.heappush(ready, (RANK.get(user[0], 9), user))
    if len(order) != len(blocks):
        cycle = sorted(key for key, deps in pending.items() if deps)
        raise ValueError('dependency cycle among: %s' % ', '.join('%s %s' % item for item in cycle[:20]))
    return order


def promote_domains(blocks: dict) -> None:
    """A system block that needs a frameworks block moves to frameworks (to a fixed point)."""
    changed = True
    while changed:
        changed = False
        for block in blocks.values():
            if block.domain == 'system':
                for dep in block.deps:
                    if dep in blocks and blocks[dep].domain == 'frameworks':
                        block.domain = 'frameworks'
                        changed = True
                        break


def merge(variant_blocks: dict) -> dict:
    """{domain: [text chunks]} from {variant: {key: Block}}."""
    union: dict[tuple, Block] = {}
    for variant in VARIANTS:
        for key, block in variant_blocks.get(variant, {}).items():
            if key in union:
                union[key].deps |= block.deps
                if block.domain == 'frameworks':
                    union[key].domain = 'frameworks'
            else:
                union[key] = Block(block.kind, block.name, '', block.deps, block.domain, block.framework)
    promote_domains(union)
    order = topological(union)
    out: dict[str, list] = {'system': [], 'frameworks': []}
    for key in order:
        texts: dict[str, set] = {}
        for variant in VARIANTS:
            block = variant_blocks.get(variant, {}).get(key)
            if block is not None:
                texts.setdefault(block.text, set()).add(variant)
        chunk = []
        groups = sorted(texts.items(), key=lambda item: min(VARIANTS.index(variant) for variant in item[1]))
        if len(groups) == 1 and condition_for(groups[0][1]) is None:
            chunk.append(groups[0][0])
        else:
            for index, (text, variants) in enumerate(groups):
                keyword = '#if' if index == 0 else '#elif'
                chunk.append('%s %s\n%s' % (keyword, condition_for(variants), text))
            chunk.append('#endif')
        out[union[key].domain].append('\n'.join(chunk))
    return out


def check_text(text: str) -> None:
    for forbidden in FORBIDDEN_TEXT:
        if forbidden in text:
            raise ValueError('generated text holds %r' % forbidden)
