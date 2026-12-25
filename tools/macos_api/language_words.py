"""The words that belong to the language in each of our four source languages, read from the
pinned clang's own tables: its keywords, type traits and aliases (clang/Basic/TokenKinds.def,
TransformTypeTraits.def) and its builtins (clang/Basic/Builtins.td, library builtins left out:
those are functions the SDK declares). Writes language_words.json, which expansion.py reads:
a name there needs no declaration of ours. Also clang's predefined sugar (lib/AST/Type.cpp's
PredefinedSugarType::getName: `__size_t`): names clang prints for a type and no source declares,
which generate.py's sugar_spellings refuses in what we write.

    python3 -B -I tools/macos_api/language_words.py --llvm <llvm-project source> [--out FILE]

Languages, as probes.Toolchain.compile_flags compiles them: c (gnu17), c++ (gnu++20), objc
(Objective-C, gnu17), objc++ (Objective-C++, gnu++20)."""

import argparse
import json
import pathlib
import re
import sys

HERE = pathlib.Path(__file__).resolve().parent
# The keyword flags each language enables (TokenKinds.def's legend; a keyword is enabled when
# any of its flags is).
COMMON = {'KEYALL', 'KEYGNU', 'KEYNOOPENCL', 'KEYNOHLSL', 'KEYNOMS18', 'KEYNOZOS'}
C_FLAGS = COMMON | {'KEYC99', 'KEYC11', 'KEYNOCXX'}
CXX_FLAGS = COMMON | {'KEYCXX', 'KEYCXX11', 'KEYCXX20', 'BOOLSUPPORT', 'WCHARSUPPORT', 'CHAR8SUPPORT',
                      'KEYCOROUTINES', 'KEYMODULES'}
LANGUAGES = {'c': C_FLAGS, 'c++': CXX_FLAGS, 'objc': C_FLAGS | {'KEYOBJC'}, 'objc++': CXX_FLAGS | {'KEYOBJC'}}
ENTRY = re.compile(r'^(KEYWORD|CXX11_KEYWORD|CXX20_KEYWORD|C99_KEYWORD|C23_KEYWORD|COROUTINES_KEYWORD|'
                   r'MODULES_KEYWORD|TYPE_TRAIT_1|TYPE_TRAIT_2|TYPE_TRAIT_N|ARRAY_TYPE_TRAIT|EXPRESSION_TRAIT|'
                   r'UNARY_EXPR_OR_TYPE_TRAIT|CXX11_UNARY_EXPR_OR_TYPE_TRAIT|ALIAS|CXX_KEYWORD_OPERATOR)'
                   r'\(([^()]*)\)', re.MULTILINE)
IMPLIED = {'CXX11_KEYWORD': 'KEYCXX11', 'CXX20_KEYWORD': 'KEYCXX20', 'C99_KEYWORD': 'KEYC99', 'C23_KEYWORD': 'KEYC23',
           'COROUTINES_KEYWORD': 'KEYCOROUTINES', 'MODULES_KEYWORD': 'KEYMODULES',
           'CXX11_UNARY_EXPR_OR_TYPE_TRAIT': 'KEYCXX11', 'CXX_KEYWORD_OPERATOR': 'KEYCXX'}
# Library builtins (functions a header declares) and other dialects' builtins: not ours to count.
EXCLUDED_CLASSES = re.compile(r'\b(LibBuiltin|MSLibBuiltin|GNULibBuiltin|ObjCLibBuiltin|CxxLibBuiltin|'
                              r'TargetLibBuiltin|MSLangBuiltin|OCL\w*LangBuiltin|OCLLangBuiltin)\b')


def keywords(text: str) -> dict:
    """{language: {word}} from TokenKinds.def's text."""
    found = {language: set() for language in LANGUAGES}
    for match in ENTRY.finditer(text):
        kind, arguments = match.group(1), [item.strip() for item in match.group(2).split(',')]
        if kind == 'CXX_KEYWORD_OPERATOR':
            word, flags = arguments[0], {'KEYCXX'}
        elif kind in ('COROUTINES_KEYWORD', 'MODULES_KEYWORD'):
            word, flags = arguments[0], set()
        elif kind == 'ALIAS':
            word, flags = arguments[0].strip('"'), set(re.findall(r'\w+', arguments[2]))
        else:
            word, flags = arguments[0], set(re.findall(r'\w+', arguments[-1]))
        if kind in IMPLIED:
            flags.add(IMPLIED[kind])
        for language, enabled in LANGUAGES.items():
            if flags & enabled:
                found[language].add(word)
    return found


