#!/usr/bin/env python3
"""Tests of STXlib's IC declarations (tools/ic/project.toml) and its use of tools/ic_declarations.py.

Usage: python3 -I tests/check_ic_declarations_tests.py <repository root>

The tool is template_harness's harness/ic_declarations.py, kept identical
here; its own suite is harness/test_ic_declarations.py there (the clause
language, the declaration, the outputs, the exit codes). These cases check
STXlib's declarations, phase IC1 of the IC study (notes, gui_forms branch,
planning/stages/IC-integrity-constraints/STUDY.md): the allocator, the
containers and the files.
Properties:
  I1  every declaration loads, every output it generates is current, and
      every generated predicate is called (the tool's check, exit 0);
  I2  the components IC1 covers are declared: stx_minmallocpp and memory
      (the allocator), Vector, Buffer, FrozenMap and FrozenTextMap (the
      containers), File and the whole-file operations (the files);
  I3  each requirement a declaration states is checked through its generated
      predicate: every STXLIB_REQUIRE in vector.hpp and buffer.hpp, and the
      positional requirements of frozen_map.cpp, call detail::ic::;
  I4  each requirement's message is spelled once, in its generated checks
      header: no source the declaration names repeats the literal, so the
      message and the condition cannot drift apart;
  I5  every refusal of the files component that is a clause (positioned
      offsets, set_size) is the generated predicate, and the old
      hand-written limit is gone from files.cpp;
  I6  the contract lines in the headers are the generator's: each declared
      call with something to declare has `// ic:` lines directly above its
      first declaration line (or above its template line), in its class;
  I7  the IC-full components are declared (AtomicPool, Thread, Mutex,
      GlyphStore, Plan64, Plan32) and their refusals that are clauses are
      the generated predicates in their sources;
  I8  every declaration has an [engine] table (IC2), every one drives at
      least one call, and each call it does not drive says why;
  I9  the deductions (IC4, tools/ic_deduce.py) are current, the allocator's
      four page-count lemmas are discharged, and a discharged obligation is
      recorded as such in its obligations file;
  I10 the deducer refutes what does not follow: a page-count lemma with a
      wrong conclusion, a subtraction no conjunct guards;
  I11 the gate file lists every declared component;
  I12 the deducer follows the sources soundly: a selector helper is read
      only when its body just picks predicates, a switch is fixed only by a
      literal, an output reset and a read-only check may precede a guard
      but a write may not, a unary star on an untouched value is a
      dereference and a product is not;
  I13 page_protocol is an invariant kept by every step: word identities are
      decided bit by bit (a partition the owner's release breaks without the
      block being held is not proved), and dropping a step, or a step's
      lemma for a word a cited write changes, leaves it open;
  I14 every obligation in proofs/ic is discharged or names what covers it
      (the engine's blocks or tests) and why the deducer does not reach it,
      and every obligation the deducer leaves open belongs to one of four
      kinds, each told by what the deducer says of it: a refusal that is
      the host's (File's reads in writing or appending, which must stay
      open), an identity that is an address (memory's and the allocator's,
      which must stay open), a stated obligation a model check in
      tools/ic/model_checks.toml covers (every such check's obligation is
      open to the deducer), or one of the few the readers do not reach,
      each listed with what covers it;
  I15 the typestate reader (tools/ic_typestate.py) is sound on what it
      reads: a state's condition decides a guard (equality's laws: terms
      equal to distinct constants are unequal), a refusal that writes first
      is not discharged, a transition that does not write its state is not,
      a loop that writes a state member and an opaque call given a state
      member stop it, and the Mutex's requirements hold only in the build
      that checks them;
  I16 a recorded model-checker run (tools/ic_record_run.py) ends as fail
      only on the tool's own report of a violation: a usage error, a crash
      or a missing tool ends as error, which matches no expectation, so a
      broken variant cannot be satisfied by the tool not running, by a
      different assertion than the one named, or by another exit status
      than the check's failing_status; and every run in
      tools/ic/model_checks.toml that expects a failure names the assertion
      it must trip, GenMC's checks require its status 42, and GenMC's
      compiler arguments follow "--" (GenMC 0.20).
  I17 a deduction proved against an older text of a source does not
      discharge, and says so: the obligation names the file and tells to
      run ic_deduce first, and a run warns once on stderr naming the stale
      files (a regeneration run in the wrong order reopened nine Vector
      entry checks silently, 2026-11-29); with the recorded hashes current
      nothing is stale and nothing is warned.
"""

import importlib.util
import io
import pathlib
import re
import sys
import tomllib
from contextlib import redirect_stderr, redirect_stdout

failures: list[str] = []
cases: int = 0


def check(condition: bool, label: str) -> None:
    global cases
    cases = cases + 1
    if not condition:
        failures.append(label)


