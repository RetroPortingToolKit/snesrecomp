"""Title-declared module observations reach generation and its cache key."""
import json
from pathlib import Path
import sys
import pytest

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT))
from tools import build_game
from tools.native_modules import declarations

def test_module_profile_forwarded(tmp_path,monkeypatch):
    # build() refuses build and cache folders on C: under Windows; on a machine
    # whose only drive is C:, the fixture cannot satisfy that rule.
    if sys.platform=='win32' and tmp_path.drive.lower()=='c:':
        pytest.skip('build_game refuses build/cache folders on C: and tmp_path is on C:')
    title=tmp_path/'title';title.mkdir();cfg=title/'recomp';cfg.mkdir()
    bank=cfg/'bank00.cfg';bank.write_text('func Start 8000\n')
    observations=title/'bs.json';observations.write_text('{}')
    image=tmp_path/'original.bin';image.write_bytes(b'original')
    (title/'identity.txt').write_text('expected_sha256 = '+'0'*64+'\n')
    module=dict(id='alternate',prefix='alt_',profiles=['bs.json'])
    metadata=dict(executable='game',identity='identity.txt',native_modules=[module])
    (title/'title.json').write_text(json.dumps(metadata))
    monkeypatch.setattr(build_game,'build_python',lambda *args:Path(sys.executable))
    monkeypatch.setattr(build_game,'generation_key',lambda *args:'fixture')
    monkeypatch.setattr(build_game,'tracked_inputs',lambda *args:[bank])
    calls=[]
    def run(argv,**kwargs):
        calls.append(list(map(str,argv)))
        if any('regen_project.py' in str(v) or 'v2_emit.py' in str(v) for v in argv):
            generated=Path(argv[argv.index('--out-dir')+1]);generated.mkdir(parents=True)
            (generated/'dispatch_v2.c').write_text('/* fixture */')
    monkeypatch.setattr(build_game,'run',run)
    build_game.build(title,image,tmp_path/'build',tmp_path/'cache',generate_only=True)
    emitted=next(c for c in calls if any('v2_emit.py' in v for v in c))
    assert emitted[emitted.index('--profile-manifest')+1]==str(observations)

def test_module_profile_content_is_an_input(tmp_path,monkeypatch):
    title=tmp_path/'title';title.mkdir();(title/'recomp').mkdir()
    profile=title/'observations.json';profile.write_text('{}')
    rom=tmp_path/'original';rom.write_bytes(b'original')
    metadata=dict(native_modules=[dict(id='alternate',prefix='alt_',profiles=['observations.json'])])
    monkeypatch.setattr(build_game,'tracked_inputs',lambda root,paths:
        [profile] if root==title and 'observations.json' in paths else [])
    before=build_game.generation_key(title,rom,metadata)
    profile.write_text('{"new": 1}')
    assert before!=build_game.generation_key(title,rom,metadata)

@pytest.mark.parametrize('name',['../escape.json','missing.json'])
def test_module_profile_is_a_title_file(tmp_path,name):
    (tmp_path/'recomp').mkdir()
    with pytest.raises(ValueError,match='profiles'):
        declarations(tmp_path,dict(native_modules=[dict(id='alternate',prefix='alt_',profiles=[name])]))
