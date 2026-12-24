"""A derived title (title.json "base_title", docs/TITLE_BUILD.md): a title
repository before its first commit, with its base title's checkout inside it.
Generation inputs inside the base are listed by the base; the build identity
covers both checkouts and follows edits in either."""
from pathlib import Path
import shutil
import subprocess
import sys

import pytest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import build_identity  # noqa: E402
import build_game  # noqa: E402

pytestmark = pytest.mark.skipif(shutil.which('git') is None, reason='git required')


def git(path, *args):
    subprocess.run(['git', '-C', str(path), '-c', 'user.name=t', '-c', 'user.email=t@t',
                    *args], check=True, capture_output=True)


@pytest.fixture
def derived(tmp_path):
    title = tmp_path / 'Derived'
    title.mkdir()
    git(title, 'init', '-q')
    (title / 'title.json').write_text('{"base_title": "Base"}\n', encoding='utf-8')
    base = title / 'Base'
    (base / 'recomp').mkdir(parents=True)
    git(base, 'init', '-q')
    (base / 'recomp' / 'bank00.cfg').write_text('a\n', encoding='utf-8')
    (base / 'notes.txt').write_text('n\n', encoding='utf-8')
    git(base, 'add', '.')
    git(base, 'commit', '-q', '-m', 'base')
    return title, base


def test_unborn_title_and_base_identity(derived):
    title, base = derived
    assert not build_identity.born(title)
    first = build_identity.sources(title, ROOT, ROOT, base)
    assert first['title']['commit'] == 'unborn'
    assert len(first['base']['commit']) == 40
    assert build_identity.sources(title, ROOT, ROOT, base) == first
    (title / 'title.json').write_text('{"base_title": "Base", "x": 1}\n', encoding='utf-8')
    second = build_identity.sources(title, ROOT, ROOT, base)
    assert second['title'] != first['title'] and second['base'] == first['base']
    (base / 'recomp' / 'bank00.cfg').write_text('b\n', encoding='utf-8')
    third = build_identity.sources(title, ROOT, ROOT, base)
    assert third['base'] != second['base']


def test_generation_inputs_inside_the_base_are_listed(derived):
    title, base = derived
    files = build_game.tracked_inputs(title, ['Base/recomp', 'profiles', 'rom_identity.txt'])
    assert [f.resolve() for f in files] == [(base / 'recomp' / 'bank00.cfg').resolve()]
    # A plain title keeps listing its own tracked paths.
    assert build_game.tracked_inputs(base, ['recomp']) == [base / 'recomp' / 'bank00.cfg']


def compiled(title, base, build):
    """A build record as build_game writes it, engine and UI from fixtures."""
    build.mkdir()
    (build / 'CMakeCache.txt').write_text('x\n', encoding='utf-8')
    (build / 'game.exe').write_bytes(b'x')
    build_identity.save(build, build_identity.sources(title, base, base, base), build / 'game.exe')
    return build_identity.verify(build, build_identity.sources(title, base, base, base), build / 'game.exe')


def test_recorded_inputs_cover_the_base(derived, tmp_path):
    title, base = derived
    (title / '.gitignore').write_text('Base/\n', encoding='utf-8')
    git(title, 'add', '.')
    git(title, 'commit', '-q', '-m', 'title')
    record = compiled(title, base, tmp_path / 'build')
    build_identity.verify_recorded_inputs(record, title, base, base, base)
    # A recorded base tree that is not its recorded commit's is refused.
    forged = {**record, 'sources': {**record['sources'], 'base': {
        **record['sources']['base'], 'build_input_tree_sha256': '0' * 64}}}
    with pytest.raises(ValueError, match='does not match its commit: base'):
        build_identity.verify_recorded_inputs(forged, title, base, base, base)
    # A base on one side only is a different source set, said in words.
    with pytest.raises(ValueError, match='source set differs: built from base, engine, title, ui'):
        build_identity.verify_recorded_inputs(record, title, base, base)


def test_recorded_inputs_of_an_unborn_title_are_refused_in_words(derived, tmp_path):
    title, base = derived
    record = compiled(title, base, tmp_path / 'build')
    with pytest.raises(ValueError, match='The title checkout had no commits when this was compiled') as refused:
        build_identity.verify_recorded_inputs(record, title, base, base, base)
    assert str(title) in str(refused.value) and 'Commit them and build again' in str(refused.value)


@pytest.mark.parametrize('metadata,where', [({}, '.'), ({'data_dir': 'FixtureData'}, 'FixtureData')])
def test_rom_hint_is_written_where_the_title_reads_it(tmp_path, metadata, where):
    """host_paths.h: rom.cfg is in the title's data_dir when it has one."""
    rom = tmp_path / 'original.sfc'
    build_game.write_rom_hint(tmp_path, metadata, rom)
    assert [p.relative_to(tmp_path).as_posix() for p in tmp_path.rglob('rom.cfg')] == \
        [(Path(where) / 'rom.cfg').as_posix()]
    hint = tmp_path / where / 'rom.cfg'
    assert hint.read_text(encoding='utf-8') == f'{rom}\n'
    build_game.write_rom_hint(tmp_path, metadata, tmp_path / 'other.sfc')    # a remembered pick stays
    assert hint.read_text(encoding='utf-8') == f'{rom}\n'
