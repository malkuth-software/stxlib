"""The builds the tree census reads, and which of them a file belongs to.

Usage (CI, before census.py --tree):
  census_builds.py configure --spec proofs/b1/tools/census_builds.json --out DIR [--root .]
Tries each build of the spec (a configure only: its compile_commands.json is
what the census reads) and writes DIR/builds.json: for each build its label,
the words CMake selects it by, whether it configured, its compile database,
and, when it did not, why: the input it needs that this host does not have
(an environment variable, a toolchain file), or the first CMake error.
census.py --builds DIR/builds.json then compiles each file as the build that
compiles it.

A file no configured build compiles is "not configurable here" when the
CMake text that names it (the conditions it stands under, the guards that
refuse other targets, through set() lists and add_subdirectory) selects a
build that did not configure, and no build that did; a header is when every
file that includes it is. Decided from the configure results and CMake's own
text, never from a list of files. Anything else no configured build compiles
is a census error.

Each build that configured is configured again with the settings that select
sources it does not compile (settings variants): every option() and cache
entry (a BOOL, or a STRING with its STRINGS) the conditions around a source
test, at the value that selects it, read from CMake's text and the build's
CMakeCache.txt, never from a list. A STRING's values are exclusive, so its
second value is a second variant; a variant that does not configure is split
in halves until each part configures or holds one setting. Their databases
are read after the build's own, for the files it lacks.
"""

import argparse
import concurrent.futures
import json
import os
import re
import subprocess
import sys

COMMAND = re.compile(r'([A-Za-z_][A-Za-z0-9_]*)\s*\(')
WORD = re.compile(r'[A-Za-z_][A-Za-z0-9_]*')
SOURCE_SUFFIXES = ('.c', '.cc', '.cpp', '.cxx', '.m', '.mm', '.h', '.hpp', '.S', '.s', '.asm')
INCLUDE = re.compile(r'^\s*#\s*(?:include|import)\s*[<"]([^>"]+)[>"]', re.MULTILINE)


# ---- CMake's text ------------------------------------------------------------------------------

def strip_comments(text):
    """The text without # comments (outside quotes), lines kept."""
    out = []
    for line in text.split('\n'):
        quoted, kept = False, []
        for character in line:
            if character == '"':
                quoted = not quoted
            if character == '#' and not quoted:
                break
            kept.append(character)
        out.append(''.join(kept))
    return '\n'.join(out)


def commands(text):
    """[(name, arguments text, line)] of a CMake file, parentheses balanced."""
    text = strip_comments(text)
    found, position = [], 0
    while True:
        match = COMMAND.search(text, position)
        if not match:
            return found
        depth, index = 1, match.end()
        while index < len(text) and depth:
            depth += {'(': 1, ')': -1}.get(text[index], 0)
            index += 1
        found.append((match.group(1).lower(), text[match.end():index - 1], text.count('\n', 0, match.start()) + 1))
        position = index


def positive_words(condition, refused=False):
    """The words a condition selects by: those not under a NOT (to the next AND or OR); for a
    refusal (an if() that stops with FATAL_ERROR), those under a NOT, which is what it admits."""
    found, negated = set(), False
    for word in WORD.findall(condition):
        if word in ('AND', 'OR'):
            negated = False
        elif word == 'NOT':
            negated = not negated
        elif negated == refused:
            found.add(word)
    return found


class Frame:
    """One scope of a CMake file: the file itself, or a branch of an if()."""

    def __init__(self, parent, condition, negated=()):
        self.parent = parent
        self.condition = condition  # the branch's condition text ('' for else and the file)
        self.negated = list(negated)  # the conditions of the branches before it (elseif, else)
        self.refusals = []  # conditions of if() blocks in this scope that stop with FATAL_ERROR

    def chain(self):
        """[(condition, holds)] that reach this scope: each enclosing branch's own condition holds,
        and the branches before it in its if() do not."""
        found, frame = [], self
        while frame is not None:
            if frame.condition:
                found.append((frame.condition, True))
            found += [(condition, False) for condition in frame.negated]
            frame = frame.parent
        return found

    def words(self, project=False):
        """What selects this scope: each enclosing branch's condition, and the refusals of each
        enclosing branch (the file's own only for a project read by add_subdirectory: a
        top-level CMakeLists refuses many settings, not targets)."""
        found, frame = set(), self
        while frame is not None:
            found |= positive_words(frame.condition)
            if frame.parent is not None or project:
                for refusal in frame.refusals:
                    found |= positive_words(refusal, refused=True)
            frame = frame.parent
        return found


