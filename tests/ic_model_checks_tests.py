#!/usr/bin/env python3
"""tools/ic_declarations.py's merge of recorded model-checker runs (STXC F2):
a record counts only when every run ended as expected, and a counted record
discharges an obligation only while its declaration and source hashes are
current; a source named `path#name` is hashed as the definitions the model
copies, not as the whole file; the steps are read from the model's own
copies lines, and a change to the model's comments never lifts the refusal
of a changed step; a regeneration that leaves a discharged obligation at
level none is refused unless the fall is stated, and a stated fall stays
recorded. Works on a temporary project; never touches proofs/ic."""
from __future__ import annotations

import hashlib
import json
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'tools'))
import ic_declarations as ic  # noqa: E402


class FakeDeclaration:
    def __init__(self, path: str, text: str) -> None:
        self.path = path
        self.text = text


def main() -> int:
    failures = 0

    def expect(held: bool, what: str) -> None:
        nonlocal failures
        if not held:
            print('ic_model_checks_tests: ' + what)
            failures += 1

    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        (root / 'model.c').write_text('int main(void) { return 0; }\n', encoding='utf-8')
        # Hashed as tools/ic_record_run.py records it, line endings normalised: write_text gives CRLF on
        # Windows, and the merge (ic_declarations.stale_sources) compares against the LF text.
        source_hash = hashlib.sha256((root / 'model.c').read_bytes().replace(b'\r\n', b'\n')).hexdigest()
        declaration = FakeDeclaration('d.ic.toml', 'schema = 1\n')
        declaration_hash = hashlib.sha256(declaration.text.encode('utf-8')).hexdigest()

        def record(identifier: str, runs: list[tuple[str, str]], sources: dict[str, str] | None = None) -> dict:
            return {'id': identifier, 'declaration': declaration.path, 'declaration_sha256': declaration_hash,
                    'sources': sources if sources is not None else {'model.c': source_hash},
                    'level': 'model-checked', 'tool': 'GenMC', 'method': 'm', 'premises': ['p'],
                    'runs': [{'command': 'c', 'expect': e, 'ended': d} for e, d in runs]}

        checks = [record('x.good', [('pass', 'pass'), ('fail', 'fail')]),
                  record('x.broken_passed', [('pass', 'pass'), ('fail', 'pass')]),
                  record('x.failed', [('pass', 'fail')]),
                  record('x.stale', [('pass', 'pass')], {'model.c': '0' * 64})]
        (root / 'checks.json').write_text(json.dumps({'schema': 1, 'checks': checks}), encoding='utf-8')
        project = ic.Project(root, ('d.ic.toml',), 'm.json', 'blocks', 'proofs', 'gen', 120,
                             model_checks='checks.json')
        counted = {str(item['id']) for item in ic.model_check_records(project)}
        expect(counted == {'x.good', 'x.stale'}, 'only records whose runs all ended as expected count: '
               + str(sorted(counted)))
        obligations = {'obligations': [{'id': name, 'status': 'open', 'level': 'none'} for name in
                                       ('x.good', 'x.broken_passed', 'x.failed', 'x.stale', 'x.none')]}
        merged = json.loads(ic.deduced(project, declaration, json.dumps(obligations)))
        status = {item['id']: item['status'] for item in merged['obligations']}
        expect(status == {'x.good': 'discharged', 'x.broken_passed': 'open', 'x.failed': 'open',
                          'x.stale': 'open', 'x.none': 'open'}, 'discharge: ' + str(status))
        good = next(item for item in merged['obligations'] if item['id'] == 'x.good')
        expect(good.get('tool') == 'GenMC' and good.get('level') == 'model-checked' and 'runs' in good,
               'a discharged obligation carries the run record')
        (root / 'model.c').write_text('int main(void) { return 1; }\n', encoding='utf-8')
        merged = json.loads(ic.deduced(project, declaration, json.dumps(obligations)))
        expect(all(item['status'] == 'open' for item in merged['obligations']), 'a changed source reopens it')

        # The class: a record keeps the hash of what its model copies, never of a whole source file, so a
        # change outside the copied steps keeps it and a change inside one reopens it.
        code = ('// A step.\nbool step(int* word) noexcept {\n    return __atomic_exchange_n(word, 1, 5) == 0;\n}\n\n'
                'void other() {\n    if (step(nullptr)) {\n    }\n}\n\n'
                'struct Shape final {\n    int field{0};\n};\ninline constexpr unsigned bit = 4;\n')
        (root / 'code.cpp').write_text(code, encoding='utf-8')
        names = ('code.cpp#step', 'code.cpp#Shape', 'code.cpp#bit')
        hashes = {name: ic.source_hash(root, name) for name in names}
        expect(all(value is not None for value in hashes.values()), 'each copied step is found: ' + str(hashes))
        expect(len(ic.cxx_definitions(code, 'step')) == 1, 'a call followed by a block is no definition')
        expect(ic.source_hash(root, 'code.cpp#missing') is None, 'a step the file does not define has no hash')
        edits = {
            'a comment above the step': code.replace('// A step.', '// The step, reworded.'),
            'another function': code.replace('if (step(nullptr))', 'if (!step(nullptr))'),
        }
        for what, edited in edits.items():
            (root / 'code.cpp').write_text(edited, encoding='utf-8')
            expect(ic.stale_sources(root, hashes) == [], what + ' leaves the record current')
        reopening = {
            'the step\'s body': (code.replace('== 0;', '!= 0;'), 'code.cpp#step'),
            'the type\'s fields': (code.replace('int field{0};', 'int field{1};'), 'code.cpp#Shape'),
            'the constant': (code.replace('bit = 4', 'bit = 8'), 'code.cpp#bit'),
        }
        for what, (edited, name) in reopening.items():
            (root / 'code.cpp').write_text(edited, encoding='utf-8')
            expect(ic.stale_sources(root, hashes) == [name], what + ' reopens ' + name)
        # A copied step that changed under an unchanged model is refused, not re-stamped.
        recorded = {'model.c': source_hash, 'code.cpp#step': hashes['code.cpp#step']}
        expect(ic.copied_steps_restamped(recorded, {'model.c': source_hash, 'code.cpp#step': '1' * 64}) ==
               ['code.cpp#step'], 'a step changed under an unchanged model is refused')
        expect(ic.copied_steps_restamped(recorded, {'model.c': '2' * 64, 'code.cpp#step': '1' * 64}) == [],
               'a step changed with its model is recorded')
        # The class: the copied steps are the model's own word (its `// copies:` lines), and only a change
        # to the model's code, never to its comments, lets a changed or new step be recorded.
        model = ('// copies: code.cpp#step, code.cpp#Shape\n'
                 'int main(void) {\n    // The step.\n    return 0;\n}\n')
        (root / 'copying.c').write_text(model, encoding='utf-8')
        (root / 'code.cpp').write_text(code, encoding='utf-8')
        expect(ic.check_sources(root, ['copying.c']) == ['copying.c', 'code.cpp#step', 'code.cpp#Shape'],
               'a model\'s copies lines name its steps: ' + str(ic.check_sources(root, ['copying.c'])))
        before = ic.code_hash(root, 'copying.c')
        (root / 'copying.c').write_text(model.replace('// The step.', '// The step, reworded at length.'),
                                        encoding='utf-8')
        expect(ic.code_hash(root, 'copying.c') == before, 'a comment is no change to the model\'s code')
        steps = {'copying.c': ic.source_hash(root, 'copying.c'), 'code.cpp#step': '1' * 64}
        expect(ic.copied_steps_restamped({'copying.c': '3' * 64, 'code.cpp#step': hashes['code.cpp#step']}, steps,
                                         {'copying.c': before}, {'copying.c': before}) == ['code.cpp#step'],
               'a reworded comment does not lift the refusal of a changed step')
        grown = {'copying.c': '3' * 64, 'code.cpp#step': hashes['code.cpp#step'], 'code.cpp#Shape': '4' * 64}
        expect(ic.copied_steps_restamped({'copying.c': '3' * 64, 'code.cpp#step': hashes['code.cpp#step']}, grown,
                                         {'copying.c': before}, {'copying.c': before}) == ['code.cpp#Shape'],
               'a step newly copied under unchanged model code is refused')
        expect(ic.copied_steps_restamped({'code.cpp#step': hashes['code.cpp#step']}, steps, {'copying.c': before},
                                         {'copying.c': '5' * 64}) == [],
               'a step changed with its model\'s code is recorded')
        marked = 'class STXLIB_CAPABILITY("lock") Marked final {\n    int word{0};\n};\n'
        expect(len(ic.cxx_definitions(marked, 'Marked')) == 1, 'a type with an attribute macro is found')

        # The class: a regeneration never drops a discharge in silence (guarded_levels). An obligation the
        # file records at a level that the new text leaves at none is refused unless stated, and a stated
        # fall stays in the file (dropped_from) until the obligation is at a level again.
        (root / 'proofs').mkdir(exist_ok=True)
        where = 'proofs/x.obligations.json'

        def document(levels: dict[str, str], dropped: dict[str, str] | None = None) -> str:
            items = []
            for name, level in levels.items():
                item = {'id': name, 'status': 'open' if level == 'none' else 'discharged', 'level': level}
                if dropped and name in dropped:
                    item['dropped_from'] = dropped[name]
                items.append(item)
            return json.dumps({'obligations': items}, indent=2) + '\n'

        (root / where).write_text(document({'x.a': 'model-checked', 'x.b': 'deduced', 'x.c': 'none'}),
                                  encoding='utf-8')
        fallen = document({'x.a': 'none', 'x.b': 'deduced', 'x.c': 'none'})
        drops: list[str] = []
        refused = json.loads(ic.guarded_levels(project, where, fallen, (), drops))
        expect(len(drops) == 1 and drops[0].startswith('x.a (') and 'model-checked -> none' in drops[0],
               'a fall to none is refused unless stated: ' + str(drops))
        drops = []
        stated = ic.guarded_levels(project, where, fallen, ('x.a',), drops)
        recorded = {item['id']: item.get('dropped_from') for item in json.loads(stated)['obligations']}
        expect(drops == [] and recorded == {'x.a': 'model-checked', 'x.b': None, 'x.c': None},
               'a stated fall is recorded as dropped_from: ' + str(recorded))
        expect(refused['obligations'][0].get('dropped_from') == 'model-checked', 'the refused text names it too')
        (root / where).write_text(stated, encoding='utf-8')
        drops = []
        again = ic.guarded_levels(project, where, fallen, (), drops)
        expect(drops == [] and again == stated, 'a recorded fall is kept, not refused again: ' + str(drops))
        drops = []
        back = ic.guarded_levels(project, where, document({'x.a': 'model-checked', 'x.b': 'deduced', 'x.c': 'none'}),
                                 (), drops)
        expect(drops == [] and all('dropped_from' not in item for item in json.loads(back)['obligations']),
               'back at its level, the fall is no longer recorded')
        # The control: a regeneration that keeps every level is written as given, nothing refused.
        (root / where).write_text(document({'x.a': 'model-checked', 'x.b': 'deduced', 'x.c': 'none'}),
                                  encoding='utf-8')
        drops = []
        kept = document({'x.a': 'deduced', 'x.b': 'deduced', 'x.c': 'none'})
        expect(ic.guarded_levels(project, where, kept, (), drops) == kept and drops == [],
               'a change between levels, or none to none, is no fall')
    if failures:
        return 1
    print('ic_model_checks_tests: passed')
    return 0


if __name__ == '__main__':
    sys.exit(main())
