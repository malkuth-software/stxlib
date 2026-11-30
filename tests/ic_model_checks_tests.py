#!/usr/bin/env python3
"""tools/ic_declarations.py's merge of recorded model-checker runs (STXC F2):
a record counts only when every run ended as expected, and a counted record
discharges an obligation only while its declaration and source hashes are
current. Works on a temporary project; never touches proofs/ic."""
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
    if failures:
        return 1
    print('ic_model_checks_tests: passed')
    return 0


if __name__ == '__main__':
    sys.exit(main())