class CMakeText:
    """Where CMake names each file of the tree, and the words that select it there."""

    def __init__(self, root, cmake_files):
        self.root = os.path.realpath(root)
        self.occurrences = {}   # real path -> [(frame, list variable or None, CMake file)]
        self.variables = {}     # variable -> [frame of each use]
        self.directories = {}   # real directory -> [frame of its add_subdirectory]
        self.checks = {}        # variable -> the check_*() that sets it ('check_cxx_compiler_flag(-fx)')
        self.values = {}        # (CMake file, variable) -> its one literal value (set, get_filename_component)
        for path in cmake_files:
            with open(path, 'r', encoding='utf-8', errors='replace') as handle:
                self.read(os.path.realpath(path), handle.read())

    def resolve(self, cmake_file, argument):
        argument = argument.strip('"')
        # A variable the file (or the one that reads its directory) sets to one literal path:
        # ${stxlib_exceptions_dir}/core.cpp.
        for _ in range(4):
            match = re.search(r'\$\{([A-Za-z_][A-Za-z0-9_]*)\}', argument)
            if not match or match.group(1) in ('CMAKE_CURRENT_SOURCE_DIR', 'CMAKE_CURRENT_LIST_DIR',
                                               'PROJECT_SOURCE_DIR', 'CMAKE_SOURCE_DIR', 'STXLIB_SOURCE_DIR'):
                break
            value = self.value_of(cmake_file, match.group(1))
            if value is None:
                break
            argument = argument[:match.start()] + value + argument[match.end():]
        argument = re.sub(r'^\$\{(?:CMAKE_CURRENT_SOURCE_DIR|CMAKE_CURRENT_LIST_DIR|PROJECT_SOURCE_DIR)\}/', '',
                          argument)
        argument = re.sub(r'^\$\{(?:CMAKE_SOURCE_DIR|STXLIB_SOURCE_DIR)\}/', self.root + '/', argument)
        if '$' in argument:
            return None
        for base in (os.path.dirname(cmake_file), self.root):
            path = os.path.realpath(os.path.join(base, argument))
            if os.path.exists(path):
                return path
        return None

    def resolve_all(self, cmake_file, argument):
        """The files an argument names: resolve's one, or, where only its file name holds a variable
        no file sets to one value (step_windows_${STXLIB_WINDOWS_ASM_SUFFIX}.cpp), every file of that
        folder the name matches with the variable as any word."""
        path = self.resolve(cmake_file, argument)
        if path:
            return [path]
        argument = argument.strip('"')
        folder, _, name = argument.rpartition('/')
        if '$' not in name or not folder:
            return []
        directory = self.resolve(cmake_file, folder + '/.')
        if not directory or not os.path.isdir(directory):
            return []
        pattern = re.escape(name)
        pattern = re.sub(r'\\\$\\\{[A-Za-z_][A-Za-z0-9_]*\\\}', '[A-Za-z0-9_]+', pattern)
        if '$' in pattern:
            return []
        return [os.path.realpath(os.path.join(directory, entry)) for entry in sorted(os.listdir(directory))
                if re.fullmatch(pattern, entry)]

    def value_of(self, cmake_file, variable):
        """A variable's one literal value in this CMake file, else in the files whose
        add_subdirectory reads its directory (by the same name)."""
        if (cmake_file, variable) in self.values:
            return self.values[(cmake_file, variable)]
        candidates = {value for (file, name), value in self.values.items() if name == variable and value}
        return candidates.pop() if len(candidates) == 1 else None

    def remember(self, cmake_file, name, tokens):
        """A set() or get_filename_component() of one literal path, resolved against its file and
        the variables it names that hold one."""
        if name == 'set' and len(tokens) == 2:
            value = tokens[1].strip('"')
        elif name == 'get_filename_component' and len(tokens) >= 3 and tokens[2] in ('ABSOLUTE', 'REALPATH'):
            value = tokens[1].strip('"')
        else:
            return
        key = (cmake_file, tokens[0])
        here = os.path.dirname(cmake_file)
        known = {'CMAKE_CURRENT_SOURCE_DIR': here, 'CMAKE_CURRENT_LIST_DIR': here, 'CMAKE_SOURCE_DIR': self.root,
                 'STXLIB_SOURCE_DIR': self.root, 'PROJECT_SOURCE_DIR': self.root}
        for _ in range(4):
            match = re.search(r'\$\{([A-Za-z_][A-Za-z0-9_]*)\}', value)
            if not match:
                break
            found = known.get(match.group(1)) or self.value_of(cmake_file, match.group(1))
            if found is None:
                break
            value = value[:match.start()] + found + value[match.end():]
        if name == 'get_filename_component' and '$' not in value and not value.startswith('/'):
            value = os.path.join(here, value)
        if '$' in value or not value.startswith('/'):
            self.values[key] = None
            return
        value = os.path.realpath(value)
        # Set twice to different paths: no one value.
        self.values[key] = value if self.values.get(key, value) == value else None

    def read(self, cmake_file, text):
        frame = Frame(None, '')
        top = frame
        stack = []
        branches = []  # the conditions of each open if()'s branches so far
        for name, arguments, line in commands(text):
            if name == 'if':
                stack.append(frame)
                branches.append([arguments])
                frame = Frame(frame, arguments)
                continue
            if name == 'elseif' and stack:
                frame = Frame(stack[-1], arguments, branches[-1])
                branches[-1].append(arguments)
                continue
            if name == 'else' and stack:
                frame = Frame(stack[-1], '', branches[-1])
                continue
            if name == 'endif' and stack:
                frame = stack.pop()
                branches.pop()
                continue
            if name == 'message' and re.match(r'\s*FATAL_ERROR\b', arguments) and frame.parent is not None:
                frame.parent.refusals.append(frame.condition)
                continue
            tokens = re.findall(r'"[^"]*"|[^\s"]+', arguments)
            if name in ('set', 'get_filename_component') and tokens:
                self.remember(cmake_file, name, tokens)
            if name.startswith('check_') and len(tokens) >= 2:
                self.checks[tokens[-1]] = f'{name}({tokens[0].strip(chr(34))[:60]})'
            variable = None
            if name == 'set' and tokens:
                variable = tokens[0]
            if name == 'add_subdirectory' and tokens:
                directory = self.resolve(cmake_file, tokens[0])
                if directory:
                    self.directories.setdefault(directory, []).append(frame)
            for use in re.findall(r'\$\{([A-Za-z_][A-Za-z0-9_]*)\}', arguments):
                self.variables.setdefault(use, []).append(frame)
            for token in tokens:
                if not token.strip('"').endswith(SOURCE_SUFFIXES):
                    continue
                for path in self.resolve_all(cmake_file, token):
                    self.occurrences.setdefault(path, []).append((frame, variable, cmake_file, line))
        self.directories.setdefault('file:' + cmake_file, []).append(top)

    def contexts(self, path, depth=0):
        """The word sets that select the file, one per place that names it."""
        found = []
        for frame, variable, cmake_file, _ in self.occurrences.get(os.path.realpath(path), []):
            words = frame.words(project=os.path.dirname(cmake_file) in self.directories)
            outer = self.file_contexts(cmake_file, depth)
            uses = [use.words() for use in self.variables.get(variable, [])] if variable else []
            for use in uses or [set()]:
                for context in outer or [set()]:
                    found.append(words | use | context)
        return found

    def chains(self, path):
        """[(condition, holds)] lists that reach the file, one per place that names it: its own
        branches, those of each use of the list it is set in, and those of each add_subdirectory
        that reads its directory."""
        found = []
        for frame, variable, cmake_file, _ in self.occurrences.get(os.path.realpath(path), []):
            uses = [use.chain() for use in self.variables.get(variable, [])] if variable else []
            outer = [frame_.chain() for frame_ in self.directories.get(os.path.dirname(cmake_file), [])]
            for use in uses or [[]]:
                for context in outer or [[]]:
                    found.append(frame.chain() + use + context)
        return found

    def why(self, path):
        """Where CMake names the file and under what, for a file no build compiles."""
        places = self.occurrences.get(os.path.realpath(path), [])
        if not places:
            return 'no CMake file names it'
        parts = []
        for frame, _, cmake_file, line in places[:3]:
            chain = frame.chain()
            text = ' and '.join((condition if holds else f'not ({condition})') for condition, holds in chain[:4])
            checks = sorted({f'{word}: {self.checks[word]}' for condition, _ in chain
                             for word in WORD.findall(condition) if word in self.checks})
            where = os.path.relpath(cmake_file, self.root)
            parts.append(f'{where}:{line}' + (f' under {" ".join(text.split())[:300]}' if text else '') +
                         (f' ({"; ".join(checks)})' if checks else ''))
        return 'named at ' + '; '.join(parts)

    def file_contexts(self, cmake_file, depth):
        """The words of each add_subdirectory that reads this CMake file's directory."""
        if depth > 8:
            return []
        frames = self.directories.get(os.path.dirname(cmake_file), [])
        return [frame.words() for frame in frames]


