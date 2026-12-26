"""The declaration model the generator builds from one AST dump, and the selection of what to emit.

One Model per variant (architecture x language: Objective-C++ or C++). Its
contents are facts the compiler observed in the SDK: names, kinds, type
spellings (the qualType strings, which name types, never header text),
enumerator names, record fields, Objective-C classes, protocols, selectors,
property attributes and the semantic attributes ARC needs. Values, sizes
and offsets are not taken from the dump; probes.py observes them.

Names a declaration's type refers to are found by tokenizing its type
spelling (type_references); `select` takes the closure of the roots under
that relation.
"""

import re
from typing import Iterable, Optional

import ast_stream

IDENTIFIER = re.compile(r'[A-Za-z_][A-Za-z0-9_]*')
NULLABILITY = re.compile(r'\s*\b(_Nonnull|_Nullable_result|_Nullable|_Null_unspecified)\b')
# An SDK attribute macro clang leaves in a spelling (API_AVAILABLE(macos(10.10)), NS_RETURNS_INNER_POINTER):
# upper-case words joined by underscores, which no type of the SDK's is named. Those that change code
# are read from their attribute nodes.
ATTRIBUTE_MACRO = re.compile(r'\b[A-Z][A-Z0-9]*(?:_[A-Z0-9]+)+\b(?:\((?:[^()]|\([^()]*\))*\))?\s*')
ATTRIBUTE = re.compile(r'__attribute__\(\((?:[^()]|\([^()]*\))*\)\)')
TAG = re.compile(r'\b(struct|union|enum)\s+([A-Za-z_][A-Za-z0-9_]*)')
# Words in a type spelling that are not names of declarations.
TYPE_WORDS = {
    'const', 'volatile', 'restrict', '__restrict', 'unsigned', 'signed', 'int', 'char', 'short', 'long',
    'float', 'double', 'void', 'bool', '_Bool', '__int128', '__int128_t', '__uint128_t', 'struct', 'union',
    'enum', 'class', 'id', 'SEL', 'Class', 'instancetype', '__kindof', '__unsafe_unretained', '__strong',
    '__weak', '__autoreleasing', '_Complex', '_Atomic', 'typeof', '__typeof__', '__typeof', '__attribute__',
    'wchar_t', 'char8_t', 'char16_t', 'char32_t', '_Float16', '__fp16', '__bf16', 'auto', 'decltype',
    'noexcept', 'throw', 'unnamed', 'anonymous', 'at', 'protocol', 'nullptr_t', 'std',
}
# Attribute nodes of a method or parameter that change code generation under ARC, and how ours
# spells each (clang's attribute names: compiler facts).
METHOD_ATTRIBUTES = {
    'ObjCReturnsInnerPointerAttr': 'objc_returns_inner_pointer',
    'NSReturnsRetainedAttr': 'ns_returns_retained',
    'NSReturnsNotRetainedAttr': 'ns_returns_not_retained',
    'NSReturnsAutoreleasedAttr': 'ns_returns_autoreleased',
    'NSConsumesSelfAttr': 'ns_consumes_self',
    'ObjCMethodFamilyAttr': None,
}
PARAMETER_ATTRIBUTES = {'NSConsumedAttr': 'ns_consumed', 'CFConsumedAttr': 'cf_consumed'}
FUNCTION_ATTRIBUTES = {'CFReturnsRetainedAttr': 'cf_returns_retained',
                       'CFReturnsNotRetainedAttr': 'cf_returns_not_retained',
                       'NSReturnsRetainedAttr': 'ns_returns_retained'}
# AlignMac68kAttr: `#pragma options align=mac68k` (CarbonCore's MachineExceptions.h, F12).
RECORD_ATTRIBUTES = {'PackedAttr', 'MaxFieldAlignmentAttr', 'AlignedAttr', 'ObjCBoxableAttr', 'AlignMac68kAttr'}
PROPERTY_FLAGS = ('class', 'readonly', 'readwrite', 'assign', 'retain', 'copy', 'strong', 'weak',
                  'unsafe_unretained', 'nonatomic', 'atomic')
OBJC_KINDS = {'ObjCInterfaceDecl', 'ObjCCategoryDecl', 'ObjCProtocolDecl'}
C_KINDS = {'TypedefDecl', 'RecordDecl', 'CXXRecordDecl', 'EnumDecl', 'FunctionDecl', 'VarDecl'}