def load_tool(root: pathlib.Path):
    path = root / 'tools' / 'ic_declarations.py'
    spec = importlib.util.spec_from_file_location('ic_declarations', path)
    module = importlib.util.module_from_spec(spec)
    sys.modules['ic_declarations'] = module
    spec.loader.exec_module(module)
    return module


def whole_check(tool, root: pathlib.Path) -> None:
    output = io.StringIO()
    with redirect_stdout(output):
        status = tool.run('check', root / 'tools' / 'ic' / 'project.toml', root)
    check(status == 0, 'I1 the declarations and their outputs are current: ' + output.getvalue().strip())


def declarations_of(tool, root: pathlib.Path) -> list:
    project = tool.load_project(root / 'tools' / 'ic' / 'project.toml', root)
    loaded = [tool.load_declaration(root, relative) for relative in tool.declaration_paths(project)]
    return loaded


def coverage(declarations: list) -> None:
    keys = {declaration.manifest_key() for declaration in declarations}
    wanted = ('stxlib::stx_minmallocpp', 'stxlib::memory', 'stxlib::Vector', 'stxlib::Buffer', 'stxlib::FrozenMap',
              'stxlib::FrozenTextMap', 'stxlib::File')
    for key in wanted:
        check(key in keys, 'I2 ' + key + ' is declared')
    files = next(declaration for declaration in declarations if declaration.manifest_key() == 'stxlib::File')
    free = {call.name for call in files.calls if call.kind == 'free'}
    check({'read_file', 'write_file', 'list_directory'} <= free, 'I2 the whole-file operations are declared')
    check(files.states == ('closed', 'reading', 'writing', 'appending'), 'I2 File declares its four states')


def requirements_checked(root: pathlib.Path) -> None:
    for relative in ('include/stxlib/vector.hpp', 'include/stxlib/buffer.hpp'):
        text = (root / relative).read_text(encoding='utf-8')
        sites = [line for line in text.split('\n') if 'STXLIB_REQUIRE(' in line]
        check(bool(sites), 'I3 ' + relative + ' has requirements')
        for line in sites:
            check('detail::ic::' in line, 'I3 ' + relative + ' checks through its declaration: ' + line.strip())
    frozen = (root / 'src' / 'algorithms' / 'frozen_map.cpp').read_text(encoding='utf-8')
    for name in ('FrozenMap::key_at', 'FrozenMap::value_at', 'FrozenTextMap::key_at', 'FrozenTextMap::value_at'):
        check(name + ': index out of range"' not in frozen, 'I3 ' + name + ' checks through its declaration')


def messages_once(tool, root: pathlib.Path, declarations: list) -> None:
    for declaration in declarations:
        if declaration.checks is None:
            continue
        sources = set(declaration.checks.used_in) | {declaration.header}
        texts = {path: (root / path).read_text(encoding='utf-8') for path in sources}
        checks_text = (root / declaration.checks.path).read_text(encoding='utf-8')
        for call in declaration.calls:
            for requirement in call.requires:
                if not requirement.message:
                    continue
                literal = '"' + requirement.message + '"'
                check(literal in checks_text, 'I4 ' + requirement.check + "'s message is in its checks header")
                for path, text in texts.items():
                    code = '\n'.join(line for line in text.split('\n')
                                     if not line.lstrip().startswith(tool.COMMENT_PREFIX))
                    check(literal not in code, 'I4 ' + path + ' does not repeat ' + literal)


def files_refusals(root: pathlib.Path) -> None:
    text = (root / 'src' / 'core' / 'files.cpp').read_text(encoding='utf-8')
    for name in ('admits_read_at_offset', 'admits_write_at_extent', 'admits_set_size_bytes'):
        check(re.search(r'detail::ic::files::' + name + r'\(', text) is not None, 'I5 files.cpp calls ' + name)
    check('largest_offset' not in text, 'I5 the hand-written largest_offset is gone from files.cpp')


def contract_lines(tool, root: pathlib.Path, declarations: list) -> None:
    for declaration in declarations:
        lines = (root / declaration.header).read_text(encoding='utf-8').split('\n')
        anchors = [index for index, line in enumerate(lines)
                   if declaration.anchor and line.strip().startswith(declaration.anchor)]
        start = anchors[0] if anchors else 0
        for call in declaration.calls:
            wanted = call.declarations[0].strip()
            found = [index for index, line in enumerate(lines) if index >= start and line.strip().startswith(wanted)]
            check(len(found) >= 1, 'I6 ' + declaration.header + ' declares ' + call.name)
            if not found:
                continue
            index = found[0]
            above = index - 1
            if above >= 0 and tool.TEMPLATE_LINE.match(lines[above]):
                above = above - 1
            # A call with nothing to declare gets no lines (the generator
            # writes none when call_sentences is empty).
            if not tool.call_sentences(declaration, call):
                continue
            check(above >= 0 and lines[above].lstrip().startswith(tool.COMMENT_PREFIX),
                  'I6 ' + declaration.manifest_key() + '::' + call.name + ' has its contract lines')


