"""Mutation proof: generated changes must be covered by source dependencies."""

import json
from copy import deepcopy
from pathlib import Path
import re
import shutil
import subprocess

import pytest

from _helpers import make_lorom_bank0
from test_inline_dispatch_table_parity import SHORT_HELPER
from v2_analyze import _load_cfgs, build_manifest_native
from v2.program_emit import emit_program
from v2.program_analysis import VariantKey
from v2.source_graph import build_source_graph, finalize_source_metadata
from v2.translation_units import _TOP_LEVEL_CPU_FN_RE
from v2 import codegen


@pytest.fixture(autouse=True)
def isolate_codegen_registries(monkeypatch):
    # emit_program installs authoritative variant/target maps. These proof
    # fixtures must not leave those maps active for later emitter unit tests.
    for name in (
            '_NAME_RESOLVER', '_UNRESOLVED_CALL_TARGETS', '_ROM_SIZE',
            '_REJECTED_CALL_TARGETS', '_FORCE_VARIANT_AT', '_CURRENT_SOURCE_PC24',
            '_TRAMPOLINE_RETURNS', '_VALID_VARIANTS',
            '_VALID_VARIANTS_AUTHORITATIVE', '_EMITTED_NAMES'):
        monkeypatch.setattr(codegen, name, deepcopy(getattr(codegen, name)))


def generate(image, cfg_text, directory, *, region_paced=True, roots=()):
    directory.mkdir()
    cfg = directory / 'cfg'
    cfg.mkdir()
    (cfg / 'bank00.cfg').write_text('bank = 00\n' + cfg_text, encoding='utf-8')
    rom = directory / 'fixture.sfc'
    rom.write_bytes(image)
    manifest, helpers, inline, _ = build_manifest_native(
        rom_path=rom, cfg_dir=cfg, all_cfg_roots=True,
        collect_source_reads=True, max_insns=256, additional_roots=roots)
    parsed = _load_cfgs(cfg)
    out = directory / 'generated'
    emit_program(
        rom=image, parsed=parsed, manifest=manifest,
        dispatch_helpers=helpers, inline_arg_map=inline,
        out_dir=out, manifest_text=manifest.to_json(),
        generator_digest='fixture', config_digest='fixture',
        analysis_input_digest='fixture', instruction_blocks=True,
        region_paced=region_paced, aot_resume=region_paced,
        callee_exit_mx={(k.pc24, k.m, k.x): v for k, v in manifest.exit_modes.items()},
        callee_exit_mx_modes={(k.pc24, k.m, k.x): v for k, v in manifest.exit_mode_sets.items()})
    return out


def semantic_nodes(directory):
    """Bodies plus exact dispatch/resume rows, keyed by architectural node."""
    manifest = json.loads((directory / 'program_manifest.json').read_text())
    sources = json.loads((directory / 'source_reads.json').read_text())
    symbol_keys = {v['symbol']: k for k, v in sources['nodes'].items() if v['compiled']}
    result = {k: [] for k in manifest['nodes']}
    for path in sorted(directory.glob('bank*_v2.c')):
        text = path.read_text(encoding='utf-8')
        matches = list(_TOP_LEVEL_CPU_FN_RE.finditer(text))
        for i, match in enumerate(matches):
            key = symbol_keys.get(match[1])
            if key is not None:
                end = matches[i + 1].start() if i + 1 < len(matches) else len(text)
                result.setdefault(key, []).append(text[match.start():end].strip())
    dispatch = (directory / 'dispatch_v2.c').read_text(encoding='utf-8')
    for pc, slots, inline in re.findall(
            r'\{ 0x([0-9A-F]{6})u, \{ ([^}]+) \}, (\d+) \}', dispatch):
        for mx, slot in enumerate(slots.split(', ')):
            key = f'{pc}:M{mx >> 1}X{mx & 1}'
            if key in result or slot != 'NULL':
                result.setdefault(key, []).append(('dispatch', slot, inline))
    resume = dispatch.split('const AotResumeEntry g_aot_resume_table[] = {', 1)[1]
    for line in resume.splitlines():
        # Resume rows name their owning compiled function. Associate a
        # changed resume row with that owner, never just its resume PC.
        for symbol in re.findall(r'\b\w+_M[01]X[01]\b', line):
            if symbol in symbol_keys and 'extern ' not in line and 'RecompReturn ' not in line:
                if line.lstrip().startswith('{') and '0x' in line:
                    result.setdefault(symbol_keys[symbol], []).append(('row', line.strip()))
    return result


