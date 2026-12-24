"""A real language switch must update source selection with its image write."""
from pathlib import Path
import shutil,subprocess
import pytest
from test_hle_func_seam import _compiler

ROOT=Path(__file__).resolve().parents[2]

def test_translation_image_write_updates_native_selection(tmp_path):
    cc=_compiler();cxx=shutil.which('g++')
    if not cc or not cxx:pytest.skip('C and C++ compilers required')
    runner=ROOT/'runner/src';auth=ROOT/'lib/recomp-net/src/auth'
    objects=[]
    for source in [runner/'program_sources.c',runner/'program_source_cover.c',auth/'rnet_sha256.c']:
        obj=tmp_path/(source.stem+'.o');objects.append(obj)
        subprocess.run([cc,'-std=c11','-O1','-ffunction-sections','-fdata-sections',
            '-I',str(runner),'-I',str(auth),'-c',str(source),'-o',str(obj)],check=True)
    exe=tmp_path/'translation.exe'
    subprocess.run([cxx,'-std=c++20','-O1','-ffunction-sections','-fdata-sections',
        '-I',str(runner),'-I',str(auth),str(Path(__file__).with_name('text_xlate_source_edit.cpp')),
        *map(str,objects),'-Wl,--gc-sections','-o',str(exe)],check=True)
    result=subprocess.run([str(exe)],capture_output=True,text=True)
    assert result.returncode==0,result.stdout+result.stderr