def setting_files(root):
    """The CMake files that declare settings: every CMakeLists.txt and *.cmake."""
    listed = subprocess.run(['git', '-C', root, 'ls-files', '-z', '--', 'CMakeLists.txt', '*/CMakeLists.txt', '*.cmake'],
                            capture_output=True, check=False)
    names = [name for name in listed.stdout.decode('utf-8', 'replace').split('\0') if name]
    if not names:
        names = [os.path.relpath(os.path.join(directory, name), root) for directory, _, files in os.walk(root)
                 for name in files if name == 'CMakeLists.txt' or name.endswith('.cmake')]
    return [os.path.join(root, name) for name in sorted(names)]


# ---- the settings that select sources ----------------------------------------------------------

FALSE_WORDS = {'', '0', 'OFF', 'NO', 'N', 'FALSE', 'IGNORE', 'NOTFOUND'}


class Setting:
    """An option() or a cache entry: a BOOL, or a STRING with the values its STRINGS lists; or a
    header check's result (check_include_file*), which a variant may only force false: the
    fallback a host without the header builds."""

    def __init__(self, name, kind, choices=()):
        self.name, self.kind, self.choices = name, kind, list(choices)

    def values(self):
        return ['ON', 'OFF'] if self.kind in ('bool', 'check') else self.choices


