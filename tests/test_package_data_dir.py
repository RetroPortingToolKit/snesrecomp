"""Packaging a title that declares a `data_dir` (docs/TITLE_BUILD.md): its mod
catalog is taken from, and staged into, that folder, where the executable
reads it; without one nothing moves."""
import json
from pathlib import Path
import shlex
import shutil
import subprocess
import sys

import pytest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import package_game  # noqa: E402
import title_fixture  # noqa: E402


def test_writable_dir():
    assert package_game.writable_dir({}) == Path('.')
    assert package_game.writable_dir({'data_dir': 'HackData'}) == Path('HackData')
    for bad in ('../x', 'a/b', '', '.hidden', 'a b', 3, 'NUL', 'con', 'Com1', 'lpt9.txt', 'saves',
                'Mods', 'logs', 'assets', 'trailing.'):
        with pytest.raises(ValueError):
            package_game.writable_dir({'data_dir': bad})


@pytest.mark.parametrize('data_dir', [None, 'HackData'])
def test_catalog_follows_data_dir(tmp_path, monkeypatch, data_dir):
    title = tmp_path / 'title'
    source = title / 'mods' / 'fixed' / 'packages' / 'p' / '1.0.0'
    source.mkdir(parents=True)
    (source / 'manifest.toml').write_text('id = "p"\n', encoding='utf-8')
    sources = {'packages/p/1.0.0/manifest.toml': source / 'manifest.toml'}
    monkeypatch.setattr(package_game, 'catalog_sources', lambda t, m: sources)
    metadata = {'mods': 'mods/fixed'}
    if data_dir:
        metadata['data_dir'] = data_dir
    build = tmp_path / 'build'
    built = build / (data_dir or '.') / 'mods' / 'preloaded' / 'packages' / 'p' / '1.0.0'
    built.mkdir(parents=True)
    (built / 'manifest.toml').write_text('id = "p"\n', encoding='utf-8')
    stage = tmp_path / 'stage'
    package_game.stage_catalog(title, build, stage, metadata)
    staged = stage / (data_dir or '.') / 'mods' / 'preloaded' / 'packages' / 'p' / '1.0.0' / 'manifest.toml'
    assert staged.is_file()
    if data_dir:
        assert not (stage / 'mods').exists()
    package_game.assert_catalog(title, metadata, stage)
    staged.write_text('id = "q"\n', encoding='utf-8')
    with pytest.raises(ValueError):
        package_game.assert_catalog(title, metadata, stage)


CMAKE = shutil.which('cmake')


@pytest.mark.skipif(CMAKE is None, reason='cmake required')
@pytest.mark.parametrize('name,ok', [('HackData', True), ('Hack-1.0', True), ('NUL', False),
                                     ('con', False), ('COM3.log', False), ('saves', False),
                                     ('Logs', False), ('trailing.', False), ('a b', False)])
def test_cmake_data_dir_rule(tmp_path, name, ok):
    """snesrecomp_add_game refuses the same names as packaging."""
    script = tmp_path / 'check.cmake'
    script.write_text(f'include("{(ROOT / "cmake" / "SnesTitleMetadata.cmake").as_posix()}")\n'
                      f'_snesrecomp_check_data_dir(title.json "{name}")\n', encoding='utf-8')
    run = subprocess.run([CMAKE, '-P', str(script)], capture_output=True, text=True)
    assert (run.returncode == 0) == ok, run.stderr


@pytest.mark.skipif(CMAKE is None, reason='cmake required')
@pytest.mark.parametrize('text,ok', [('Some Hack 1.1.5', True), ('Hack (patch.ips)', True),
                                     ('a;b', False), ('cost $5', False), ('tab\there', False),
                                     ('quote"', False), ('caf\u00e9', False)])
def test_cmake_title_text_rule(tmp_path, text, ok):
    script = tmp_path / 'check.cmake'
    script.write_text(f'include("{(ROOT / "cmake" / "SnesTitleMetadata.cmake").as_posix()}")\n'
                      'file(READ "${CMAKE_CURRENT_LIST_DIR}/value.txt" v)\n'
                      '_snesrecomp_check_title_text(title.json name "${v}")\n', encoding='utf-8')
    (tmp_path / 'value.txt').write_text(text, encoding='utf-8', newline='')
    run = subprocess.run([CMAKE, '-P', str(script)], capture_output=True, text=True)
    assert (run.returncode == 0) == ok, run.stderr