def fuller(entry: dict, methods: list, properties: list, type_parameters: list) -> bool:
    """Whether a declaration carries more than the one kept. clang writes the superclass and protocols
    of a defined class on every `@class` of it too, so only the members tell the definition."""
    kept = entry['methods'] + entry['properties'] + entry.get('type_parameters', [])
    return len(methods) + len(properties) + len(type_parameters) > len(kept)


def end_line(node: dict, file: str, line: int) -> int:
    """The line a container's range ends at in its own file (its start line when the end is
    elsewhere)."""
    end_file, end = ast_stream.range_end(node, (file, line))
    return end if end_file == file and end >= line else line


def holds_members(node: dict) -> bool:
    """Whether an Objective-C container node is the definition: it holds members (a forward
    declaration holds at most its type parameters)."""
    return any(child.get('kind') != 'ObjCTypeParamDecl' for child in node.get('inner', []))


def clean_type(spelling: str) -> str:
    """A type spelling without nullability qualifiers (they change no code; dropping them keeps the
    headers free of nullability-completeness rules)."""
    text = ATTRIBUTE_MACRO.sub('', NULLABILITY.sub('', spelling))
    # x86_64's va_list as a parameter: C has no name for the array's element.
    text = re.sub(r'(?:struct )?__va_list_tag \*', 'va_list', text)
    text = re.sub(r'\s+', ' ', text).strip()
    return text.replace(' *', ' *').replace('( ', '(').replace(' )', ')')


def type_references(spelling: str) -> tuple[set, set]:
    """(tags, names) a type spelling refers to: tags as (keyword, name) pairs, names as plain
    identifiers (typedefs, classes, protocols, type parameters)."""
    text = ATTRIBUTE.sub(' ', spelling)
    tags = set()
    for match in TAG.finditer(text):
        tags.add((match.group(1), match.group(2)))
    text = TAG.sub(' ', text)
    names = set()
    for match in IDENTIFIER.finditer(text):
        word = match.group(0)
        if word not in TYPE_WORDS and not word.isdigit():
            names.add(word)
    return tags, names


def is_unnamed(spelling: str) -> bool:
    return '(unnamed' in spelling or '(anonymous' in spelling


def base_needs_complete(spelling: str) -> bool:
    """Whether a value of this type needs its base type complete: true for a plain value or an
    array, false for a pointer, block pointer, reference or function type."""
    text = clean_type(ATTRIBUTE.sub(' ', spelling))
    depth = 0
    for character in text:
        if character in '([':
            if character == '(' and depth == 0:
                return False  # a function type or a declarator group: (*), (^)
            depth += 1
        elif character in ')]':
            depth -= 1
        elif depth == 0 and character in '*^&':
            return False
    return True


def base_names(spelling: str) -> tuple[set, set]:
    """The references of a type's base (the specifiers before any declarator)."""
    text = ATTRIBUTE.sub(' ', spelling)
    cut = len(text)
    for index, character in enumerate(text):
        if character in '*^&([':
            cut = index
            break
    return type_references(text[:cut])


def attribute_kinds(node: dict) -> set:
    kinds = set()
    for child in node.get('inner', []):
        kind = child.get('kind', '')
        if kind.endswith('Attr'):
            kinds.add(kind)
    return kinds


# Headers under usr/include that only the frameworks include (CoreFoundation's CFBase.h reaches
# MacTypes.h). Their names (Point, Rect, Size, Style) stay out of the C library's headers, as
# they do with the SDK.
FRAMEWORK_LEVEL_HEADERS = ('/usr/include/MacTypes.h', '/usr/include/ConditionalMacros.h')


def domain_of(path: str) -> str:
    """'resource' (clang's own headers: the compiler supplies them), 'frameworks' or 'system'."""
    if '/lib/clang/' in path:
        return 'resource'
    if '.framework/' in path or path.endswith(FRAMEWORK_LEVEL_HEADERS):
        return 'frameworks'
    return 'system'


def header_name(path: str) -> str:
    """A header's name relative to the SDK, as our fragments are named: `include/<path>` for
    usr/include, `frameworks/<innermost framework>/<path>` under that framework's Headers; '' for
    any other file (clang's own headers, the probes' units)."""
    if domain_of(path) == 'resource':
        return ''
    if '/usr/include/' in path:
        return 'include/' + path.split('/usr/include/', 1)[1]
    found = list(re.finditer(r'/([A-Za-z0-9_+-]+)\.framework/(?:Versions/[^/]+/)?(?:Headers|PrivateHeaders)/', path))
    if found:
        return 'frameworks/%s/%s' % (found[-1].group(1), path[found[-1].end():])
    return ''