def read_settings(paths):
    """{name: Setting} of option(), set(... CACHE BOOL|STRING ...) and set_property(CACHE ...
    PROPERTY STRINGS ...) in the CMake files."""
    found, strings = {}, {}
    for path in paths:
        try:
            with open(path, 'r', encoding='utf-8', errors='replace') as handle:
                text = handle.read()
        except OSError:
            continue
        for name, arguments, _ in commands(text):
            tokens = [token.strip('"') for token in re.findall(r'"[^"]*"|[^\s"]+', arguments)]
            if name == 'option' and tokens and WORD.fullmatch(tokens[0]):
                found.setdefault(tokens[0], Setting(tokens[0], 'bool'))
            elif name == 'set' and 'CACHE' in tokens[1:] and WORD.fullmatch(tokens[0]):
                kind = tokens[tokens.index('CACHE') + 1] if tokens.index('CACHE') + 1 < len(tokens) else ''
                if kind == 'BOOL':
                    found.setdefault(tokens[0], Setting(tokens[0], 'bool'))
                elif kind == 'STRING':
                    found.setdefault(tokens[0], Setting(tokens[0], 'string'))
            elif name == 'set_property' and tokens[:1] == ['CACHE'] and 'STRINGS' in tokens:
                strings[tokens[1]] = tokens[tokens.index('STRINGS') + 1:]
    for name, choices in strings.items():
        if name in found and found[name].kind == 'string':
            found[name].choices = choices
    return {name: setting for name, setting in found.items() if setting.values()}


def condition_values(condition, holds, settings):
    """{setting: the values that make the condition come out as `holds`}, for each setting it
    tests: NAME (a BOOL is ON, a STRING any true value), NAME STREQUAL "v", NAME MATCHES "re",
    each under the NOTs before it (to the next AND or OR)."""
    tokens = re.findall(r'"[^"]*"|[()]|[^\s()"]+', condition)
    found, negated, joined = {}, False, 'AND'
    for index, token in enumerate(tokens):
        if token in ('AND', 'OR'):
            negated, joined = False, token
            continue
        if token == 'NOT':
            negated = not negated
            continue
        name = token.strip('"')
        match = re.fullmatch(r'\$\{([A-Za-z_][A-Za-z0-9_]*)\}', name)
        name = match.group(1) if match else name
        setting = settings.get(name)
        if setting is None:
            continue
        choices = setting.values()
        operator = tokens[index + 1] if index + 1 < len(tokens) else ''
        if operator in ('STREQUAL', 'MATCHES', 'EQUAL') and index + 2 < len(tokens):
            value = tokens[index + 2].strip('"')
            try:
                matched = {choice for choice in choices
                           if (re.search(value, choice) if operator == 'MATCHES' else choice == value)}
            except re.error:
                continue
        else:
            matched = {choice for choice in choices if choice.upper() not in FALSE_WORDS}
        chosen = matched if negated != holds else set(choices) - matched
        if name not in found:
            found[name] = chosen
        else:
            # A or B holds where either does; its negation where both fail (and AND the other way).
            found[name] = found[name] | chosen if (joined == 'OR') == holds else found[name] & chosen
    return found


