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
"""

import argparse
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

    def __init__(self, parent, condition):
        self.parent = parent
        self.condition = condition  # the branch's condition text ('' for else and the file)
        self.refusals = []  # conditions of if() blocks in this scope that stop with FATAL_ERROR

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
        for path in cmake_files:
            with open(path, 'r', encoding='utf-8', errors='replace') as handle:
                self.read(os.path.realpath(path), handle.read())

    def resolve(self, cmake_file, argument):
        argument = argument.strip('"')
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

    def read(self, cmake_file, text):
        frame = Frame(None, '')
        top = frame
        stack = []
        for name, arguments, _ in commands(text):
            if name == 'if':
                stack.append(frame)
                frame = Frame(frame, arguments)
                continue
            if name == 'elseif' and stack:
                frame = Frame(stack[-1], arguments)
                continue
            if name == 'else' and stack:
                frame = Frame(stack[-1], '')
                continue
            if name == 'endif' and stack:
                frame = stack.pop()
                continue
            if name == 'message' and re.match(r'\s*FATAL_ERROR\b', arguments) and frame.parent is not None:
                frame.parent.refusals.append(frame.condition)
                continue
            tokens = re.findall(r'"[^"]*"|[^\s"]+', arguments)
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
                path = self.resolve(cmake_file, token)
                if path:
                    self.occurrences.setdefault(path, []).append((frame, variable, cmake_file))
        self.directories.setdefault('file:' + cmake_file, []).append(top)

    def contexts(self, path, depth=0):
        """The word sets that select the file, one per place that names it."""
        found = []
        for frame, variable, cmake_file in self.occurrences.get(os.path.realpath(path), []):
            words = frame.words(project=os.path.dirname(cmake_file) in self.directories)
            outer = self.file_contexts(cmake_file, depth)
            uses = [use.words() for use in self.variables.get(variable, [])] if variable else []
            for use in uses or [set()]:
                for context in outer or [set()]:
                    found.append(words | use | context)
        return found

    def file_contexts(self, cmake_file, depth):
        """The words of each add_subdirectory that reads this CMake file's directory."""
        if depth > 8:
            return []
        frames = self.directories.get(os.path.dirname(cmake_file), [])
        return [frame.words() for frame in frames]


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
        self.failed = [build for build in builds if not build.get('configured')]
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


def configure(spec, out, root, environment=None, run=subprocess.run):
    """Configures each build of the spec under out/<label>; returns the results (builds.json)."""
    environment = dict(os.environ if environment is None else environment)
    results = []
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
            directory = os.path.join(out, label)
            # A project of its own (the Windows own runtime, which builds the startup objects in the
            # toolchain's bootstrap) is configured from its own directory.
            source = os.path.join(root, build['source']) if build.get('source') else root
            command = ['cmake', '-S', source, '-B', directory, '-G', 'Ninja', '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON']
            if toolchain_path:
                command.append(f'-DCMAKE_TOOLCHAIN_FILE={toolchain_path}')
            command += [expand(argument, environment) for argument in build.get('cmake', [])]
            shell = build.get('environment_script')
            if shell:
                script = expand(shell, environment)
                command = ['bash', '-c', '. "$0" > /dev/null && exec "$@"', script] + command
            completed = run(command, capture_output=True, text=True, check=False, env=environment)
            log = (completed.stdout or '') + (completed.stderr or '')
            os.makedirs(out, exist_ok=True)
            with open(os.path.join(out, f'{label}.configure.log'), 'w', encoding='utf-8') as handle:
                handle.write(log)
            database = os.path.join(directory, 'compile_commands.json')
            if completed.returncode == 0 and os.path.isfile(database):
                result.update(configured=True, database=database)
            else:
                result['reason'] = f'configure failed: {first_cmake_error(log)}'
                if build.get('needs'):
                    # What the target needs that this host may lack (its sysroot), as the spec says.
                    result['reason'] += f'; it needs {build["needs"]}'
        results.append(result)
        state = 'configured' if result['configured'] else f'not configured: {result["reason"]}'
        print(f'census build {label}: {state}', flush=True)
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