def full_components(declarations: list, root: pathlib.Path) -> None:
    keys = {declaration.manifest_key() for declaration in declarations}
    for key in ('stxlib::AtomicPool', 'stxlib::Thread', 'stxlib::Mutex', 'stxlib::glyphs::GlyphStore',
                'stxlib::fft::Plan64', 'stxlib::fft::Plan32'):
        check(key in keys, 'I7 ' + key + ' is declared')
    sites = {
        'src/core/thread_pool.cpp': ('admits_create_some_threads', 'admits_create_thread_limit',
                                     'admits_batch_task_limit', 'admits_begin_some_tasks'),
        'src/core/threads.cpp': ('admits_start_entry', 'admits_start_stack'),
        'src/algorithms/glyphs/glyph_store.cpp': ('admits_glyph_index',),
        'src/algorithms/fft/plan.cpp': ('fft_plan64::admits_make_mode',
                                        # plan.cpp's transfer check names these through the
                                        # aliases plan64 and plan32.
                                        'plan64::admits_rfft_input', 'plan32::admits_irfft_output'),
    }
    for path, names in sites.items():
        text = (root / path).read_text(encoding='utf-8')
        for name in names:
            check(name + '(' in text, 'I7 ' + path + ' calls ' + name)
    plan = (root / 'src' / 'algorithms' / 'fft' / 'plan.cpp').read_text(encoding='utf-8')
    check('known_mode' not in plan and 'minimum_size' not in plan, 'I7 fft make states its clauses once')
    for name in ('glyph_face.cpp', 'glyph_shape.cpp'):
        text = (root / 'src' / 'algorithms' / 'glyphs' / name).read_text(encoding='utf-8')
        check('<< 24' not in text, 'I7 ' + name + ' takes the glyph size bound from font_reader.hpp')


def engine_tables(tool, root: pathlib.Path, declarations: list) -> None:
    project = tool.load_project(root / 'tools' / 'ic' / 'project.toml', root)
    check(project.engine is not None, 'I8 the project names the engine')
    if project.engine is None:
        return
    _, summaries = tool.engine_outputs(project, declarations)
    components = {summary.component for summary in summaries}
    check(len(components) == len(declarations), 'I8 every declaration has an engine summary')
    for summary in summaries:
        if summary.component == 'stxlib::Context':
            skipped = {name for name, _ in summary.skipped}
            check('cancel' not in skipped and '*' not in skipped, 'I8 stxlib::Context drives cancel')
        check(summary.legal_blocks > 0, 'I8 ' + summary.component + ' has engine blocks')
        check(summary.driven > 0, 'I8 ' + summary.component + ' drives a call')
        for name, reason in summary.skipped:
            check(bool(reason.strip()), 'I8 ' + summary.component + ' ' + name + ' says why it is not driven')


def load_deducer(root: pathlib.Path):
    path = root / 'tools' / 'ic_deduce.py'
    spec = importlib.util.spec_from_file_location('ic_deduce', path)
    module = importlib.util.module_from_spec(spec)
    sys.modules['ic_deduce'] = module
    spec.loader.exec_module(module)
    return module


def deductions(tool, root: pathlib.Path) -> None:
    deducer = load_deducer(root)
    output = io.StringIO()
    with redirect_stdout(output):
        status = deducer.run('check', root / 'tools' / 'ic' / 'project.toml', root)
    check(status == 0, 'I9 the deductions are current: ' + output.getvalue().strip())
    import json
    document = json.loads((root / 'proofs' / 'ic' / 'deductions.json').read_text(encoding='utf-8'))
    discharged = {item['id'] for item in document['deductions']}
    for name in ('page_count_take', 'page_count_release', 'page_count_collect', 'page_count_made'):
        check('stxlib.stx_minmallocpp.' + name in discharged, 'I9 the allocator lemma ' + name + ' is discharged')
    allocator = json.loads((root / 'proofs' / 'ic' / 'allocator.obligations.json').read_text(encoding='utf-8'))
    statuses = {item['id']: item['status'] for item in allocator['obligations']}
    check(statuses.get('stxlib.stx_minmallocpp.page_count_take') == 'discharged',
          'I9 a discharged lemma is recorded in its obligations file')
    proved, _ = deducer.lemma(('sum + live == capacity', 'word != 0',
                               'sum_after == sum - pop(word) + pop(word & (word - 1))', 'live_after == live + 1'),
                              'sum_after + live_after == capacity + 1')
    check(not proved, 'I10 a wrong page-count conclusion is not proved')
    proved, _ = deducer.lemma(('sum + live == capacity', 'sum_after == sum - pop(known) + pop(known | bit)',
                               'live_after == live - 1', 'single_bit(bit)'), 'sum_after + live_after == capacity')
    check(not proved, 'I10 pop(a | b) is not split without the words being disjoint')
    clause = tool.parse_clause('length <= count - first')
    failures = deducer.exact_failures(clause, {'length': 'usize', 'count': 'usize', 'first': 'usize'}, {})
    check(bool(failures), 'I10 an unguarded subtraction is not exact')
    clause = tool.parse_clause('first <= count and length <= count - first')
    failures = deducer.exact_failures(clause, {'length': 'usize', 'count': 'usize', 'first': 'usize'}, {})
    check(not failures, 'I10 a subtraction its conjunct guards is exact')