def framework_of(path: str) -> str:
    """The outermost framework a header belongs to ('' outside frameworks)."""
    match = re.search(r'/([A-Za-z0-9_]+)\.framework/', path)
    return match.group(1) if match else ''


class Record:
    def __init__(self, node: dict, file: str) -> None:
        self.id = node.get('id', '')
        self.tag = node.get('tagUsed', 'struct')
        if self.tag == 'class':
            self.tag = 'struct'
        self.name = node.get('name', '')
        self.file = file
        # The record whose member list defines this one (None at file scope): C++ names a
        # nested tag through it (kinfo_proc::eproc), C at file scope (struct eproc).
        self.enclosing: Optional['Record'] = None
        self.complete = bool(node.get('completeDefinition'))
        self.attributes = attribute_kinds(node) & RECORD_ATTRIBUTES
        # A C++ unit's libdispatch types derive from dispatch_object_s, which is what converts them.
        self.bases = ['%s %s' % (self.tag, clean_type(base['type']['qualType']).split()[-1])
                      for base in node.get('bases', [])]
        self.fields: list[dict] = []
        pending: Optional[Record] = None
        for child in node.get('inner', []):
            kind = child.get('kind', '')
            if kind in ('RecordDecl', 'CXXRecordDecl') and not child.get('isImplicit'):
                if not child.get('completeDefinition'):
                    # A first mention (`struct stat *fts_statp;`): lexically here, but a reference.
                    # C gives the tag file scope and so does C++ (the enclosing namespace), so it is
                    # no nested tag; only a definition in the member list is one.
                    continue
                nested = Record(child, file)
                nested.enclosing = self
                if nested.name:
                    # A named record declared inside another is a file-scope tag in C.
                    self.fields.append({'nested_named': nested})
                    pending = None
                else:
                    pending = nested
                continue
            if kind != 'FieldDecl':
                continue
            spelling = clean_type(child.get('type', {}).get('qualType', ''))
            field = {'name': child.get('name', ''), 'type': spelling, 'bits': bitfield_width(child)}
            if pending is not None and is_unnamed(spelling):
                field['record'] = pending
                field['anonymous_member'] = not field['name'] or bool(child.get('isImplicit'))
                pending = None
            self.fields.append(field)

    def nested_definitions(self) -> list:
        """The named records defined inside this one's member list, at any depth, anonymous members'
        included. In C each such tag has file scope (struct eproc inside struct kinfo_proc), so the
        model holds each as a record of its own and the emitter writes it at the top level."""
        found = []
        for field in self.fields:
            if 'nested_named' in field:
                found.append(field['nested_named'])
                found.extend(field['nested_named'].nested_definitions())
            elif 'record' in field:
                found.extend(field['record'].nested_definitions())
        return found

    def references(self) -> list[tuple[str, bool]]:
        """(type spelling, needs complete) for every field, nested records included."""
        result: list[tuple[str, bool]] = [(base, True) for base in self.bases]
        for field in self.fields:
            if 'nested_named' in field:
                result.extend(field['nested_named'].references())
            elif 'record' in field:
                result.extend(field['record'].references())
            else:
                result.append((field['type'], base_needs_complete(field['type'])))
        return result

    def key(self) -> tuple[str, str]:
        return ('record', '%s %s' % (self.tag, self.name) if self.name else self.id)


def bitfield_width(field: dict) -> Optional[int]:
    if not field.get('isBitfield'):
        return None
    for child in field.get('inner', []):
        if 'value' in child:
            return int(child['value'])
        for grandchild in child.get('inner', []):
            if 'value' in grandchild:
                return int(grandchild['value'])
    raise ValueError('bit-field %s without a width' % field.get('name'))


# Type nodes that name the same type as their one inner node: sugar, qualifiers, parentheses,
# attributes and typedef chains. A pointer, array, function or any other type is a new type.
SAME_TYPE_NODES = {'ElaboratedType', 'QualType', 'TypedefType', 'ParenType', 'AttributedType',
                   'MacroQualifiedType', 'BTFTagAttributedType', 'UsingType', 'TypeOfType', 'TypeOfExprType'}


def record_id_of(node: dict) -> str:
    """The id of the record or enum a typedef's type is, once sugar, qualifiers and typedef
    chains are stripped (for typedefs of unnamed tags); '' when the type is another: a pointer to
    the record, an array of it, or a function whose parameters name it (vm_range_recorder_t)."""
    children = [child for child in node.get('inner', []) if isinstance(child, dict) and child.get('kind', '').endswith('Type')]
    while children:
        child = children[0]
        declaration = child.get('decl')
        if child.get('kind') in ('RecordType', 'EnumType') and isinstance(declaration, dict) and \
                declaration.get('kind') in ('RecordDecl', 'CXXRecordDecl', 'EnumDecl'):
            return declaration.get('id', '')
        if child.get('kind') not in SAME_TYPE_NODES:
            return ''
        children = [item for item in child.get('inner', []) if isinstance(item, dict)]
    return ''


