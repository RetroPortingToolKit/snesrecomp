"""Complete native source dependencies, assembled after semantic emission.

Source nodes include proof-only producers. C calls and shared emitted tails
close over those nodes; this conservatively covers optimizer inlining without
depending on a particular host compiler's optimization decisions.
"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
import re
from collections import defaultdict

from .source_reads import merged_ranges, body_digest


def program_facts(image, image_size, native):
    from snes65816 import detect_rom_mapping
    mapping = native.get('program_facts', {}).get('mapping') or detect_rom_mapping(image)
    tag = str(mapping).lower().replace('_', '')
    mapping_id = {'lorom': 0, 'hirom': 1, 'sdd1exlorom': 2, 'sa1': 3, 'exhirom': 4}[tag]
    base = {1: 0xffe0, 4: 0x40ffe0}.get(mapping_id, 0x7fe0)
    vectors = []
    for relative in (0x1c, 0x0a, 0x0e, 0x1a, 0x1e):
        at = base + relative
        pc = int.from_bytes(image[at:at+2], 'little') if at+2 <= image_size else 0
        vectors.append(0 if pc in (0, 0xffff) else pc)
    return dict(mapping=mapping_id, mapping_buffer_size=native.get('buffer_size', len(image)),
                vectors=vectors, reads=native.get('program_facts', {}).get('ranges', []))


def _mirror_key(key):
    from snes65816 import rom_bank_mirror
    address, widths = key.split(":")
    pc = int(address, 16)
    bank = rom_bank_mirror(pc >> 16)
    return None if bank is None else f"{(bank << 16) | (pc & 65535):06X}:{widths}"


def build_source_graph(*, image, image_size, native, emitter_nodes, emitted,
                       module_id, module_prefix=""):
    if not native or native.get("format_version") != 1:
        raise ValueError("native module has no complete source certificate")
    raw = bytes(image[:image_size])
    rows = {}
    expected = {f"{pc:06X}:M{m}X{x}" for pc, modes in emitted.items() for m, x in modes}
    missing = expected - set(emitter_nodes)
    if missing:
        raise ValueError("missing emitter read recording: " + ", ".join(sorted(missing)))
    all_keys = set(native["nodes"]) | expected
    symbols = {v["symbol"]: k for k, v in emitter_nodes.items() if k in expected}

    def resolve(key):
        if key in all_keys:
            return key
        mirror = _mirror_key(key)
        return mirror if mirror in all_keys else None

    for key in sorted(all_keys):
        analysis = native["nodes"].get(key)
        emission = emitter_nodes.get(key, {}) if key in expected else {}
        reasons = list(analysis.get("reasons", ())) if analysis else ["no analysis certificate for synthesized native variant"]
        own_ranges = list(analysis.get("ranges", ())) if analysis else []
        own_ranges.extend(emission.get("ranges", ()))
        own_ranges = merged_ranges(own_ranges)
        # Appended RAM captures are not bytes of the cartridge image. Their
        # existing RAM guards remain in force; a changed cartridge uses the
        # explicit conservative policy for these named source nodes.
        buffer_size = native.get("buffer_size", image_size)
        if any(o < buffer_size and o + n > image_size for o, n in own_ranges):
            reasons.append("source includes synthetic RAM capture bytes outside the cartridge image")
        bounds = set(map(tuple, analysis.get("bounds", ()))) if analysis else set()
        bounds.update(map(tuple, emission.get("bounds", ())))
        exact_sizes = set(map(tuple, emission.get("exact_sizes", ())))
        if buffer_size != image_size and (
                any(domain == "buffer" and (not present or end > image_size)
                    for domain, end, present in bounds)
                or any(domain == "buffer" for domain, _ in exact_sizes)):
            # A positive bound inside the original image is safe against
            # cartridge length: satisfying it also satisfies the larger
            # materialized buffer. Other predicates need its virtual suffix.
            reasons.append("buffer-size proof depends on synthetic RAM captures")
        dependencies = set()
        for dep in set(analysis.get("proof_dependencies", ())) if analysis else ():
            target = resolve(dep)
            if target is None:
                reasons.append(f"missing native proof dependency {dep}")
            else:
                dependencies.add(target)
        for dep in emission.get("proof_dependencies", ()):
            target = resolve(dep)
            if target is None:
                reasons.append(f"missing emitter proof dependency {dep}")
            else:
                dependencies.add(target)
        for symbol in emission.get("direct_calls", ()):
            target = symbols.get(symbol)
            if target is None:
                reasons.append(f"direct native callee {symbol} has no recorded body")
            else:
                dependencies.add(target)
        rows[key] = {
            "symbol": emission.get("symbol", key), "compiled": key in expected,
            "own_ranges": own_ranges, "bounds": sorted(bounds),
            "exact_sizes": sorted(exact_sizes),
            "instruction_ranges": [] if emission.get('instructions_unknown') else merged_ranges(
                list(emission.get('instruction_ranges', [])) + list(analysis.get('support_instructions', []) if analysis else [])),
            "compiled_support": bool(analysis and analysis.get('compiled_support')),
            "support_instructions": analysis.get('support_instructions', []) if analysis else [],
            "instructions_unknown": bool(emission.get('instructions_unknown') or
                (analysis and analysis.get('compiled_support') and not analysis.get('support_instructions'))),
            "discovery_witness": analysis.get('discovery_witness') if analysis else None,
            "dependencies": sorted(dependencies), "whole_image": bool(reasons),
            "reasons": sorted(set(reasons)),
        }

    # Only emitted instructions establish shared-tail ownership. Probe reads
    # must not turn all callers of a helper into owners of the helper's body.
    owners = defaultdict(set)
    for key in expected:
        for offset, length in rows[key]["instruction_ranges"]:
            for at in range(offset, offset + length):
                owners[at].add(key)
    tail_dependencies = defaultdict(set)
    for sharing in owners.values():
        if len(sharing) > 1:
            for key in sharing:
                tail_dependencies[key].update(sharing - {key})
    for key, targets in tail_dependencies.items():
        rows[key]["dependencies"] = sorted(set(rows[key]["dependencies"]) | targets)

    # This is generation-time closure, never a call-time check. Cycles close
    # the whole recursive/shared-tail component before digests are emitted.
    closure = {key: {key} for key in rows}
    changed = True
    while changed:
        changed = False
        for key, row in rows.items():
            before = len(closure[key])
            for dep in row["dependencies"]:
                closure[key].update(closure[dep])
            changed |= len(closure[key]) != before
    for key, row in rows.items():
        dependencies = closure[key]
        row["ranges"] = merged_ranges(span for dep in dependencies for span in rows[dep]["own_ranges"])
        row["effective_whole_image"] = any(rows[dep]["whole_image"] for dep in dependencies)
        row["whole_image_sources"] = sorted(dep for dep in dependencies if rows[dep]["whole_image"])
        row["own_range_digests"] = [
            hashlib.sha256(raw[offset:offset + length]).hexdigest()
            for offset, length in row["own_ranges"]
        ]
        row["range_digests"] = [
            {"offset": offset, "length": length,
             "available": max(0, min(length, image_size - offset)),
             "sha256": hashlib.sha256(raw[offset:offset + length]).hexdigest()}
            for offset, length in row["ranges"]
        ]
    result = {
        "format_version": 1, "design": native["design"],
        "module_id": module_id, "module_prefix": module_prefix or "",
        "image_size": image_size, "image_sha256": hashlib.sha256(raw).hexdigest(),
        "buffer_size": native.get('buffer_size', len(image)),
        "program_facts": native.get('normalized_program_facts') or program_facts(image, image_size, native),
        "nodes": rows, "emitter_nodes": {key: emitter_nodes[key] for key in sorted(expected)},
    }
    payload = json.dumps(result, sort_keys=True, separators=(",", ":")).encode()
    result["source_digest"] = hashlib.sha256(payload).hexdigest()
    return result


def finalize_source_metadata(directory, image):
    """Certify what postprocessing actually hands to the compiler.

    Hook scripts are outside the emitter's read recording. A changed body
    therefore gets a named whole-image dependency, with final direct calls
    closed before either dispatch or resume selection can use the data.
    Only the two new metadata files are written here.
    """
    from .atomic_output import write_if_changed
    from .translation_units import _TOP_LEVEL_CPU_FN_RE
    directory = Path(directory)
    metadata = directory / 'source_reads.json'
    if not metadata.is_file():
        return
    graph = json.loads(metadata.read_text(encoding='utf-8'))
    if (len(image) != graph['image_size']
            or hashlib.sha256(image).hexdigest() != graph['image_sha256']):
        raise ValueError('postprocess source image differs from recorded native image')
    bodies = {}
    for path in sorted(directory.glob('*.c')):
        if path.name == 'source_reads_v2.c':
            continue
        text = path.read_text(encoding='utf-8')
        matches = list(_TOP_LEVEL_CPU_FN_RE.finditer(text))
        for i, match in enumerate(matches):
            if re.search(r'_M[01]X[01]$', match[1]):
                end = matches[i + 1].start() if i + 1 < len(matches) else len(text)
                bodies[match[1]] = text[match.start():end]
    records = graph['emitter_nodes']
    native = {'format_version': 1, 'design': graph['design'], 'nodes': {},
              'buffer_size': graph.get('buffer_size', len(image)),
              'normalized_program_facts': graph.get('program_facts')}
    emitted = defaultdict(set)
    dispatch = (directory / 'dispatch_v2.c').read_text(encoding='utf-8')
    resume = dispatch.split('const AotResumeEntry g_aot_resume_table[] = {', 1)[1]
    live = set(bodies)
    for source in bodies.values():
        live.update(re.findall(r'\b(\w+_M[01]X[01])\s*\(cpu\)', source))
    for _, slots in re.findall(r'\{ 0x([0-9A-F]{6})u, \{ ([^}]+) \}', dispatch):
        live.update(symbol for symbol in slots.split(', ') if symbol != 'NULL')
    live.update(symbol for symbol in re.findall(r'\{ 0x[0-9A-F]+u, \d+, (\w+) \}', resume) if symbol != 'NULL')
    for key, row in graph['nodes'].items():
        native['nodes'][key] = dict(ranges=row['own_ranges'], bounds=row['bounds'],
                                    proof_dependencies=row['dependencies'], reasons=list(row['reasons']),
                                    discovery_witness=row.get('discovery_witness'))
        native['nodes'][key].update(compiled_support=row.get('compiled_support', False),
                                  support_instructions=row.get('support_instructions', []))
        if row['compiled'] and row['symbol'] in live:
            address, widths = key.split(':')
            emitted[int(address, 16)].add((int(widths[1]), int(widths[3])))
    for pc, slots in re.findall(r'\{ 0x([0-9A-F]{6})u, \{ ([^}]+) \}', dispatch):
        for mx, symbol in enumerate(slots.split(', ')):
            if symbol == 'NULL':
                continue
            key = f'{pc}:M{mx >> 1}X{mx & 1}'
            if key not in records or records[key]['symbol'] != symbol:
                records[key] = dict(symbol=symbol, ranges=[], bounds=[], exact_sizes=[],
                                    instruction_ranges=[], proof_dependencies=[], direct_calls=[])
                native['nodes'].setdefault(key, dict(ranges=[], bounds=[], proof_dependencies=[], reasons=[]))
                native['nodes'][key]['reasons'].append('postprocess added or replaced the native table body')
            emitted[int(pc, 16)].add((mx >> 1, mx & 1))
    for key, record in records.items():
        source = bodies.get(record['symbol'])
        reason = None
        if source is None:
            reason = 'native body is supplied outside the recorded generated tree'
        elif record.get('body_sha256') != body_digest(source):
            reason = 'postprocess changed the native body outside image-read recording'
        if reason:
            native['nodes'][key]['reasons'].append(reason)
            # The old instruction list cannot describe an out-of-tree body.
            record['instruction_ranges'] = []
            record['instructions_unknown'] = True
        if source is not None:
            record['direct_calls'] = sorted(set(re.findall(r'\b(\w+_M[01]X[01])\s*\(cpu\)', source)) - {record['symbol']})
    symbols = {record['symbol'] for record in records.values()}
    for symbol in re.findall(r'\{ 0x[0-9A-F]+u, \d+, (\w+) \}', resume):
        if symbol != 'NULL' and symbol not in symbols:
            raise ValueError(f'resume table names an uncertified native body {symbol}')
    result = build_source_graph(image=image, image_size=len(image), native=native,
                               emitter_nodes=records, emitted=emitted,
                               module_id=graph['module_id'], module_prefix=graph['module_prefix'])
    write_if_changed(metadata, json.dumps(result, indent=2, sort_keys=True) + '\n')
    write_if_changed(directory / 'source_reads_v2.c', emit_source_metadata(result))


def emit_source_metadata(graph):
    """Typed data only; no generated instruction or table is rewritten."""
    rows = graph["nodes"]
    keys = sorted(rows)
    indices = {key: i for i, key in enumerate(keys)}
    spans, span_ids, bounds, dependencies, instructions = [], [], [], [], []
    interned_spans = {}
    records = []
    for key in keys:
        row = rows[key]
        first_span = len(span_ids)
        for (offset, length), digest in zip(row["own_ranges"], row["own_range_digests"], strict=True):
            if offset > 0xFFFFFFFF or length > 0xFFFFFFFF:
                raise ValueError(f"{key}: source span outside supported image coordinates")
            available = max(0, min(length, graph["image_size"] - offset))
            # A closure digest is already available, but own spans need their
            # own digest for overlap-limited later write re-evaluation.
            value = (offset, length, available, digest)
            if value not in interned_spans:
                interned_spans[value] = len(spans)
                spans.append(value)
            span_ids.append(interned_spans[value])
        first_bound = len(bounds)
        for domain, end, present in row["bounds"]:
            if end > 0xFFFFFFFF:
                raise ValueError(f"{key}: source bound outside supported image coordinates")
            bounds.append((end, present))
        first_dependency = len(dependencies)
        dependencies.extend(indices[dep] for dep in row["dependencies"])
        first_instruction = len(instructions)
        instructions.extend(row['instruction_ranges'])
        sizes = {n for _, n in row["exact_sizes"]}
        if len(sizes) > 1 and not row["whole_image"]:
            raise ValueError(f"{key}: incompatible exact image-size constraints")
        exact_size = next(iter(sizes)) if len(sizes) == 1 else 0xFFFFFFFF
        flags = (1 if row["compiled"] else 0) | (2 if row["whole_image"] else 0) | (4 if row['instructions_unknown'] else 0)
        address, widths = key.split(":")
        mx = (int(widths[1]) << 1) | int(widths[3])
        records.append((int(address, 16), first_span, len(span_ids) - first_span,
                        first_bound, len(bounds) - first_bound,
                        first_dependency, len(dependencies) - first_dependency,
                        first_instruction, len(instructions) - first_instruction,
                        exact_size, mx, flags, row["symbol"], '; '.join(row['reasons']),
                        row["symbol"] if row["compiled"] else "NULL"))

    def digest_values(hex_digest):
        return "{ " + ", ".join(f"0x{v:02x}" for v in bytes.fromhex(hex_digest)) + " }"

    lines = ['/* Generated native source-dependency metadata. */',
             '#include "program_sources.h"']
    if graph["module_prefix"]:
        lines.append('#include "module_namespace.h"')
    lines.append('extern SnesProgramModule g_program_module;')
    for row in rows.values():
        if row["compiled"]:
            lines.append(f'RecompReturn {row["symbol"]}(CpuState *cpu);')
    lines.append('static const SnesSourceSpan source_spans[] = {')
    for offset, length, available, digest in spans:
        lines.append(f'  {{ {offset}u, {length}u, {available}u, {digest_values(digest)} }},')
    if not spans: lines.append('  { 0, 0, 0, {0} },')
    lines.append('};')
    lines.append('static const SnesSourceInstruction source_instructions[] = {')
    for offset, length in instructions:
        lines.append(f'  {{ {offset}u, {length}u }},')
    if not instructions: lines.append('  {0, 0},')
    lines.append('};')
    facts = graph['program_facts']
    lines += ['static const SnesProgramFacts source_program_facts = {',
              f'  {facts["mapping"]}u, {facts["mapping_buffer_size"]}u,',
              '  { ' + ', '.join(f'{pc}u' for pc in facts['vectors']) + ' }', '};']
    for name, values in [('source_span_ids', span_ids), ('source_dependencies', dependencies)]:
        lines.append(f'static const uint32_t {name}[] = {{')
        for at in range(0, len(values), 16):
            lines.append('  ' + ', '.join(f'{n}u' for n in values[at:at + 16]) + ',')
        if not values: lines.append('  0,')
        lines.append('};')
    lines.append('static const SnesSourceBound source_bounds[] = {')
    for end, present in bounds: lines.append(f'  {{ {end}u, {int(present)} }},')
    if not bounds: lines.append('  { 0, 0 },')
    lines.extend(['};', 'static const SnesSourceNode source_nodes[] = {'])
    for record in records:
        *numbers, name, reason, function = record
        lines.append('  { ' + ', '.join(f'{n}u' for n in numbers) + ', ' + json.dumps(name) + ', ' + json.dumps(reason) + f', {function} }},')
    if not records: lines.append('  {0},')
    lines.extend(['};', 'static const SnesProgramSources program_sources = {',
                  f'  &g_program_module, source_nodes, {len(records)}u,',
                  f'  source_spans, {len(spans)}u, source_span_ids, source_bounds, source_dependencies,',
                  '  source_instructions, &source_program_facts,',
                  f'  {graph["image_size"]}u, {digest_values(graph["image_sha256"])}, {digest_values(graph["source_digest"])}',
                  '};', 'SNES_PROGRAM_MODULE_CONSTRUCTOR(snes_program_sources_register_generated) {',
                  '  snes_program_sources_register(&program_sources);', '}', ''])
    return '\n'.join(lines)
