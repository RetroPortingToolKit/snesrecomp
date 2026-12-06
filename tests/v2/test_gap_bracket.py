"""Gap bracket (docs/GAP_BRACKET.md): analyzer coverage output and the report.

Drives the real native analyzer on a tiny LoROM fixture, then classifies a
synthetic Coverage Capture against it.
"""

import hashlib
import json
import pathlib
import sys
import tempfile

import pytest

from _helpers import make_lorom_bank0  # noqa: E402

REPO = pathlib.Path(__file__).resolve().parent.parent.parent
if str(REPO / "tools") not in sys.path:
    sys.path.insert(0, str(REPO / "tools"))

from v2_analyze import build_manifest_native  # noqa: E402
import gap_bracket  # noqa: E402


CFG = (
    "bank = 00\n"
    "func Root 8000 end:8004 entry_mx:1,0\n"
    "func Leaf 9000 end:9001 entry_mx:1,0\n"
    "func Poisoned 8100 end:8102 entry_mx:1,1\n"
)


def fixture_rom():
    return make_lorom_bank0({
        0x8000: bytes([0x20, 0x00, 0x90, 0x60]),   # JSR $9000 ; RTS
        0x8100: bytes([0x00, 0x00]),               # BRK: structural poison
        0x9000: bytes([0x60]),                     # RTS
        0xA000: bytes([0xA5, 0x10, 0xF0, 0xFC]),   # LDA $10 ; BEQ -4 (wait loop)
        0xA100: bytes([0xEA, 0x60]),               # NOP ; RTS (never analyzed)
    })


def analyze_with_coverage(directory):
    cfg_dir = pathlib.Path(directory)
    (cfg_dir / "bank00.cfg").write_text(CFG, encoding="utf-8")
    rom = fixture_rom()
    rom_path = cfg_dir / "fixture.sfc"
    rom_path.write_bytes(rom)
    coverage = cfg_dir / "coverage.json"
    manifest, _helpers, _inline, _out = build_manifest_native(
        rom_path=rom_path, cfg_dir=cfg_dir, all_cfg_roots=True,
        max_insns=128, max_nodes=128, coverage_out=coverage)
    manifest_path = cfg_dir / "program_manifest.json"
    manifest_path.write_text(manifest.to_json(), encoding="utf-8")
    return rom, rom_path, manifest, manifest_path, coverage


def capture(path, rom, rows):
    path.write_text(json.dumps({
        "schema": "snesrecomp tier2 coverage v2",
        "identity": {"rom_sha256": hashlib.sha256(rom).hexdigest()},
        "dropped_cost_samples": 0,
        "costs": [{"record_kind": "instruction", "processor": "snes_cpu",
                   "target_pc24": f"0x{pc:06X}", "entry_mx": mx, "emulation": 0,
                   "interpreted_instructions": n, "guest_cycles": c}
                  for pc, mx, n, c in rows],
    }), encoding="utf-8")


def test_coverage_lists_each_variants_instructions_with_rom_offsets():
    with tempfile.TemporaryDirectory() as directory:
        _rom, _path, manifest, _mpath, coverage = analyze_with_coverage(directory)
        value = json.loads(coverage.read_text(encoding="utf-8"))
    assert value["schema"] == gap_bracket.COVERAGE_SCHEMA
    nodes = value["nodes"]
    # Same variants and dispositions as the manifest the build uses.
    assert {k: n["disposition"] for k, n in nodes.items()} == {
        f"{key.pc24:06X}:M{key.m}X{key.x}": node.disposition.value
        for key, node in manifest.nodes.items()}
    root = nodes["008000:M1X0"]
    assert root["disposition"] == "aot_eligible"
    # [pc24, length, rom_offset, m << 1 | x]
    assert root["insns"] == [[0x008000, 3, 0x0000, 2], [0x008003, 1, 0x0003, 2]]
    poisoned = nodes["008100:M1X1"]
    assert poisoned["disposition"] == "lle_only"
    assert poisoned["blockers"] == ["structural_poison"]


def test_bracket_splits_runtime_work_by_cause(capsys):
    with tempfile.TemporaryDirectory() as directory:
        d = pathlib.Path(directory)
        rom, rom_path, _m, manifest_path, coverage = analyze_with_coverage(d)
        cap = d / "capture.json"
        capture(cap, rom, [
            (0x008003, "M1X0", 10, 30),   # compiled at this width, not re-entered
            (0x808000, "M0X0", 1, 6),     # mirror of a compiled start, other width
            (0x008100, "M1X1", 2, 14),    # LLE-only variant (proof failure)
            (0x00A000, "M1X1", 50, 150),  # wait loop, never decoded
            (0x00A002, "M1X1", 50, 100),
            (0x00A100, "M1X1", 4, 8),     # never decoded
            (0x008001, "M1X1", 1, 2),     # inside the compiled JSR's operand
        ])
        log = d / "run.log"
        log.write_text('noise\n{"snesrecomp_execution":{"event":"exit","frame":60,'
                       '"scpu_native_cycles":690,"scpu_interpreted_cycles":310}}\n',
                       encoding="utf-8")
        out = d / "bracket.json"
        assert gap_bracket.main([
            "--coverage", str(coverage), "--rom", str(rom_path),
            "--manifest", str(manifest_path), "--capture", str(cap),
            "--execution-log", str(log), "--json", str(out)]) == 0
        report = json.loads(out.read_text(encoding="utf-8"))
    text = capsys.readouterr().out
    assert report["floor"] == 3                      # 8000, 8003, 9000
    assert report["known_gap_lle"] == 1              # 8100 (BRK)
    # A000/A002 (wait loop), A100, and 8001: code by runtime evidence.
    assert report["known_gap_uncovered"] == 2 + 1 + 1
    assert report["misses"]["cycles"] == {
        "tier_down_same_width": 30, "tier_down_other_width": 6,
        "lle_variant": 14, "idle_wait": 250, "uncovered": 8 + 2}
    assert report["decode_conflicts"] == [
        {"runtime_start": "008001", "compiled_instruction": "008000"}]
    assert report["lle_blockers"] == {"structural_poison": 1}
    assert report["execution"]["sessions"] == 1
    assert "native share of time:" in text and "69.00%" in text
    # Interpreted waits leave 60 cycles of interpreted work: 690 / 750.
    assert "92.00%" in text


def test_bracket_refuses_coverage_from_another_analysis(capsys):
    with tempfile.TemporaryDirectory() as directory:
        d = pathlib.Path(directory)
        _rom, rom_path, _m, manifest_path, coverage = analyze_with_coverage(d)
        value = json.loads(manifest_path.read_text(encoding="utf-8"))
        value["nodes"]["008000:M1X0"]["disposition"] = "lle_only"
        manifest_path.write_text(json.dumps(value), encoding="utf-8")
        assert gap_bracket.main([
            "--coverage", str(coverage), "--rom", str(rom_path),
            "--manifest", str(manifest_path)]) == 2
    assert "disposition differs" in capsys.readouterr().err


def test_bracket_refuses_a_capture_from_another_rom():
    with tempfile.TemporaryDirectory() as directory:
        d = pathlib.Path(directory)
        rom, rom_path, _m, _mp, coverage = analyze_with_coverage(d)
        cap = d / "capture.json"
        capture(cap, rom[:-1] + b"\x01", [(0x008003, "M1X0", 1, 1)])
        with pytest.raises(ValueError, match="different ROM"):
            gap_bracket.main(["--coverage", str(coverage), "--rom", str(rom_path),
                              "--capture", str(cap)])