def method_of(node: dict) -> dict:
    parameters = []
    for child in node.get('inner', []):
        if child.get('kind') == 'ParmVarDecl':
            parameters.append({'type': clean_type(child.get('type', {}).get('qualType', '')),
                               'attributes': sorted(PARAMETER_ATTRIBUTES[kind] for kind in attribute_kinds(child)
                                                    if kind in PARAMETER_ATTRIBUTES)})
    attributes = sorted(METHOD_ATTRIBUTES[kind] for kind in attribute_kinds(node)
                        if METHOD_ATTRIBUTES.get(kind))
    return {'selector': node.get('name', ''), 'instance': bool(node.get('instance', True)),
            'returns': clean_type(node.get('returnType', {}).get('qualType', 'id')),
            'parameters': parameters, 'variadic': bool(node.get('variadic')), 'attributes': attributes}


def property_of(node: dict) -> dict:
    flags = [flag for flag in PROPERTY_FLAGS if node.get(flag)]
    getter = (node.get('getter') or {}).get('name', '')
    setter = (node.get('setter') or {}).get('name', '')
    return {'name': node.get('name', ''), 'type': clean_type(node.get('type', {}).get('qualType', '')),
            'flags': flags, 'getter': getter, 'setter': setter}


def members_of(node: dict) -> tuple[list, list, list]:
    methods, properties, type_parameters = [], [], []
    for child in node.get('inner', []):
        kind = child.get('kind', '')
        if kind == 'ObjCMethodDecl' and not child.get('isImplicit'):
            methods.append(method_of(child))
        elif kind == 'ObjCPropertyDecl':
            properties.append(property_of(child))
        elif kind == 'ObjCTypeParamDecl':
            type_parameters.append({'name': child.get('name', ''), 'variance': child.get('variance', ''),
                                    'bound': clean_type(child.get('type', {}).get('qualType', 'id'))})
    return methods, properties, type_parameters


def rename_type_parameters(methods: list, properties: list, names: dict) -> None:
    """A category may name the class's type parameters its own way (NSDictionary<K, V>); its members
    are spelled with the class's names."""
    def renamed(spelling: str) -> str:
        return IDENTIFIER.sub(lambda match: names.get(match.group(0), match.group(0)), spelling)
    for method in methods:
        method['returns'] = renamed(method['returns'])
        for parameter in method['parameters']:
            parameter['type'] = renamed(parameter['type'])
    for item in properties:
        item['type'] = renamed(item['type'])


def reference_names(items: Optional[list]) -> list[str]:
    return [item.get('name', '') for item in items or [] if item.get('name')]