def source_following(root: pathlib.Path) -> None:
    deducer = load_deducer(root)
    import json
    document = json.loads((root / 'proofs' / 'ic' / 'deductions.json').read_text(encoding='utf-8'))
    opened = {item['id']: item for item in document['open']}
    # The host's refusals: File's reads refuse a handle opened for writing or
    # appending from inside the host call, which the deducer does not read.
    host_refusals = {'stxlib.file.read.outside.writing', 'stxlib.file.read.outside.appending',
                     'stxlib.file.read_at.outside.writing', 'stxlib.file.read_at.outside.appending'}
    # The identities that are addresses: a stale one is an address no live
    # block starts at, not a state of an object.
    address_identities = {'stxlib.memory.identity', 'stxlib.stx_minmallocpp.identity'}
    # Discharged by a recorded model-checker run, not a deduction (STXC F2).
    model_checked = {item['id'] for item in tomllib.loads(
        (root / 'tools' / 'ic' / 'model_checks.toml').read_text(encoding='utf-8')).get('check', [])}
    # What the readers do not reach, each covered elsewhere.
    reader_limits = {
        # The I/O layer's StreamId is a slot and a generation, not a state of the Loop: covered by
        # tests/io_tests.cpp identities (the declaration's identity.tested).
        'stxlib.io.loop.identity',
        # The typestate reader does not parse a ref-qualified definition (Loop& loop() &): covered by the
        # engine's misuse block for LoopThread::loop in empty.
        'stxlib.io.loopthread.loop.outside.empty',
        # The reader does not enter a move constructor, so it cannot see the moved-from loop_ become empty:
        # covered by the engine's legal blocks for stop and join, which compare the state after each
        # (LoopThread::running; Stopping's join in empty answers not_joinable).
        'stxlib.io.loopthread.stop.moves',
        'stxlib.io.stopping.join.moves',
        # Context declares no represents table (its end is an atomic and a chain of parents): covered by the
        # engine's legal blocks for cancel, which observe the state after it through done.
        'stxlib.context.cancel.moves',
    }
    for name in sorted(host_refusals):
        item = opened.get(name)
        check(item is not None and item.get('declaration') == 'include/stxlib/files.ic.toml'
              and 'the declared refusal would be the host\'s' in item.get('why', ''),
              'I14 ' + name + ' stays open as the host\'s refusal')
    for name in sorted(address_identities):
        item = opened.get(name)
        check(item is not None and 'a stale identity here is an address' in item.get('why', ''),
              'I14 ' + name + ' stays open as an address identity')
    for name in sorted(model_checked):
        item = opened.get(name)
        check(item is not None and item.get('why') == 'stated in words only (no given and shows)',
              'I14 ' + name + ' is a stated obligation the deducer leaves to its model check')
    known = host_refusals | address_identities | model_checked | reader_limits
    for name in sorted(opened):
        check(name in known, 'I14 ' + name + ' is open but is no host refusal, address identity, model-checked '
              'obligation or listed reader limit: ' + opened[name].get('why', ''))
    every = []
    for path in sorted((root / 'proofs' / 'ic').glob('*.obligations.json')):
        every.extend(json.loads(path.read_text(encoding='utf-8'))['obligations'])
    for item in every:
        if item['status'] == 'discharged':
            continue
        check(bool(item.get('covered_by')) and bool(item.get('not_deduced')),
              'I14 ' + item['id'] + ' is open without what covers it and why it is not deduced')
    check(len(every) == len(document['deductions']) + len(document['open']),
          'I14 the deducer attempts every obligation (' + str(len(every)) + ' in proofs/ic)')
    lines = ['[[nodiscard]] bool pick(const u8 mode, const bool wide) noexcept {',
             '    const bool result = wide ? ::n::w::admits_a(mode)',
             '                             : ::n::s::admits_a(mode);',
             '    return result;',
             '}',
             '[[nodiscard]] bool bad(const u8 mode, const bool wide) noexcept {',
             '    counter = counter + 1;',
             '    return wide ? ::n::w::admits_a(mode) : ::n::s::admits_a(mode);',
             '}']
    selector = deducer.selector_of(lines, 0)
    check(selector is not None and selector.picks == {(False,): 'n::s::admits_a', (True,): 'n::w::admits_a'},
          'I12 a selector helper picks its predicates by its switch')
    check(deducer.selector_of(lines, 5) is None, 'I12 a helper that writes is not a selector')
    check(deducer.selector_value('precision == Precision::float64', [('Precision', 'precision')],
                                 ['Precision::float32']) is False, 'I12 a switch compared with an enum literal')
    check(deducer.selector_value('wide', [('bool', 'wide')], ['flag']) is None,
          'I12 a switch that is not a literal is not fixed')
    body = ['void check(const State& s) noexcept {', '    if (s.a != 0) return;', '    fail_fast(record);', '}',
            'void touch(State& s) noexcept {', '    s.a = 1;', '}',
            'OperationStatus Thing::go(const u32 x, Out& out) noexcept {', '    out = Out{};', '    check(state);',
            '    touch(state);', '    if (!admits_x(x)) return no;', '}']
    clean, offending, notes = deducer.precedes_cleanly(body, 11)
    check(not clean and offending == 'touch(state)', 'I12 a call that writes may not precede a guard')
    check(len(notes) == 2, 'I12 an output reset and a read-only check may precede a guard')
    check(deducer.unary_star('const u64 x = *value;', 'value'), 'I12 a unary star dereferences')
    check(not deducer.unary_star('const u64 x = a * value;', 'value'), 'I12 a product is not a dereference')