def check_mutation(before, after, offsets, *, region_paced=True):
    a, b = semantic_nodes(before), semantic_nodes(after)
    changed = {k for k in a.keys() | b.keys() if a.get(k) != b.get(k)}
    graph = json.loads((before / 'source_reads.json').read_text())
    assert not any(row['whole_image'] for row in graph['nodes'].values()), \
        'a mutation fixture must not pass through whole-image exclusion'
    invalidated = {
        key for key, row in graph['nodes'].items()
        if row['effective_whole_image'] or any(
            start <= offset < start + length for start, length in row['ranges'] for offset in offsets)
    }
    missing = changed - invalidated
    # Losing discovery is not changing a compiled body. Independently root
    # every missing original body on the changed image and require the same
    # body/table/resume bytes before accepting this narrow exception.
    for key in sorted(missing):
        row = graph['nodes'].get(key, {})
        if key not in a or key in b or not row.get('compiled'):
            continue
        if row.get('discovery_witness') not in invalidated:
            continue
        cfg = (after.parent / 'cfg/bank00.cfg').read_text().split('\n', 1)[1]
        image = (after.parent / 'fixture.sfc').read_bytes()
        root = VariantKey(int(key[:6], 16), int(key[8]), int(key[10]))
        rooted = generate(image, cfg, after.parent / ('rooted-' + key.replace(':', '-')),
                          region_paced=region_paced, roots=[root])
        if a[key] == semantic_nodes(rooted).get(key):
            missing.remove(key)
    assert not missing, {'offsets': list(offsets), 'missing_nodes': sorted(missing),
                         'changed': sorted(changed), 'invalidated': sorted(invalidated)}
    return sorted(changed), sorted(invalidated)


INLINE = bytes.fromhex('C2 30 A3 01 18 69 03 00 83 01 6B')
NEGATIVE_HELPER = SHORT_HELPER[:10] + b'\xEA' + SHORT_HELPER[11:]


CASES = [
    ('instruction', {0x8000: bytes.fromhex('A9 01 60')},
     'func Root 8000 entry_mx:1,1\n', 1, 2),
    ('helper', {0x8000: bytes.fromhex('22 00 E0 00 00 90 00 91'),
                0x9000: b'\x60', 0x9100: b'\x60', 0xE000: SHORT_HELPER},
     'func Root 8000 entry_mx:1,1\nfunc A 9000 entry_mx:1,1\nfunc B 9100 entry_mx:1,1\n'
     'data_region 00 8004 8008\n', 0x600A, 0xEA),
    ('inline_helper', {0x8000: bytes.fromhex('22 00 E0 00 EA EA EA 60 60'), 0xE000: INLINE},
     'func Root 8000 entry_mx:1,1\n', 0x6006, 2),
    ('negative_helper', {0x8000: bytes.fromhex('22 00 E0 00 00 90 00 91'),
                         0x9000: b'\x60', 0x9100: b'\x60', 0xE000: NEGATIVE_HELPER},
     'func Root 8000 entry_mx:1,1\nfunc A 9000 entry_mx:1,1\nfunc B 9100 entry_mx:1,1\n'
     'data_region 00 8004 8008\n', 0x600A, 0x0A),
    ('callee_exit', {0x8000: bytes.fromhex('20 00 90 A9 34 12 60'),
                     0x9000: bytes.fromhex('C2 20 60')},
     'func Root 8000 entry_mx:1,1\n', 0x1000, 0xE2),
    ('jump_table', {0x8000: bytes.fromhex('22 00 E0 00 00 90 00 91'),
                    0x9000: b'\x60', 0x9100: b'\x60', 0xE000: SHORT_HELPER},
     'func Root 8000 entry_mx:1,1\nfunc A 9000 entry_mx:1,1\nfunc B 9100 entry_mx:1,1\n'
     'data_region 00 8004 8008\n', 5, 0x91),
    ('shared_tail', {0x8000: bytes.fromhex('80 0E'), 0x8010: bytes.fromhex('A9 01 60')},
     'func Root 8000 entry_mx:1,1\nfunc Tail 8010 entry_mx:1,1\n', 0x11, 2),
    ('unread_data', {0x8000: bytes.fromhex('A9 01 60')},
     'func Root 8000 entry_mx:1,1\n', 0x4000, 0xA5),
    ('reachability', {0x8000: bytes.fromhex('20 00 90 60'), 0x9000: b'\x60'},
     'func Root 8000 entry_mx:1,1\n', 0, 0xEA),
]