def selections(cmake, settings):
    """{setting: {value: {real path}}}: the CMake-named files each setting's value selects."""
    found = {}
    for path in cmake.occurrences:
        for chain in cmake.chains(path):
            values = {}
            for condition, holds in chain:
                for name, chosen in condition_values(condition, holds, settings).items():
                    values[name] = values[name] & chosen if name in values else chosen
            for name, chosen in values.items():
                if len(chosen) == len(settings[name].values()):
                    continue  # every value reaches it
                for value in chosen:
                    found.setdefault(name, {}).setdefault(value, set()).add(path)
    return found


def cache_values(directory):
    """{name: value} of a configured build's CMakeCache.txt; a BOOL's as ON or OFF."""
    values = {}
    try:
        with open(os.path.join(directory, 'CMakeCache.txt'), 'r', encoding='utf-8', errors='replace') as handle:
            for line in handle:
                match = re.match(r'^([A-Za-z_][A-Za-z0-9_]*):([A-Z]+)=(.*)$', line.rstrip('\n'))
                if match:
                    value = match.group(3)
                    if match.group(2) == 'BOOL':
                        value = 'OFF' if value.upper() in FALSE_WORDS else 'ON'
                    values[match.group(1)] = value
    except OSError:
        pass
    return values


def database_files(path):
    try:
        with open(path, 'r', encoding='utf-8') as handle:
            entries = json.load(handle)
    except (OSError, ValueError):
        return set()
    return {os.path.realpath(os.path.join(entry['directory'], entry['file'])) for entry in entries}


def variant_groups(chosen, settings, values, compiled):
    """[[(setting, value)]]: the settings variants of one configured build. A value counts when it
    is not the build's own and selects an existing file the build does not compile; two values
    of one STRING that select the same files count once. Every BOOL goes in the first variant,
    a STRING's n-th value in the n-th."""
    bools, strings = [], {}
    for name in sorted(chosen):
        seen = set()
        for value in sorted(chosen[name]):
            current = values.get(name)
            if settings[name].kind == 'check' and value != 'OFF':
                continue  # a header the host lacks is no setting to force: only its absence is
            if current is not None and (current == value or (settings[name].kind in ('bool', 'check') and
                                                             (current.upper() not in FALSE_WORDS) == (value == 'ON'))):
                continue
            new = frozenset(path for path in chosen[name][value] if path not in compiled and os.path.isfile(path))
            if not new or new in seen:
                continue
            seen.add(new)
            if settings[name].kind in ('bool', 'check'):
                bools.append((name, value))
            else:
                strings.setdefault(name, []).append(value)
    count = max([len(found) for found in strings.values()] + [1 if bools else 0])
    return [(bools if index == 0 else []) + [(name, found[index]) for name, found in sorted(strings.items())
                                             if index < len(found)] for index in range(count)]


def cmake_files(root):
    listed = subprocess.run(['git', '-C', root, 'ls-files', '-z', '--', 'CMakeLists.txt', '*/CMakeLists.txt'],
                            capture_output=True, check=False)
    names = [name for name in listed.stdout.decode('utf-8', 'replace').split('\0') if name]
    if not names:
        names = [os.path.relpath(os.path.join(directory, 'CMakeLists.txt'), root)
                 for directory, _, files in os.walk(root) if 'CMakeLists.txt' in files]
    return [os.path.join(root, name) for name in sorted(names)]


# ---- the configure results ---------------------------------------------------------------------

def load_builds(path):
    with open(path, 'r', encoding='utf-8') as handle:
        return json.load(handle)