def page_invariant(tool, root: pathlib.Path, declarations: list) -> None:
    import dataclasses
    deducer = load_deducer(root)
    partition = ('H & F == 0', 'H & R == 0', 'F & R == 0', '(H | F | R) == M')
    proved, _ = deducer.lemma(partition + ('b & H == b', 'F_after == F | b', 'H_after == H & ~b', 'R_after == R'),
                              '(H_after | F_after | R_after) == M')
    check(proved, 'I13 the owner\'s release of a held block keeps the partition')
    proved, _ = deducer.lemma(partition + ('F_after == F | b', 'H_after == H & ~b', 'R_after == R'),
                              '(H_after | F_after | R_after) == M')
    check(not proved, 'I13 without the block held the partition is not proved')
    allocator = [item for item in declarations if item.path.endswith('allocator.ic.toml')][0]
    records, _ = deducer.deduce_declaration(root, allocator)
    discharged = {record.identifier: record for record in records}
    prefix = allocator.manifest_key().replace('::', '.').lower()
    stated = {prefix + '.' + item.identifier: item for item in allocator.obligations}
    protocol = [item for item in allocator.obligations if item.identifier == 'page_protocol'][0]
    held, _, _, _ = deducer.invariant_kept(root, prefix, protocol, discharged, stated)
    check(held, 'I13 page_protocol is kept by its steps')
    without_scan = dataclasses.replace(protocol, composes=tuple(entry for entry in protocol.composes
                                                                if not entry.startswith('scan')))
    held, _, _, _ = deducer.invariant_kept(root, prefix, without_scan, discharged, stated)
    check(not held, 'I13 a write no step cites leaves the invariant open')
    without_summary = dataclasses.replace(protocol, composes=tuple(entry.replace(', summary_take', '')
                                                                   for entry in protocol.composes))
    held, _, _, _ = deducer.invariant_kept(root, prefix, without_summary, discharged, stated)
    check(not held, 'I13 a step that changes a word its lemmas do not describe leaves the invariant open')