class Model:
    """Every declaration of one dump that the generator may emit."""

    def __init__(self) -> None:
        self.typedefs: dict[str, dict] = {}
        self.records: dict[str, Record] = {}     # 'struct stat' / id of an unnamed record
        self.records_by_id: dict[str, Record] = {}
        self.enums: dict[str, dict] = {}         # name, or 'enum@<first enumerator>' when unnamed
        self.enums_by_id: dict[str, dict] = {}
        self.enumerators: dict[str, str] = {}    # enumerator -> enum key
        self.functions: dict[str, dict] = {}
        self.variables: dict[str, dict] = {}
        self.classes: dict[str, dict] = {}
        self.categories: list[dict] = []
        self.protocols: dict[str, dict] = {}
        # Every place the SDK declares a name: {(kind, key): [(file, line, signature, order)]}.
        # Kinds: typedef, record (a definition), fwd-tag (`struct X;`, or a tag a declaration names
        # first), enum, fwd-enum (`enum X : T;`, complete with its type fixed), function, variable.
        # The signature is what each repeat must agree on (the
        # type spelling; '' for a forward declaration); the order is the node's in the dump, which
        # orders one line's declarations (a macro's expansion). fragments.py writes a name in each
        # header that declares it. Objective-C containers: objc_nodes and sites_of.
        self.sites: dict[tuple, list] = {}
        # {('class' | 'protocol', name): [(file, line, order)]}: every node of the container.
        self.objc_nodes: dict[tuple, list] = {}
        self.order = 0
        # {file of clang's: {block key}}: what clang's own headers declare (add_resource).
        self.resource: dict[str, set] = {}

    def site(self, kind: str, key: str, file: str, line: int, signature: str = '') -> None:
        entries = self.sites.setdefault((kind, key), [])
        if not any(entry[:3] == (file, line, signature) for entry in entries):
            entries.append((file, line, signature, self.order))

    def sites_of(self, kind: str, key: str) -> list:
        """The sites of a block kind. A class's (a protocol's) definition is the node the model keeps,
        the one with the members; every other node of it is a forward declaration, whatever clang
        writes on it (it writes the definition's superclass and protocols on each `@class`)."""
        container = {'class': 'class', 'fwd-class': 'class', 'protocol': 'protocol', 'fwd-protocol': 'protocol'}.get(kind)
        if container is None:
            return list(self.sites.get((kind, key), []))
        entry = (self.classes if container == 'class' else self.protocols).get(key)
        definition = None
        if entry is not None and (entry['defined'] or entry.get('body')):
            definition = (entry['file'], entry.get('line', 0), entry.get('order', 0))
        if kind == container:
            # At its @end: its members may use what its body declares (a typedef between the
            # @interface and the @end is a file-scope declaration).
            return [(definition[0], entry.get('end_line', definition[1]), '', definition[2])] if definition else []
        sites = [(file, line, '', order) for file, line, order in self.objc_nodes.get((container, key), [])
                 if (file, line, order) != definition]
        if definition and entry.get('end_line', definition[1]) != definition[1]:
            # The @interface line declares the name; what its body declares may name it.
            sites.append((definition[0], definition[1], '', definition[2]))
        return sites

    def add_resource(self, node: dict, file: str) -> None:
        """What one of clang's headers declares: never written by us (our compiler supplies the
        header), but declared wherever the SDK includes it (`size_t` through <stddef.h>)."""
        kind, name = node.get('kind', ''), node.get('name', '')
        keys = self.resource.setdefault(file, set())
        if kind == 'TypedefDecl' and name:
            keys.add(('typedef', name))
        elif kind in ('RecordDecl', 'CXXRecordDecl') and name:
            keys.add(('record' if node.get('completeDefinition') else 'fwd-tag', '%s %s' % (node.get('tagUsed', 'struct'), name)))
        elif kind == 'EnumDecl' and name:
            keys.add(('enum', name))
        elif kind == 'FunctionDecl' and name:
            keys.add(('function', name))
        elif kind == 'VarDecl' and name:
            keys.add(('variable', name))

    def site_lines(self) -> set:
        """Every (file, line) a declaration of the model stands at."""
        found = {(site[0], site[1]) for entries in self.sites.values() for site in entries}
        found |= {(file, line) for entries in self.objc_nodes.values() for file, line, _ in entries}
        found |= {(item['file'], item.get('line', 0)) for item in self.categories}
        return found

    def add_extra(self, node: dict, file: str, line: int) -> bool:
        """A declaration from another dump (a header read alone): a typedef, function or variable
        joins as a site of its name, or as a new name when it defines no tag (ids of another dump
        name nothing here). False for any other kind, which the caller reports."""
        kind = node.get('kind', '')
        name = node.get('name', '')
        if kind not in ('TypedefDecl', 'FunctionDecl', 'VarDecl') or node.get('isImplicit'):
            return False
        table = {'TypedefDecl': self.typedefs, 'FunctionDecl': self.functions, 'VarDecl': self.variables}[kind]
        if kind == 'TypedefDecl' and name not in table and record_id_of(node):
            return False
        known = name in table
        before = dict(table)
        self.add(node, file, line)
        if known:
            table.clear()
            table.update(before)
        return True

    # --- building -------------------------------------------------------------------------
    def add(self, node: dict, file: str, line: int = 0) -> None:
        if node.get('isImplicit'):
            return
        if domain_of(file) == 'resource':
            self.add_resource(node, file)
            return
        self.order += 1
        kind = node.get('kind', '')
        name = node.get('name', '')
        if kind == 'TypedefDecl':
            entry = {'name': name, 'type': clean_type(node.get('type', {}).get('qualType', '')), 'file': file,
                     'tag_id': record_id_of(node)}
            self.typedefs.setdefault(name, entry)
            self.site('typedef', name, file, line, entry['type'])
        elif kind in ('RecordDecl', 'CXXRecordDecl'):
            record = Record(node, file)
            if record.name:
                # A nested definition sits at its enclosing record's line: it is written before it.
                for each in [record] + record.nested_definitions():
                    if each.name:
                        key = '%s %s' % (each.tag, each.name)
                        self.site('record' if each.complete else 'fwd-tag', key, file, line)
            for each in [record] + record.nested_definitions():
                self.records_by_id[each.id] = each
                key = '%s %s' % (each.tag, each.name) if each.name else each.id
                known = self.records.get(key)
                if known is None or (each.complete and not known.complete):
                    self.records[key] = each
        elif kind == 'EnumDecl':
            enumerators = [child.get('name', '') for child in node.get('inner', [])
                           if child.get('kind') == 'EnumConstantDecl']
            fixed = node.get('fixedUnderlyingType', {}).get('qualType')
            entry = {'name': name, 'id': node.get('id', ''), 'fixed': clean_type(fixed) if fixed else None,
                     'scoped': bool(node.get('scopedEnumTag')), 'enumerators': enumerators, 'file': file}
            if not name and not enumerators:
                return
            key = name or 'enum@' + enumerators[0]
            if enumerators:
                self.site('enum', key, file, line)
            elif node.get('fixedUnderlyingType'):
                # `enum X : T;`, NS_ENUM's opaque declaration: with its type fixed, the enum is complete.
                self.site('fwd-enum', key, file, line)
            known = self.enums.get(key)
            if known is None or (enumerators and not known['enumerators']):
                self.enums[key] = entry
            self.enums_by_id[entry['id']] = entry
            for enumerator in enumerators:
                self.enumerators.setdefault(enumerator, key)
        elif kind == 'FunctionDecl':
            has_body = any(child.get('kind') == 'CompoundStmt' for child in node.get('inner', []))
            entry = {'name': name, 'type': clean_type(node.get('type', {}).get('qualType', '')), 'file': file,
                     'inline': bool(node.get('inline')) or has_body, 'static': node.get('storageClass') == 'static',
                     'attributes': sorted(FUNCTION_ATTRIBUTES[kind] for kind in attribute_kinds(node)
                                          if kind in FUNCTION_ATTRIBUTES)}
            self.functions.setdefault(name, entry)
            self.site('function', name, file, line, entry['type'] + (' {}' if has_body else ''))
        elif kind == 'VarDecl':
            # `extern "C" T name;` carries no storage class of its own; a header's constant with a value
            # and none is C++'s internal linkage.
            initialized = 'init' in node
            entry = {'name': name, 'type': clean_type(node.get('type', {}).get('qualType', '')), 'file': file,
                     'storage': node.get('storageClass', '') or ('static' if initialized else 'extern'),
                     'initialized': initialized}
            self.variables.setdefault(name, entry)
            self.site('variable', name, file, line, '%s %s' % (entry['storage'], entry['type']))
        elif kind == 'ObjCInterfaceDecl':
            methods, properties, type_parameters = members_of(node)
            entry = self.classes.get(name)
            defining = bool(node.get('inner')) or 'super' in node
            body = holds_members(node)
            self.objc_nodes.setdefault(('class', name), []).append((file, line, self.order))
            if entry is None or (defining and not entry['defined']) or (body and not entry.get('body')) or \
                    fuller(entry, methods, properties, type_parameters):
                self.classes[name] = {
                    'name': name, 'super': (node.get('super') or {}).get('name', ''),
                    'protocols': reference_names(node.get('protocols')), 'methods': methods,
                    'properties': properties, 'type_parameters': type_parameters, 'file': file,
                    # A root class's instance variables: the compiler lays a class that derives from it
                    # straight after them. Below any other class the runtime moves the start.
                    'ivars': [(child.get('name', ''), clean_type(child.get('type', {}).get('qualType', '')))
                              for child in node.get('inner', []) if child.get('kind') == 'ObjCIvarDecl'
                              and not (node.get('super') or {}).get('name')],
                    'defined': defining, 'root': 'ObjCRootClassAttr' in attribute_kinds(node),
                    'line': line, 'order': self.order, 'body': body, 'end_line': end_line(node, file, line)}
        elif kind == 'ObjCCategoryDecl':
            methods, properties, own = members_of(node)
            class_name = (node.get('interface') or {}).get('name', '')
            of_class = self.classes.get(class_name, {}).get('type_parameters', [])
            rename_type_parameters(methods, properties, {mine['name']: item['name'] for mine, item in zip(own, of_class)})
            self.categories.append({'class': class_name, 'name': name,
                                    'protocols': reference_names(node.get('protocols')), 'methods': methods,
                                    'properties': properties, 'file': file, 'line': line, 'order': self.order})
        elif kind == 'ObjCProtocolDecl':
            methods, properties, _ = members_of(node)
            defining = bool(node.get('inner')) or bool(node.get('protocols'))
            body = holds_members(node)
            self.objc_nodes.setdefault(('protocol', name), []).append((file, line, self.order))
            entry = self.protocols.get(name)
            if entry is None or (defining and not entry['defined']) or (body and not entry.get('body')) or \
                    fuller(entry, methods, properties, []):
                self.protocols[name] = {'name': name, 'protocols': reference_names(node.get('protocols')),
                                        'methods': methods, 'properties': properties, 'file': file,
                                        'defined': defining, 'line': line, 'order': self.order, 'body': body,
                                        'end_line': end_line(node, file, line)}

    @staticmethod
    def wants(kind: str, name: str) -> bool:
        """Which top-level nodes the reader decodes: every C and Objective-C declaration kind."""
        return kind in C_KINDS or kind in OBJC_KINDS