class Classifier:
    """Which files no configured build compiles are not configurable here."""

    def __init__(self, root, builds, tree_files, cmake=None):
        self.root = os.path.realpath(root)
        # A settings variant that did not configure stands for nothing its build does not.
        self.failed = [build for build in builds if not build.get('configured') and not build.get('variant_of')]
        self.configured = [build for build in builds if build.get('configured')]
        self.cmake = cmake or CMakeText(root, cmake_files(root))
        self.includers = {}
        for relative in tree_files:
            full = os.path.join(self.root, relative)
            try:
                with open(full, 'r', encoding='utf-8', errors='replace') as handle:
                    text = handle.read()
            except OSError:
                continue
            for spelled in INCLUDE.findall(text):
                for base in (os.path.dirname(full), os.path.join(self.root, 'include'), os.path.join(self.root, 'src')):
                    target = os.path.realpath(os.path.join(base, spelled))
                    if os.path.isfile(target):
                        self.includers.setdefault(target, set()).add(os.path.realpath(full))
                        break

    @staticmethod
    def selects(build, words):
        wanted = {word.lower() for word in build.get('selects', [])}
        return bool(wanted & {word.lower() for word in words})

    def source_reasons(self, path):
        """The failed builds that select a source, or None: no place selects one, or a place
        selects a configured build too (that build should compile it)."""
        chosen = {}
        for words in self.cmake.contexts(path):
            if any(self.selects(build, words) for build in self.configured):
                return None
            for build in self.failed:
                if self.selects(build, words):
                    chosen[build['label']] = build
        return [chosen[label] for label in sorted(chosen)] or None

    def reasons(self, path, uncovered, seen=None):
        """[failed build] that make a file not configurable here, or None. `uncovered(path)`:
        whether no configured build compiles that file."""
        path = os.path.realpath(path)
        seen = set() if seen is None else seen
        if path in seen:
            return None
        seen.add(path)
        found = self.source_reasons(path)
        if found is not None:
            return found
        includers = self.includers.get(path, set())
        if not path.endswith(('.h', '.hpp', '.hh', '.hxx', '.inc', '.ipp')) or not includers:
            return None
        chosen = {}
        for includer in includers:
            if not uncovered(includer):
                return None
            got = self.reasons(includer, uncovered, seen)
            if got is None:
                return None
            for build in got:
                chosen[build['label']] = build
        return [chosen[label] for label in sorted(chosen)]


def reason_text(builds):
    return '; '.join(f'{build["label"]}: {build.get("reason") or "did not configure"}' for build in builds)


# ---- configure ---------------------------------------------------------------------------------

def first_cmake_error(log):
    lines = log.splitlines()
    for index, line in enumerate(lines):
        if line.startswith('CMake Error'):
            message = [line.strip()] + [text.strip() for text in lines[index + 1:index + 6] if text.strip()]
            return ' '.join(message)[:400]
    tail = [line.strip() for line in lines if line.strip()][-1:] or ['no output']
    return tail[0][:400]


def expand(text, environment):
    """$NAME and ${NAME} from the environment the builds are configured in (not this process's)."""
    return re.sub(r'\$(?:\{([A-Za-z_][A-Za-z0-9_]*)\}|([A-Za-z_][A-Za-z0-9_]*))',
                  lambda match: environment.get(match.group(1) or match.group(2), ''), text)


def configure_one(build, label, directory, root, environment, run, extra=()):
    """Configures one build (or a settings variant of it) in `directory`; (configured, database,
    reason)."""
    toolchain = build.get('toolchain')
    toolchain_path = os.path.join(root, toolchain) if toolchain else None
    # A project of its own (the Windows own runtime, which builds the startup objects in the
    # toolchain's bootstrap) is configured from its own directory.
    source = os.path.join(root, build['source']) if build.get('source') else root
    command = ['cmake', '-S', source, '-B', directory, '-G', 'Ninja', '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON']
    if toolchain_path:
        command.append(f'-DCMAKE_TOOLCHAIN_FILE={toolchain_path}')
    command += [expand(argument, environment) for argument in build.get('cmake', [])] + list(extra)
    shell = build.get('environment_script')
    if shell:
        script = expand(shell, environment)
        command = ['bash', '-c', '. "$0" > /dev/null && exec "$@"', script] + command
    completed = run(command, capture_output=True, text=True, check=False, env=environment)
    log = (completed.stdout or '') + (completed.stderr or '')
    out = os.path.dirname(directory)
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, f'{label}.configure.log'), 'w', encoding='utf-8') as handle:
        handle.write(log)
    database = os.path.join(directory, 'compile_commands.json')
    if completed.returncode == 0 and os.path.isfile(database):
        return True, database, ''
    reason = f'configure failed: {first_cmake_error(log)}'
    if build.get('needs'):
        # What the target needs that this host may lack (its sysroot), as the spec says.
        reason += f'; it needs {build["needs"]}'
    return False, None, reason