def typestate_reading(tool, root: pathlib.Path, declarations: list) -> None:
    import dataclasses
    deducer = load_deducer(root)
    states = sys.modules['ic_typestate']
    reading = states.parse('handle_ != closed && mode_ == FileMode::read')
    check(states.decide(states.parse('handle_ == closed'), [reading]) == 'false',
          'I15 a state decides a guard on it')
    check(states.decide(states.parse('mode_ == FileMode::append'), [reading]) == 'false',
          'I15 a member equal to one enumerator is not another')
    check(states.decide(states.parse('font_bytes_ == font.bytes.data()'),
                        [states.parse('font_bytes_ == nullptr'), states.parse('font.bytes.data() != nullptr')])
          == 'false', 'I15 equality joins terms and splits none taken unequal')
    check(states.decide(states.parse('a_ == 1'), [states.parse('b_ == 1')]) == 'unknown',
          'I15 what the givens do not fix is unknown')
    source = '\n'.join([
        'class Box final {', 'public:', '    bool open() const noexcept { return held_ != nullptr; }',
        '    u8* held_{nullptr};', '};',
        'OperationStatus Box::take() noexcept {', '    count_ = count_ + 1;',
        '    if (!open()) return OperationStatus::failure(ErrorRecord::make(ErrorKind::disposed, op));',
        '    return OperationStatus::success();', '}',
        'OperationStatus Box::give() noexcept {',
        '    if (!open()) return OperationStatus::failure(ErrorRecord::make(ErrorKind::disposed, op));',
        '    return OperationStatus::success();', '}',
        'OperationStatus Box::shut() noexcept {', '    if (!open()) return OperationStatus::success();',
        '    return OperationStatus::success();', '}',
        'void Box::spin() noexcept {', '    for (u32 i = 0; i < 4; ++i) held_ = nullptr;', '}',
        'void Box::hand() noexcept {', '    backend::forget(held_);', '}',
        'u8* Box::drop() noexcept {', '    u8* const result = held_;', '    held_ = nullptr;', '    return result;',
        '}'])
    view = states.View('Box', {'closed': 'held_ == nullptr', 'open': 'held_ != nullptr'}, [], {}, [],
                       {'box.cpp': states.preprocessed(source, ())}, ())
    refusal = tool.refusal_of('failure:disposed', 'test')
    outcome = states.typestate_refusal(view, 'give', 'closed', refusal, 'stxlib::HostCode', deducer.case_mapping)
    check(outcome.held, 'I15 a guard on the state that returns the declared failure is a typestate refusal')
    outcome = states.typestate_refusal(view, 'take', 'closed', refusal, 'stxlib::HostCode', deducer.case_mapping)
    check(not outcome.held, 'I15 a refusal after a write is not discharged')
    outcome = states.typestate_refusal(view, 'give', 'open', refusal, 'stxlib::HostCode', deducer.case_mapping)
    check(not outcome.held, 'I15 a call that succeeds in a state does not refuse there')
    outcome = states.transition(view, 'shut', ('open',), 'closed')
    check(not outcome.held, 'I15 a transition that does not write its state is not discharged')
    outcome = states.transition(view, 'spin', ('open',), 'closed')
    check(not outcome.held and 'loop' in outcome.why, 'I15 a loop that writes a state member stops the reader')
    outcome = states.transition(view, 'hand', ('open',), 'closed')
    check(not outcome.held and 'touches' in outcome.why, 'I15 an opaque call given a state member stops it')
    outcome = states.transition(view, 'drop', ('open',), 'closed')
    check(outcome.held, 'I15 a member that returns a pointer is read: ' + outcome.why)
    mutex = [item for item in declarations if item.path.endswith('/mutex.ic.toml')][0]
    check(states.unmarked('((x & m) | (v)) & ~m') == 'v & ~m', 'I15 a mark kept beside a new value masks off')
    check(states.unmarked('((x & n) | (v)) & ~m').startswith('('), 'I15 a value beside another mark keeps its brackets')
    check(states.unmarked('(x & n) | (v & ~m)') == '(x & n) | (v & ~m)', 'I15 a mark cleared inside a value stays there')
    check(states.unmarked('((x & m) | (0)) & ~m') == '0', 'I15 zero beside a kept mark is zero')
    checked = deducer.typestate_view(root, mutex)
    held = tool.refusal_of('requirement', 'test')
    outcome = states.typestate_refusal(checked, 'lock', 'held', held, 'stxlib::HostCode', deducer.case_mapping)
    check(outcome.held, 'I15 lock in held ends the process in the build that checks locks')
    unchecked = dataclasses.replace(checked, texts={path: states.preprocessed((root / path).read_text(
        encoding='utf-8'), ()) for path in checked.texts}, build=())
    outcome = states.typestate_refusal(unchecked, 'lock', 'held', held, 'stxlib::HostCode', deducer.case_mapping)
    check(not outcome.held, 'I15 without the lock checks lock in held is not a refusal')