def member_wanted(member: dict, tokens: set) -> bool:
    if 'selector' in member:
        return member['selector'].split(':')[0] in tokens
    names = {member['name'], member['getter']}
    if member['setter']:
        names.add(member['setter'].split(':')[0])
    else:
        names.add('set' + member['name'][:1].upper() + member['name'][1:])
    return bool(names & tokens)


class Selection:
    """What one variant emits: keys of the model's declarations, the members of each Objective-C
    container, the classes and protocols named only in types (forward-declared), and the names the
    roots asked for that the model lacks."""

    def __init__(self) -> None:
        self.typedefs: set[str] = set()
        self.records: set[str] = set()
        self.enums: set[str] = set()
        self.functions: set[str] = set()
        self.variables: set[str] = set()
        self.classes: set[str] = set()
        self.categories: set[int] = set()
        self.protocols: set[str] = set()
        self.forward_classes: set[str] = set()
        self.forward_protocols: set[str] = set()
        self.members: dict[tuple, list] = {}


def defines_tag(model: Model, name: str) -> bool:
    """Whether this typedef is the one an unnamed record or enum was written in. clang gives a typedef of
    that typedef (`typedef __mbstate_t __darwin_mbstate_t`) the same tag, but its type is spelled
    with the first one's name."""
    return not any(other != name and other in model.typedefs for other in type_references(model.typedefs[name]['type'])[1])