def configure_variants(build, result, out, root, environment, run, cmake, settings, chosen):
    """The settings variants of one configured build (variant_groups), each configured; one that
    does not configure is split in halves until each part configures or holds one setting."""
    values = cache_values(os.path.dirname(result['database']))
    groups = variant_groups(chosen, settings, values, database_files(result['database']))
    results = []
    pending = [(f'{result["label"]}+settings{index + 1}', group) for index, group in enumerate(groups) if group]
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        while pending:
            outcomes = list(pool.map(
                lambda item: configure_one(build, item[0], os.path.join(out, item[0]), root, environment, run,
                                           [f'-D{name}={value}' for name, value in item[1]]), pending))
            following = []
            for (label, group), (configured, database, reason) in zip(pending, outcomes):
                results.append({'label': label, 'selects': build['selects'], 'configured': configured,
                                'database': database, 'reason': reason, 'variant_of': result['label'],
                                'settings': dict(group)})
                state = 'configured' if configured else f'not configured: {reason}'
                print(f'census build {label} ({" ".join(f"{n}={v}" for n, v in group)}): {state}', flush=True)
                if not configured and len(group) > 1:
                    half = len(group) // 2
                    following += [(f'{label}.1', group[:half]), (f'{label}.2', group[half:])]
            pending = following
    return results


def configure(spec, out, root, environment=None, run=subprocess.run):
    """Configures each build of the spec under out/<label>, then each one's settings variants;
    returns the results (builds.json)."""
    environment = dict(os.environ if environment is None else environment)
    results = []
    cmake = CMakeText(root, cmake_files(root))
    settings = read_settings(setting_files(root))
    # A header check's result is a cache entry too: forced false, the build takes its fallback.
    for variable, check in cmake.checks.items():
        if check.startswith('check_include_file') and variable not in settings:
            settings[variable] = Setting(variable, 'check')
    chosen = selections(cmake, settings)
    for build in spec['builds']:
        label = build['label']
        result = {'label': label, 'selects': build['selects'], 'configured': False, 'database': None, 'reason': ''}
        missing = [name for name in build.get('requires', []) if not environment.get(name)]
        toolchain = build.get('toolchain')
        toolchain_path = os.path.join(root, toolchain) if toolchain else None
        if missing:
            result['reason'] = '; '.join(f'{name} is not set ({build.get("requires_why", {}).get(name, "needed")})'
                                         for name in missing)
        elif toolchain_path and not os.path.isfile(toolchain_path):
            result['reason'] = f'toolchain file {toolchain} does not exist'
            if build.get('needs'):
                result['reason'] += f'; it needs {build["needs"]}'
        else:
            configured, database, reason = configure_one(build, label, os.path.join(out, label), root, environment, run)
            if configured and build.get('requires_cache'):
                # What the configure itself must find (a compiler check), never a compiler by name.
                values = cache_values(os.path.join(out, label))
                lacking = [name for name in build['requires_cache']
                           if values.get(name, '').upper() in FALSE_WORDS]
                if lacking:
                    configured, database = False, None
                    reason = '; '.join(f'{name} is false in this configure ({build["requires_cache"][name]})'
                                       for name in lacking)
            result.update(configured=configured, database=database, reason=reason)
        results.append(result)
        state = 'configured' if result['configured'] else f'not configured: {result["reason"]}'
        print(f'census build {label}: {state}', flush=True)
        if result['configured'] and build.get('variants', True):
            results += configure_variants(build, result, out, root, environment, run, cmake, settings, chosen)
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, 'builds.json'), 'w', encoding='utf-8') as handle:
        json.dump(results, handle, indent=1)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('action', choices=['configure'])
    parser.add_argument('--spec', required=True)
    parser.add_argument('--out', required=True)
    parser.add_argument('--root', default='.')
    arguments = parser.parse_args()
    with open(arguments.spec, 'r', encoding='utf-8') as handle:
        spec = json.load(handle)
    configure(spec, os.path.abspath(arguments.out), os.path.abspath(arguments.root))
    return 0


if __name__ == '__main__':
    sys.exit(main())