def model_check_runs(root: pathlib.Path) -> None:
    path = root / 'tools' / 'ic_record_run.py'
    spec = importlib.util.spec_from_file_location('ic_record_run', path)
    recorder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(recorder)
    passing = 'No errors were detected'
    generic = ['Assertion violation']
    named = ['Assertion violation: live == 0']
    tripped = 'Assertion violation: live == 0\n*** Estimation unsuccessful.'
    check(recorder.ended_as(0, passing + '\nNumber of complete executions explored: 152', passing, named, 42) == 'pass',
          'I16 a clean run passes')
    check(recorder.ended_as(42, tripped, passing, named, 42) == 'fail', 'I16 the named assertion with status 42 fails')
    check(recorder.ended_as(42, tripped, passing, generic, 42) == 'fail', 'I16 any assertion fails on the generic text')
    check(recorder.ended_as(42, 'Assertion violation: atomic_load(&freed) == 1\n*** Estimation unsuccessful.',
                            passing, named, 42) == 'error', 'I16 another assertion than the named one is an error')
    check(recorder.ended_as(1, tripped, passing, named, 42) == 'error',
          'I16 the named assertion with another exit status is an error')
    check(recorder.ended_as(1, tripped, passing, named) == 'fail', 'I16 without a failing_status any status may fail')
    usage = 'genmc: Unknown command line argument \'-DSCENARIO=1\''
    check(recorder.ended_as(1, usage, passing, generic, 42) == 'error',
          'I16 a usage error is an error, not a failure')
    check(recorder.ended_as(0, '', passing, generic, 42) == 'error', 'I16 a run that prints nothing is an error')
    check(recorder.ended_as(-11, 'Segmentation fault', passing, generic, 42) == 'error', 'I16 a crash is an error')
    check(recorder.texts_of('a') == ['a'] and recorder.texts_of(['a', 'b']) == ['a', 'b']
          and recorder.texts_of(None) == [],
          'I16 a failing_text is a string or a list')
    spec_text = (root / 'tools' / 'ic' / 'model_checks.toml').read_text(encoding='utf-8')
    loaded = tomllib.loads(spec_text)
    for item in loaded.get('check', []):
        runs = item.get('runs', [])
        for run in runs:
            if run.get('expect') == 'fail':
                texts = recorder.texts_of(run.get('failing_text'))
                # GenMC reports "Assertion violation: <text>"; ESBMC reports the
                # assertion's own text under "Violated property:".
                worded = item.get('tool') != 'GenMC' or all(str(text).startswith('Assertion violation: ')
                                                              for text in texts)
                check(texts != [] and worded,
                      'I16 ' + ' '.join(run.get('command', [])) + ' names the assertion it must trip')
        if any(run.get('expect') == 'fail' for run in runs) and item.get('tool') == 'GenMC':
            check(item.get('failing_status') == 42, 'I16 ' + str(item.get('id')) + ' requires GenMC\'s status 42')
        for run in runs:
            command = run.get('command', [])
            if command and command[0] == 'genmc':
                # GenMC's own options (each --name) come before --, the
                # compiler's after it, ending with the model's source.
                separator = command.index('--') if '--' in command else 0
                options = command[1:separator]
                arguments = command[separator + 1:] if separator else []
                check(separator > 0 and all(option.startswith('--') for option in options),
                      'I16 ' + ' '.join(command) + ' gives GenMC only its own options before --')
                check(bool(arguments) and arguments[-1].endswith('.c') and (root / arguments[-1]).is_file()
                      and all(argument.startswith('-D') or argument.startswith('-I') for argument in arguments[:-1]),
                      'I16 ' + ' '.join(command) + ' passes the compiler arguments and the model after --')


def stale_deductions(tool, root: pathlib.Path, declarations: list) -> None:
    import dataclasses
    import json
    import tempfile
    config = root / 'tools' / 'ic' / 'project.toml'
    project = tool.load_project(config, root)
    vector = [item for item in declarations if item.path.endswith('/vector.ic.toml')][0]
    source = 'include/stxlib/vector.hpp'
    errors = io.StringIO()
    with redirect_stderr(errors), redirect_stdout(io.StringIO()):
        current = []
        text = tool.deduced(project, vector, tool.obligations_text(project, vector), current)
        tool.run('check', config, root)
    check(not current, 'I17 with the recorded hashes current no deduction is stale: ' + ', '.join(current))
    check('WARNING deductions' not in errors.getvalue(),
          'I17 a current run warns of no deduction: ' + errors.getvalue().strip())
    statuses = {item['id']: item for item in json.loads(text)['obligations']}
    identity = 'stxlib.vector.element.requires.element_index'
    check(statuses[identity]['status'] == 'discharged', 'I17 ' + identity + ' is discharged against the current text')
    document = json.loads((root / 'proofs' / 'ic' / 'deductions.json').read_text(encoding='utf-8'))
    for record in document['deductions']:
        if source in record.get('sources', {}):
            record['sources'][source] = '0' * 64
    with tempfile.TemporaryDirectory() as directory:
        older = pathlib.Path(directory) / 'deductions.json'
        older.write_text(json.dumps(document), encoding='utf-8')
        aged = dataclasses.replace(project, deductions=str(older))
        stale = []
        text = tool.deduced(aged, vector, tool.obligations_text(aged, vector), stale)
        check(stale == [source], 'I17 the stale source is reported: ' + ', '.join(stale))
        items = json.loads(text)['obligations']
        # The obligations the older hashes reopen: their fall is stated, as a regeneration must state it
        # (guarded_levels), so the run reaches the warning instead of refusing the drop.
        reopened = tuple(entry['id'] for entry in items if 'older source' in entry.get('not_deduced', ''))
        item = [entry for entry in items if entry['id'] == identity][0]
        reason = item.get('not_deduced', '')
        check(item['status'] == 'open', 'I17 a deduction against an older text does not discharge')
        check('older source' in reason and source in reason and 'run ic_deduce first' in reason,
              'I17 the open obligation says why: ' + reason)
        aged_config = pathlib.Path(directory) / 'project.toml'
        # The line is given through a function: as a replacement string re.sub would read the backslashes
        # of a Windows path (json.dumps doubles them) as escapes, leaving TOML a \U it cannot parse.
        line = 'deductions = ' + json.dumps(str(older))
        aged_config.write_text(re.sub(r'(?m)^deductions = .*$', lambda _: line,
                                      config.read_text(encoding='utf-8')), encoding='utf-8')
        errors = io.StringIO()
        with redirect_stderr(errors), redirect_stdout(io.StringIO()):
            status = tool.run('check', aged_config, root, reopened)
        warnings = [line for line in errors.getvalue().splitlines() if line.startswith('WARNING deductions')]
        check(status == 1, 'I17 a check against older deductions finds the obligations file stale')
        check(len(warnings) == 1 and source in warnings[0] and 'ic_deduce' in warnings[0],
              'I17 one stderr warning names the stale file: ' + errors.getvalue().strip())