@pytest.mark.parametrize('name,blobs,cfg,offset,value', CASES, ids=[v[0] for v in CASES])
def test_each_dependency_class(tmp_path, name, blobs, cfg, offset, value):
    image = make_lorom_bank0(blobs)
    paced = name not in {'helper', 'negative_helper', 'jump_table'}
    before = generate(image, cfg, tmp_path / 'before', region_paced=paced)
    mutated = bytearray(image)
    assert mutated[offset] != value
    mutated[offset] = value
    after = generate(bytes(mutated), cfg, tmp_path / 'after', region_paced=paced)
    changed, invalidated = check_mutation(before, after, [offset], region_paced=paced)
    if name == 'unread_data':
        assert not changed
        assert not invalidated
    else:
        assert changed, f'{name}: fixture did not exercise a generated change'


def test_discoverer_is_not_a_runtime_dependency(tmp_path):
    image = make_lorom_bank0({0x8000: bytes.fromhex('20 00 90 60'), 0x9000: b'\x60'})
    out = generate(image, 'func Root 8000 entry_mx:1,1\n', tmp_path / 'project')
    graph = json.loads((out / 'source_reads.json').read_text())
    assert '008000:M1X1' not in graph['nodes']['009000:M1X1']['dependencies']
    assert graph['nodes']['009000:M1X1']['discovery_witness'] == '008000:M1X1'


def test_positive_helper_has_a_compiled_support_footprint(tmp_path):
    image = make_lorom_bank0({0x8000: bytes.fromhex('22 00 E0 00 00 90 00 91'),
                             0x9000: b'\x60', 0x9100: b'\x60', 0xE000: SHORT_HELPER})
    out = generate(image, 'func Root 8000 entry_mx:1,1\nfunc A 9000 entry_mx:1,1\n'
                   'func B 9100 entry_mx:1,1\ndata_region 00 8004 8008\n', tmp_path / 'project', region_paced=False)
    graph = json.loads((out / 'source_reads.json').read_text())
    helper = graph['nodes']['00E000:M1X1']
    assert any(offset <= 0x600a < offset + length for offset, length in helper['instruction_ranges'])
    assert '00E000:M1X1' in graph['nodes']['008000:M1X1']['dependencies']


def test_postprocess_call_is_closed_without_rewriting_game_c(tmp_path):
    image = make_lorom_bank0({0x8000: bytes.fromhex('20 00 81 60'),
                             0x8100: b'\x60', 0x8200: b'\x60'})
    out = generate(image, 'func Parent 8000 entry_mx:1,1\n'
                   'func Root 8100 entry_mx:1,1\nfunc Callee 8200 entry_mx:1,1\n', tmp_path / 'project')
    bank = out / 'bank00_v2.c'
    bank.write_text(bank.read_text().replace(
        'RecompReturn Root_M1X1(CpuState *cpu) {',
        'RecompReturn Root_M1X1(CpuState *cpu) {\n  Callee_M1X1(cpu);'), encoding='utf-8')
    before = {p.name: p.read_bytes() for p in out.glob('*.c') if p.name != 'source_reads_v2.c'}
    finalize_source_metadata(out, image)
    assert before == {p.name: p.read_bytes() for p in out.glob('*.c') if p.name != 'source_reads_v2.c'}
    graph = json.loads((out / 'source_reads.json').read_text())
    assert graph['nodes']['008100:M1X1']['whole_image']
    assert graph['nodes']['008000:M1X1']['effective_whole_image']
    assert '008200:M1X1' in graph['nodes']['008100:M1X1']['dependencies']
    first = (out / 'source_reads.json').read_bytes()
    finalize_source_metadata(out, image)
    assert first == (out / 'source_reads.json').read_bytes()