def _title(**changes):
    title = {'executable': 'Fixture', 'name': "Fixture's Game: Part 2", 'players': 1,
             'identity': 'rom_identity.txt', 'mods': 'NONE', 'widescreen': True, 'netplay': False,
             'cover': 'recomp/launcher/box art.tga', 'assets': [{'path': 'a.tga', 'destination': 'b.tga'}],
             'forbid_magic': {'4d5a': 'a program'}, 'data_dir': 'FixtureData',
             'fixed_content': {'name': 'Hack', 'patch_types': ['ips']}}
    title.update(changes)
    return title


BAD_METADATA = [
    ({'name': 'Game; Part 2'}, "name contains ';'"),
    ({'name': 'Game $5'}, "name contains '$'"),
    ({'name': 'Game\tTwo'}, 'name contains control character 9'),
    ({'name': 'Game\nTwo'}, 'name contains control character 10'),
    ({'name': 'Game\x7f'}, 'name contains control character 127'),
    ({'executable': 'Fixture;x'}, "executable contains ';'"),
    ({'identity': '$<1:x>'}, "identity contains '$'"),
    ({'mods': 'a;b'}, "mods contains ';'"),
    ({'cover': 'box${x}.tga'}, "cover contains '$'"),
    ({'program_name': 'Play; it'}, "program_name contains ';'"),
    ({'assets': [{'path': 'a.tga', 'destination': 'b.tga'}, {'path': 'a;b', 'destination': 'c'}]},
     "assets.1.path contains ';'"),
    ({'fixed_content': {'name': 'Hack', 'patch_types': ['ips', 'b\x01']}},
     'fixed_content.patch_types.1 contains control character 1'),
    ({'some_later_field': {'deep': ['x', {'y': 'a$b'}]}}, "some_later_field.deep.1.y contains '$'"),
    ({'some;key': 'x'}, "a key in '' contains ';'"),
]


def _cmake(args, **kwargs):
    run = subprocess.run([CMAKE, *map(str, args)], capture_output=True, text=True, timeout=300, **kwargs)
    return run.returncode, ' '.join((run.stdout + run.stderr).split())   # CMake wraps its messages


@pytest.mark.skipif(CMAKE is None, reason='cmake required')
def test_cmake_metadata_strings_accepts_a_title(tmp_path):
    script = tmp_path / 'check.cmake'
    script.write_text(f'include("{(ROOT / "cmake" / "SnesTitleMetadata.cmake").as_posix()}")\n'
                      'file(READ "${CMAKE_CURRENT_LIST_DIR}/title.json" json)\n'
                      '_snesrecomp_check_metadata_strings(title.json "${json}")\n', encoding='utf-8')
    for title in (_title(), _title(name='Pok\u00e9 \u6f22'), _title(assets=[], forbid_magic={})):
        (tmp_path / 'title.json').write_text(json.dumps(title, ensure_ascii=False), encoding='utf-8')
        code, output = _cmake(['-P', script])
        assert code == 0, output


@pytest.fixture(scope='module')
def fixture_title(tmp_path_factory):
    """A title the engine configures; each case changes its title.json and
    configures it again."""
    if not title_fixture.AVAILABLE:
        pytest.skip(title_fixture.NEEDS)
    folder = tmp_path_factory.mktemp('title')
    title_fixture.write_title(folder / 'Fixture', _title())
    (folder / 'Fixture' / 'CMakeLists.txt').write_text(title_fixture.project(
        'Fixture', title_fixture.ENGINE + 'snesrecomp_add_game(Fixture TIER2 SOURCES main.c)\n'), encoding='utf-8')
    (folder / 'Fixture' / 'recomp' / 'launcher').mkdir(parents=True)
    for asset in ('a.tga', 'recomp/launcher/box art.tga'):
        (folder / 'Fixture' / asset).write_bytes(b'')

    def configure(title):
        (folder / 'Fixture' / 'title.json').write_text(json.dumps(title, ensure_ascii=False), encoding='utf-8')
        return title_fixture.configure(folder / 'Fixture', folder / 'build')
    return configure, folder / 'build'


FIXED = {'name': 'Hack 1.2', 'patch_label': 'Hack 1.2 (hack.ips)', 'patch_types': ['ips'], 'patch_size': 5,
         'patch_sha256': '1' * 64, 'image_sha256': '2' * 64}