def select(model: Model, tokens: set, extra_variables: Iterable[str] = (), excluded: Iterable[str] = ()) -> Selection:
    """The closure of the root tokens over the model.

    - A token selects the typedef, enum (through an enumerator too), function and variable of
      that name, the struct or union tag of that name, and the class or protocol of that name.
    - A class brings its superclasses, its categories and the protocols they adopt; a protocol
      brings the protocols it adopts. Their methods and properties are those whose name (the
      first selector piece, a property's name, getter or setter) is a token.
    - Every type spelling a selected declaration uses brings the typedefs, enums and records it
      names; classes and protocols named there are forward-declared unless selected.
    """
    excluded_names = set(excluded)
    roots = set(tokens) - excluded_names
    selection = Selection()
    type_queue: list[str] = ['id', 'SEL', 'Class']
    tag_queue: list[tuple[str, str]] = []

    def take_type(spelling: str, type_parameters: Iterable[str] = ()) -> None:
        tags, names = type_references(spelling)
        tag_queue.extend(tags)
        for name in names:
            if name not in type_parameters:
                type_queue.append(name)

    def add_enum(key: str) -> None:
        if key in selection.enums or key not in model.enums:
            return
        selection.enums.add(key)
        fixed = model.enums[key]['fixed']
        if fixed:
            take_type(fixed)

    # NS_OPTIONS in C++ (and CF_OPTIONS): one expansion, `typedef T X; enum : X { ... };`. The
    # anonymous enum is the typedef's companion: selected with it, so its constants are written in
    # every language that names the type, as Objective-C's named enum writes them.
    companions: dict[str, list] = {}
    for key, enum in model.enums.items():
        if enum['name'] or not enum['enumerators'] or not enum['fixed'] or enum['fixed'] not in model.typedefs:
            continue
        enum_sites = {entry[:2] for entry in model.sites.get(('enum', key), [])}
        typedef_sites = {entry[:2] for entry in model.sites.get(('typedef', enum['fixed']), [])}
        if enum_sites & typedef_sites:
            companions.setdefault(enum['fixed'], []).append(key)

    # Plain names first: typedefs, enumerators, functions, variables, tags.
    for name in sorted(roots | set(extra_variables)):
        if name in model.typedefs:
            type_queue.append(name)
        if name in model.enumerators:
            add_enum(model.enumerators[name])
        if name in model.enums:
            add_enum(name)
        function = model.functions.get(name)
        if function is not None:
            selection.functions.add(name)
            take_type(function['type'])
        variable = model.variables.get(name)
        if variable is not None and (variable['storage'] == 'extern' or variable['initialized']):
            selection.variables.add(name)
            take_type(variable['type'])
        for tag in ('struct', 'union'):
            if '%s %s' % (tag, name) in model.records:
                tag_queue.append((tag, name))
    # Objective-C containers named by the roots, with their supers and categories.
    class_queue = sorted(name for name in roots if name in model.classes)
    protocol_queue = sorted(name for name in roots if name in model.protocols)
    while class_queue or protocol_queue:
        while class_queue:
            name = class_queue.pop()
            if name in selection.classes or name not in model.classes:
                continue
            selection.classes.add(name)
            entry = model.classes[name]
            if entry['super']:
                class_queue.append(entry['super'])
            protocol_queue.extend(entry['protocols'])
            for index, category in enumerate(model.categories):
                if category['class'] == name:
                    selection.categories.add(index)
                    protocol_queue.extend(category['protocols'])
        while protocol_queue:
            name = protocol_queue.pop()
            if name in selection.protocols or name not in model.protocols:
                continue
            selection.protocols.add(name)
            protocol_queue.extend(model.protocols[name]['protocols'])

    def take_members(key: tuple, container: dict, type_parameters: Iterable[str]) -> None:
        chosen = []
        for member in container['methods'] + container['properties']:
            if member_wanted(member, roots):
                chosen.append(member)
                if 'selector' in member:
                    take_type(member['returns'], type_parameters)
                    for parameter in member['parameters']:
                        take_type(parameter['type'], type_parameters)
                else:
                    take_type(member['type'], type_parameters)
        selection.members[key] = chosen

    for name in sorted(selection.classes):
        entry = model.classes[name]
        parameters = [item['name'] for item in entry['type_parameters']]
        for item in entry['type_parameters']:
            take_type(item['bound'], parameters)
        take_members(('class', name), entry, parameters)
    for index in sorted(selection.categories):
        category = model.categories[index]
        owner = model.classes.get(category['class'], {'type_parameters': []})
        take_members(('category', index), category, [item['name'] for item in owner['type_parameters']])
    for name in sorted(selection.protocols):
        take_members(('protocol', name), model.protocols[name], ())

    # The type closure.
    while type_queue or tag_queue:
        while type_queue:
            name = type_queue.pop()
            if name in excluded_names:
                continue
            if name in model.typedefs:
                if name in selection.typedefs:
                    continue
                selection.typedefs.add(name)
                for key in companions.get(name, ()):
                    add_enum(key)
                typedef = model.typedefs[name]
                if defines_tag(model, name) and typedef['tag_id'] in model.records_by_id:
                    record = model.records_by_id[typedef['tag_id']]
                    if not record.name:
                        selection.records.add(record.id)
                        for spelling, _ in record.references():
                            take_type(spelling)
                        continue
                if defines_tag(model, name) and typedef['tag_id'] in model.enums_by_id:
                    enum = model.enums_by_id[typedef['tag_id']]
                    if not enum['name'] and enum['enumerators']:
                        add_enum('enum@' + enum['enumerators'][0])
                take_type(typedef['type'])
            elif name in model.enums:
                add_enum(name)
            elif name in model.classes:
                if name not in selection.classes and name not in selection.forward_classes:
                    selection.forward_classes.add(name)
                    for item in model.classes[name]['type_parameters']:
                        take_type(item['bound'])
            elif name in model.protocols:
                entry = model.protocols[name]
                if name in selection.protocols:
                    continue
                if entry['protocols'] and not entry['methods'] and not entry['properties']:
                    # What it adopts is all it says, and what converts it (OS_dispatch_queue).
                    selection.protocols.add(name)
                    type_queue.extend(entry['protocols'])
                else:
                    selection.forward_protocols.add(name)
        while tag_queue:
            tag, name = tag_queue.pop()
            if tag == 'enum':
                add_enum(name)
                continue
            key = '%s %s' % (tag, name)
            if key in selection.records or key not in model.records:
                continue
            selection.records.add(key)
            for spelling, _ in model.records[key].references():
                take_type(spelling)
            for field in model.records[key].fields:
                if 'nested_named' in field:
                    nested = field['nested_named']
                    tag_queue.append((nested.tag, nested.name))
    selection.forward_classes -= selection.classes
    selection.forward_protocols -= selection.protocols
    return selection