def transform_traits(text: str) -> set:
    """The C++ transform type traits (`__add_pointer`): TokenKinds.def spells each `__` + its name."""
    return {'__' + name for name in re.findall(r'^TRANSFORM_TYPE_TRAIT_DEF\(\s*\w+\s*,\s*(\w+)\s*\)', text, re.MULTILINE)}


def builtins(text: str) -> set:
    """The builtins Builtins.td defines (each template's affixes applied), library builtins left out."""
    templates = {}
    for match in re.finditer(r'^class (\w+)\s*:\s*Template<\s*\[[^\]]*\]\s*,\s*\[([^\]]*)\](\s*,\s*/\*AsPrefix=\*/\s*1)?',
                             text, re.MULTILINE):
        templates[match.group(1)] = (re.findall(r'"([^"]*)"', match.group(2)), bool(match.group(3)))
    found = set()
    for match in re.finditer(r'^def \w+\s*:\s*([^{]*)\{(.*?)^\}', text, re.MULTILINE | re.DOTALL):
        classes, body = match.group(1), match.group(2)
        if EXCLUDED_CLASSES.search(classes):
            continue
        spellings = re.search(r'let Spellings\s*=\s*\[([^\]]*)\]', body)
        if not spellings:
            continue
        names = re.findall(r'"([^"]*)"', spellings.group(1))
        inline = re.search(r'Template<\s*\[[^\]]*\]\s*,\s*\[([^\]]*)\](\s*,\s*/\*AsPrefix=\*/\s*1)?', classes)
        template = None
        if inline:
            template = (re.findall(r'"([^"]*)"', inline.group(1)), bool(inline.group(2)))
        else:
            template = next((templates[name] for name in re.findall(r'\w+', classes) if name in templates), None)
        for name in names:
            if template is None:
                found.add(name)
            else:
                affixes, prefix = template
                found |= {affix + name if prefix else name + affix for affix in affixes}
    return found


def sugar(text: str) -> set:
    """The names PredefinedSugarType::getName returns (lib/AST/Type.cpp's text)."""
    body = re.search(r'PredefinedSugarType::getName\([^)]*\)\s*\{(.*?)^\}', text, re.MULTILINE | re.DOTALL)
    return set(re.findall(r'return\s+"([A-Za-z_][A-Za-z0-9_]*)"', body.group(1))) if body else set()


def generate(llvm: pathlib.Path) -> dict:
    basic = llvm / 'clang/include/clang/Basic'
    token_kinds = (basic / 'TokenKinds.def').read_text(encoding='utf-8')
    words = keywords(token_kinds)
    traits = transform_traits((basic / 'TransformTypeTraits.def').read_text(encoding='utf-8'))
    for language in ('c++', 'objc++'):
        words[language] |= traits
    version = re.search(r'set\(LLVM_VERSION_MAJOR (\d+)\).*?set\(LLVM_VERSION_MINOR (\d+)\).*?set\(LLVM_VERSION_PATCH (\d+)\)',
                        (llvm / 'cmake/Modules/LLVMVersion.cmake').read_text(encoding='utf-8'), re.DOTALL) \
        if (llvm / 'cmake/Modules/LLVMVersion.cmake').is_file() else None
    return {'llvm': '.'.join(version.groups()) if version else '',
            'keywords': {language: sorted(found) for language, found in sorted(words.items())},
            'builtins': sorted(builtins((basic / 'Builtins.td').read_text(encoding='utf-8'))),
            'sugar': sorted(sugar((llvm / 'clang/lib/AST/Type.cpp').read_text(encoding='utf-8')))}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('--llvm', required=True)
    parser.add_argument('--out', default=str(HERE / 'language_words.json'))
    arguments = parser.parse_args()
    result = generate(pathlib.Path(arguments.llvm))
    pathlib.Path(arguments.out).write_text(json.dumps(result, indent=1, sort_keys=True) + '\n', encoding='utf-8')
    print('language_words: %s' % ', '.join('%s %d' % (language, len(found)) for language, found in result['keywords'].items())
          + ', builtins %d, sugar %s' % (len(result['builtins']), ' '.join(result['sugar'])))
    return 0


if __name__ == '__main__':
    sys.exit(main())
