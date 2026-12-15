"""Production snapshot walkers and loader, exercised without ROM or SDL."""
from pathlib import Path
import shutil
import subprocess
import pytest
ROOT = Path(__file__).resolve().parents[2]
RUNTIME = ROOT / 'runner/src'

def function(source, name):
    start = source.index(name)
    start = source.rfind('\n', 0, start) + 1
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end] + '\n'

def test_rejected_snapshot_preserves_machine_and_host(tmp_path):
    cc = shutil.which('gcc') or shutil.which('cc')
    if not cc:
        pytest.skip('C compiler required')
    rtl = (RUNTIME / 'common_rtl.c').read_text(encoding='utf-8')
    snes = (RUNTIME / 'snes/snes.c').read_text(encoding='utf-8')
    parts = [Path(__file__).with_name('transaction_fixture.c').read_text(encoding='utf-8')]
    # Use the production replay load notification and its real sequence state.
    replay = (RUNTIME / 'diagnostics/replay_session.c').read_text(encoding='utf-8')
    parts.append('static uint64_t load_sequence;\n')
    parts.append(function(replay, 'SnesReplaySessionStateLoaded('))
    for file, name in [('cpu','cpu'),('apu','apu'),('dsp','dsp'),('spc','spc'),('dma','dma'),('ppu','ppu')]:
        parts.append(function((RUNTIME / f'snes/{file}.c').read_text(encoding='utf-8'), f'{name}_saveload('))
    # The production Super FX progress validator guards the snapshot walk.
    parts.append(function((RUNTIME / 'snes/superfx.c').read_text(encoding='utf-8'),
                          'bool superfx_semantic_progress_valid('))
    dsp = (RUNTIME / 'snes/dsp.c').read_text(encoding='utf-8')
    for name in ('dsp_output_ring_save(', 'dsp_output_ring_restore('):
        parts.append(function(dsp, name))
    ppu = (RUNTIME / 'snes/ppu.c').read_text(encoding='utf-8')
    parts.append(ppu[ppu.index('#define PPU_PORT_FIELDS'):ppu.index('#undef PPU_PORT_FIELDS') + len('#undef PPU_PORT_FIELDS')])
    parts.append(snes[snes.index('static uint32_t s_saveload_version'):snes.index('void snes_reset(')])
    parts.append(function(snes, 'snes_rebase_master_clock('))
    parts.append(rtl[rtl.index('#define RTL_SAV_MAGIC'):rtl.index('/* Host-side state that paces')])
    # From the MSU-1 trailer helpers: the save and load paths call them, and the
    # forward declarations of the shared save/load bodies sit just after them.
    parts.append(rtl[rtl.index('/* MSU-1 chunk: an optional trailer'):rtl.rfind('/*', 0, rtl.index('See common_rtl.h for why the guest'))])
    # The rollback pair over that loader: the real residue type and save/load
    # bodies, with the residue's host capture/apply stood in for.
    parts.append('#include "apu_frame_clock.h"\n')
    parts.append(rtl[rtl.index('#define RTL_RB_RESIDUE_MAGIC'):rtl.index('} RtlRollbackResidue;')+len('} RtlRollbackResidue;')])
    parts.append(Path(__file__).with_name('rollback_fixture.c').read_text(encoding='utf-8'))
    parts.append(rtl[rtl.index('/* Layout: [guest blob][game execution state]'):rtl.index('/* The S-DSP output ring is live')])
    parts.append(rtl[rtl.index('static bool rtl_rollback_load('):rtl.index('uint32_t RtlAudioProducerCursor(')])
    # The rollback bound, which measures the guest blob with the save above.
    parts.append('static RtlStateExtraBoundCallback *s_state_extra_bound;\n')
    parts.append(rtl[rtl.index('/* The guest blob a rollback save writes'):rtl.index('/* ── resync hooks')])
    parts.append(Path(__file__).with_name('transaction_test.c').read_text(encoding='utf-8'))
    source = tmp_path / 'transaction.c'
    source.write_text('\n'.join(parts), encoding='utf-8')
    exe = tmp_path / 'transaction.exe'
    result = subprocess.run([cc, '-std=c11', '-O1', '-I'+str(RUNTIME), '-I'+str(RUNTIME/'snes'),
                            '-include', str(RUNTIME/'snapshot_guard.h'), str(source),
                            str(RUNTIME/'snes/joypad.c'), str(RUNTIME/'snapshot_guard.c'), str(RUNTIME/'crc32.c'), '-o', str(exe)], capture_output=True, text=True)
    assert result.returncode == 0, result.stdout + result.stderr
    result = subprocess.run([str(exe)], cwd=tmp_path, capture_output=True, text=True)
    assert result.returncode == 0, result.stdout + result.stderr
