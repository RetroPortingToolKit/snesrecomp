"""A derived title's project nests its base title's (docs/TITLE_BUILD.md,
"base_title"), and both executables are built. The engine loads once for the
two; its per-file settings must reach the nested directory as well, or the
base compiles the same engine sources differently -- or, for a definition
without a fallback in the code, not at all. What each executable is seeded
with (config.ini, rom.cfg, its mod catalog) is its own project's."""
import re
import subprocess

import pytest

import title_fixture
from title_fixture import CMAKE, ENGINE, ROOT, configure, metadata, project, write_title

pytestmark = pytest.mark.skipif(not title_fixture.AVAILABLE, reason=title_fixture.NEEDS)


def _definitions(build):
    """{target: {engine source: definitions}} as handed to the compiler."""
    targets = {}
    for source, target, command in title_fixture.commands(build):
        if source.is_relative_to(ROOT / 'runner' / 'src'):
            found = set(re.findall(r'(?<=\s)-D(\S+)', command))
            targets.setdefault(target, {})[source.relative_to(ROOT).as_posix()] = {
                d for d in found if not d.startswith('SNESRECOMP_APPLICATION_ID=')}
    return targets


@pytest.mark.parametrize('base_includes_engine', [True, False])
def test_nested_base_compiles_engine_sources_the_same(tmp_path, base_includes_engine):
    derived, base, build = tmp_path / 'Derived', tmp_path / 'Derived' / 'Base', tmp_path / 'build'
    write_title(derived, metadata('DerivedGame'))
    write_title(base, metadata('BaseGame'))
    (derived / 'CMakeLists.txt').write_text(project(
        'Derived', ENGINE + 'add_subdirectory(Base)\nsnesrecomp_add_game(DerivedGame TIER2 SOURCES main.c)\n'),
        encoding='utf-8')
    (base / 'CMakeLists.txt').write_text(project(
        'Base', (ENGINE if base_includes_engine else '') +
        # A title's own test of an engine source, before its game exists.
        ('add_executable(base_test main.c "${SNESRECOMP_ROOT}/runner/src/crc32.c")\n'
         if base_includes_engine else '') +
        'snesrecomp_add_game(BaseGame TIER2 SOURCES main.c)\n'), encoding='utf-8')
    code, output = configure(derived, build)
    assert code == 0, output[-3000:]

    targets = _definitions(build)
    game, nested = targets['DerivedGame'], targets['BaseGame']
    assert len(game) > 50 and game.keys() == nested.keys()
    differing = {source: sorted(game[source] ^ nested[source])
                 for source in game if game[source] != nested[source]}
    assert not differing, differing
    # The one the compiler cannot do without, in both.
    for sources in (game, nested):
        assert any(d.startswith('SNESRECOMP_REVIEW_SOURCE=')
                   for d in sources['runner/src/desktop/host_main.c'])
    if base_includes_engine:
        assert 'SNESRECOMP_CRC32_SLICES=8' in targets['base_test']['runner/src/crc32.c']


def _package(title, name):
    folder = title / 'mods' / 'preloaded' / 'packages' / name / '1.0.0'
    folder.mkdir(parents=True)
    (folder / 'manifest.toml').write_text(f'id = "{name}"\n', encoding='utf-8')


# What snesrecomp_add_game does for its own target, on one that links quickly.
SEEDS = '''
add_executable({0}_seeds main.c)
set_target_properties({0}_seeds PROPERTIES SNESRECOMP_DATA_DIR "{1}")
snesrecomp_target_config_seed({0}_seeds)
snesrecomp_target_rom_cache({0}_seeds)
snesrecomp_target_mod_catalog({0}_seeds "${{CMAKE_CURRENT_SOURCE_DIR}}/mods/preloaded")
'''


def test_each_executable_is_seeded_from_its_own_project(tmp_path):
    derived, base, build = tmp_path / 'Derived', tmp_path / 'Derived' / 'Base', tmp_path / 'build'
    for folder, name, data_dir in ((derived, 'Derived', 'DerivedData'), (base, 'Base', None)):
        title = metadata(name + 'Game', mods='mods/preloaded')
        if data_dir:
            title['data_dir'] = data_dir
        write_title(folder, title)
        (folder / 'config.ini').write_text(name + ' config\n', encoding='utf-8')
        (folder / 'rom.cfg').write_text(name + ' rom\n', encoding='utf-8')
        _package(folder, name.lower() + '.mods')
        (folder / 'CMakeLists.txt').write_text(project(
            name, ENGINE + ('add_subdirectory(Base)\n' if data_dir else '') +
            f'snesrecomp_add_game({name}Game TIER2 SOURCES main.c)\n' +
            SEEDS.format(name, data_dir or '')), encoding='utf-8')
    code, output = configure(derived, build)
    assert code == 0, output[-3000:]
    # The games themselves: which file their build step copies where.
    copies = set(re.findall(r'-DSRC=(\S+) -DDST=(\S+)', (build / 'build.ninja').read_text(encoding='utf-8')))
    copies = {(s.replace('$:', ':'), d.replace('$:', ':')) for s, d in copies}
    for name, folder, data in (('Derived', derived, 'DerivedData/'), ('Base', base, 'Base/')):
        for file in ('config.ini', 'rom.cfg'):
            assert [s for s, d in copies if d.endswith('build/' + data + file) and 'seeds' not in d
                    ] == [(folder / file).as_posix()], (name, file, copies)
    # And run it.
    run = subprocess.run([CMAKE, '--build', build, '--target', 'Derived_seeds', 'Base_seeds'],
                         capture_output=True, text=True, timeout=600)
    assert run.returncode == 0, run.stdout[-3000:] + run.stderr[-3000:]
    for name, own in (('Derived', build / 'DerivedData'), ('Base', build / 'Base')):
        assert (own / 'config.ini').read_text() == name + ' config\n'
        assert (own / 'rom.cfg').read_text() == name + ' rom\n'
        assert [p.name for p in (own / 'mods' / 'preloaded' / 'packages').iterdir()] == [name.lower() + '.mods']
    assert not (build / 'config.ini').exists()


@pytest.mark.parametrize('forgets', ['Derived', 'Base', None])
def test_each_title_answers_for_its_own_catalog(tmp_path, forgets):
    """A catalog no target declares stops the configure, naming that catalog,
    whichever of the two projects forgot it."""
    derived, base = tmp_path / 'Derived', tmp_path / 'Derived' / 'Base'
    for folder, name in ((derived, 'Derived'), (base, 'Base')):
        write_title(folder, metadata(name))
        _package(folder, name.lower() + '.mods')
        (folder / 'CMakeLists.txt').write_text(project(
            name, ENGINE + ('add_subdirectory(Base)\n' if folder == derived else '') + 'add_executable(' + name +
            ' main.c)\n' + ('' if name == forgets else
                            f'snesrecomp_target_mod_catalog({name} "${{CMAKE_CURRENT_SOURCE_DIR}}/mods/preloaded")\n')),
            encoding='utf-8')
    code, output = configure(derived, tmp_path / 'build')
    if not forgets:
        assert code == 0, output[-3000:]
        return
    folder = derived if forgets == 'Derived' else base
    assert code != 0 and f'{folder.as_posix()}/mods/preloaded/packages: {forgets.lower()}.mods' in output, output[-3000:]