def test_postprocess_removed_body_becomes_proof_only(tmp_path):
    image = make_lorom_bank0({0x8000: b'\x60', 0x8200: b'\x60'})
    out = generate(image, 'func Root 8000 entry_mx:1,1\nfunc Callee 8200 entry_mx:1,1\n', tmp_path / 'project')
    bank = out / 'bank00_v2.c'
    bank.write_text(re.sub(r'^RecompReturn Callee_M1X1\(CpuState \*cpu\) \{.*?^}\s*',
                           '', bank.read_text(), flags=re.M | re.S), encoding='utf-8')
    table = out / 'dispatch_v2.c'
    table.write_text(table.read_text().replace(', Callee_M1X1 }', ', NULL }'), encoding='utf-8')
    finalize_source_metadata(out, image)
    graph = json.loads((out / 'source_reads.json').read_text())
    assert not graph['nodes']['008200:M1X1']['compiled']
    assert 'Callee_M1X1' not in (out / 'source_reads_v2.c').read_text()


def test_host_inlined_callee_remains_a_caller_dependency(tmp_path):
    gcc = shutil.which('gcc')
    if gcc is None:
        pytest.skip('GCC is needed for the explicit host-inlining witness')
    image = make_lorom_bank0({0x8000: bytes.fromhex('20 00 90 60'),
                             0x9000: bytes.fromhex('A9 01 85 40 60')})
    cfg = 'func Root 8000 entry_mx:1,1\nfunc Callee 9000 entry_mx:1,1\n'
    out = generate(image, cfg, tmp_path / 'before')
    source = (out / 'bank00_v2.c').read_text()
    assert 'Callee_M1X1(cpu)' in source
    # Force one permitted host optimization for this proof only. The shipped
    # C and build flags are untouched; the dependency must cover inlining
    # regardless of the compiler's size heuristic on a particular host.
    witness = tmp_path / 'inlined.c'
    witness.write_text(source.replace(
        'RecompReturn Callee_M1X1(CpuState *cpu) {',
        '__attribute__((always_inline)) RecompReturn Callee_M1X1(CpuState *cpu) {'))
    (tmp_path / 'funcs.h').write_text('#pragma once\n')
    assembly = tmp_path / 'inlined.s'
    engine = Path(__file__).resolve().parents[2]
    result = subprocess.run([gcc, '-std=c11', '-O2', '-S',
                             '-I' + str(engine / 'runner/src'), '-I' + str(tmp_path),
                             str(witness), '-o', str(assembly)], capture_output=True, text=True)
    assert result.returncode == 0, result.stdout + result.stderr
    machine = assembly.read_text()
    assert re.search(r'^_?Root_M1X1:', machine, re.M)
    assert not re.search(r'\b(?:callq?|jmp)\s+_?Callee_M1X1\b', machine)
    mutated = bytearray(image)
    mutated[0x1001] = 2
    after = generate(bytes(mutated), cfg, tmp_path / 'after')
    _, invalidated = check_mutation(out, after, [0x1001])
    assert {'008000:M1X1', '009000:M1X1'} <= set(invalidated)


def test_materialized_buffer_preserves_cartridge_bound_proof():
    key = '008000:M1X1'
    native = dict(format_version=1, design='final-state-replay', buffer_size=8,
                  nodes={key: dict(ranges=[[0, 1]], bounds=[['buffer', 1, True]],
                                   proof_dependencies=[], reasons=[])})
    args = dict(image=b'abcdEFGH', image_size=4, native=native,
                emitter_nodes={key: dict(symbol='Root_M1X1')},
                emitted={0x8000: {(1, 1)}}, module_id='fixture')
    assert not build_source_graph(**args)['nodes'][key]['whole_image']
    native['nodes'][key]['bounds'] = [['buffer', 9, False]]
    assert build_source_graph(**args)['nodes'][key]['whole_image']