def stale_models(tool, root: pathlib.Path, declarations: list) -> None:
    """I18: a recorded model check run against an older text is reported as a model check to run again
    (ic_record_run), never as a deduction ic_deduce could renew; the control is I17's stale deduction,
    which goes to the deductions' list."""
    import dataclasses
    import json
    import tempfile
    config = root / 'tools' / 'ic' / 'project.toml'
    project = tool.load_project(config, root)
    if not project.model_checks:
        check(False, 'I18 the project records model checks')
        return
    document = json.loads((root / project.model_checks).read_text(encoding='utf-8'))
    by_path = {item.path: item for item in declarations}
    chosen = None
    for record in document['checks']:
        declaration = by_path.get(record.get('declaration'))
        if declaration is not None and record.get('sources'):
            chosen = (record, declaration)
            break
    if chosen is None:
        check(False, 'I18 a model check names a declaration and sources')
        return
    record, declaration = chosen
    source = sorted(record['sources'])[0]
    record['sources'][source] = '0' * 64
    with tempfile.TemporaryDirectory() as directory:
        older = pathlib.Path(directory) / 'model_checks.json'
        older.write_text(json.dumps(document), encoding='utf-8')
        aged = dataclasses.replace(project, model_checks=str(older))
        deductions_stale = []
        models_stale = []
        with redirect_stderr(io.StringIO()), redirect_stdout(io.StringIO()):
            text = tool.deduced(aged, declaration, tool.obligations_text(aged, declaration), deductions_stale,
                                models_stale)
        named = [entry for entry in models_stale if entry.startswith(str(record['id']) + ':')]
        check(len(named) == 1 and source in named[0], 'I18 the stale model check is reported: ' + ', '.join(models_stale))
        check(source not in deductions_stale, 'I18 a stale model check is not a stale deduction: ' +
              ', '.join(deductions_stale))
        item = [entry for entry in json.loads(text)['obligations'] if entry['id'] == record['id']]
        reason = item[0].get('not_deduced', '') if item else ''
        check(bool(item) and item[0]['status'] == 'open' and 'ic_record_run' in reason and 'ic_deduce' not in reason,
              'I18 the open obligation names the model run: ' + reason)


def gate_file(root: pathlib.Path, declarations: list) -> None:
    text = (root / 'proofs' / 'ic' / 'GATE.md').read_text(encoding='utf-8')
    for declaration in declarations:
        check('| ' + declaration.manifest_key() + ' |' in text, 'I11 the gate lists ' + declaration.manifest_key())


def main() -> int:
    if len(sys.argv) != 2:
        print('usage: check_ic_declarations_tests.py <repository root>')
        return 2
    root = pathlib.Path(sys.argv[1]).resolve()
    tool = load_tool(root)
    whole_check(tool, root)
    declarations = declarations_of(tool, root)
    coverage(declarations)
    requirements_checked(root)
    messages_once(tool, root, declarations)
    files_refusals(root)
    contract_lines(tool, root, declarations)
    full_components(declarations, root)
    engine_tables(tool, root, declarations)
    deductions(tool, root)
    source_following(root)
    page_invariant(tool, root, declarations)
    typestate_reading(tool, root, declarations)
    stale_deductions(tool, root, declarations)
    stale_models(tool, root, declarations)
    gate_file(root, declarations)
    model_check_runs(root)
    for label in failures:
        print('FAILED: ' + label)
    print(f'IC declaration tests: {cases - len(failures)} of {cases} passed')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