def test_configure_compiles_the_metadata_in(fixture_title):
    """The values reach the compiler whole: spaces, quotes and punctuation."""
    configure, build = fixture_title
    code, output = configure(_title(fixed_content=FIXED))
    assert code == 0, output[-3000:]
    arguments = [shlex.split(command)
                 for source, target, command in title_fixture.commands(build) if source.name == 'fixed_content.c']
    assert len(arguments) == 1
    for definition in ('-DSNESRECOMP_GAME_NAME="Fixture\'s Game: Part 2"', '-DSNESRECOMP_TITLE_DATA_DIR="FixtureData"',
                       '-DSNESRECOMP_FIXED_CONTENT_NAME="Hack 1.2"',
                       '-DSNESRECOMP_FIXED_CONTENT_PATCH_LABEL="Hack 1.2 (hack.ips)"',
                       '-DSNESRECOMP_FIXED_CONTENT_PATCH_PATTERNS="*.ips,*.IPS"'):
        assert definition in arguments[0], arguments[0]


@pytest.mark.parametrize('types,patterns', [(['BPS'], '*.bps,*.BPS'), (['ips', 'bps'], '*.ips,*.IPS,*.bps,*.BPS'),
                                            (None, '')])   # '': fixed_content.c offers both
def test_configure_offers_the_declared_patch_types(fixture_title, types, patterns):
    configure, build = fixture_title
    fixed = {key: value for key, value in FIXED.items() if key != 'patch_types'}
    code, output = configure(_title(fixed_content={**fixed, 'patch_types': types} if types else fixed))
    assert code == 0, output[-3000:]
    commands = [command for source, target, command in title_fixture.commands(build)
                if source.name == 'fixed_content.c']
    assert f'-DSNESRECOMP_FIXED_CONTENT_PATCH_PATTERNS="{patterns}"' in shlex.split(commands[0]), commands[0]


@pytest.mark.parametrize('change,expect', [
    *BAD_METADATA,
    # The name is compiled into a string.
    ({'name': 'A "game"'}, 'name must not contain quotes or backslashes'),
    ({'name': 'A\\game'}, 'name must not contain quotes or backslashes'),
    ({'data_dir': 'saves'}, 'data_dir must be one folder name'),
    ({'fixed_content': {**FIXED, 'name': 'The "hack"'}},
     'fixed_content.name must be printable ASCII without quotes'),
    ({'fixed_content': {**FIXED, 'patch_types': ['ips', 'xdelta']}},
     "fixed_content.patch_types: the engine applies ips and bps patches, not 'xdelta'"),
])
def test_configure_refuses_metadata(fixture_title, change, expect):
    """snesrecomp_add_game itself stops, naming the file, the field and the
    character, before anything is made of the value."""
    configure, _ = fixture_title
    code, output = configure(_title(**{'fixed_content': FIXED, **change}))   # valid but for `change`
    assert code != 0 and 'title.json' in output and expect in output, output[-1500:]


def _git_repo(path, files):
    path.mkdir(parents=True)
    subprocess.run(['git', 'init', '-q', str(path)], check=True)
    for name, text in files.items():
        (path / name).write_text(text, encoding='utf-8')
    subprocess.run(['git', '-C', str(path), 'add', '--', *files], check=True)


@pytest.mark.skipif(shutil.which('git') is None, reason='git required')
def test_settings_seeds_follow_data_dir_and_base(tmp_path):
    """A derived title's logging.ini (from its base) and its own config.ini go
    into its data_dir; README and the base's LICENSE beside the executable."""
    title = tmp_path / 'Derived'
    _git_repo(title, {'config.ini': '[General]\n', 'README.md': 'derived\n'})
    base = title / 'Base'
    _git_repo(base, {'logging.ini': '[logging]\n', 'LICENSE': 'base licence\n',
                     'README.md': 'base\n', 'config.ini': 'base config\n'})
    stage = tmp_path / 'stage'
    package_game.stage_settings(title, base, stage, {'data_dir': 'Derived'})
    got = sorted(p.relative_to(stage).as_posix() for p in stage.rglob('*') if p.is_file())
    assert got == ['Derived/config.ini', 'Derived/logging.ini', 'LICENSE', 'README.md']
    assert (stage / 'README.md').read_text() == 'derived\n'
    assert (stage / 'Derived' / 'config.ini').read_text() == '[General]\n'
    plain = tmp_path / 'plain'
    package_game.stage_settings(base, None, plain, {})
    assert sorted(p.name for p in plain.iterdir()) == ['LICENSE', 'README.md', 'config.ini', 'logging.ini']
