"""Behavioural regressions for source selection and safe degradation."""
from pathlib import Path
import subprocess
import pytest
from test_hle_func_seam import _compiler

ROOT=Path(__file__).resolve().parents[2]

@pytest.fixture(scope='module')
def selection_probe(tmp_path_factory):
    cc=_compiler()
    if not cc:pytest.skip('C compiler required')
    out=tmp_path_factory.mktemp('source-selection-fixes')/'probe.exe'
    runner=ROOT/'runner/src';auth=ROOT/'lib/recomp-net/src/auth'
    subprocess.run([cc,'-std=c11','-Wall','-Wextra','-Werror','-I',str(runner),
        '-I',str(auth),str(Path(__file__).with_name('source_selection_fixes.c')),
        str(runner/'program_sources.c'),str(runner/'program_source_cover.c'),str(auth/'rnet_sha256.c'),'-o',str(out)],check=True)
    return out

@pytest.mark.parametrize('case',[
    'D3_instruction_sites','D3_support_callback','D4_checksum_mapping','D4_roots','D8_labels',
    'D8_requirements','D8_pointer','D8_size','D8_metadata','D8_edit_size','D6_native_depth','D6_interpreter_depth','D6_data_only'])
def test_selection_contract(selection_probe,case):
    result=subprocess.run([str(selection_probe),case],capture_output=True,text=True)
    assert result.returncode==0,result.stdout+result.stderr
