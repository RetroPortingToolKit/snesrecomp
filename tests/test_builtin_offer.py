"""title.json "builtin_mods" (docs/TITLE_BUILD.md): an executable whose code
implements more built-in mods than its title offers. The others are absent
even when their manifests are in the mods folder, and that is said; everybody
else's mods are not affected, also when they use the plugin of an absent
built-in; a title that declares nothing offers whatever it finds."""
import os
from pathlib import Path
import shutil
import subprocess
import zipfile

import pytest

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / 'runner' / 'src'
CORE = ROOT / 'external' / 'shared-cores' / 'recomp-mod-core'
CXX = os.environ.get('CXX') or shutil.which('g++') or shutil.which('clang++')
CMAKE = shutil.which('cmake')

pytestmark = pytest.mark.skipif(not CXX or not CMAKE or not (CORE / 'src' / 'runtime.cpp').is_file(),
                                reason='a C++17 compiler, cmake and the shared-core submodule required')


def feature(name, plugin=None, *options):
    text = f'[[feature]]\nid = "{name}"\nname = "{name}"\ndefault_enabled = false\n'
    for option in options:
        text += option.replace('FEATURE', name)
    return text + (f'[[plugin]]\nfeature = "{name}"\nid = "{plugin}"\n' if plugin else '')


def switch(name):
    return f'[[option]]\nfeature = "FEATURE"\nid = "{name}"\nlabel = "{name}"\ntype = "boolean"\ndefault = "false"\n'


def choice(name, default, *values):
    return (f'[[option]]\nfeature = "FEATURE"\nid = "{name}"\nlabel = "{name}"\ntype = "choice"\n'
            f'default = "{default}"\n' + ''.join(f'[[option.choice]]\nvalue = "{v}"\nlabel = "{v}"\n' for v in values))


def package(catalog, name, *features, version='1.0.0'):
    folder = catalog / 'packages' / name / version
    folder.mkdir(parents=True, exist_ok=True)
    (folder / 'manifest.toml').write_text(
        f'format_version = 1\nid = "{name}"\nversion = "{version}"\nname = "The \\"{name}\\" mods; all of them"\n'
        'resolver = "declarative"\n[[target]]\ngame_id = "test"\nrom_sha256 = "' + '0' * 64 + '"\n' +
        ''.join(features), encoding='utf-8')
    return folder / 'manifest.toml'


PARTLY_ALL = (feature('kept', 'test.plugin.kept', switch('kept'), switch('gone'), choice('mode', 'b', 'a', 'b')),
              feature('gone', 'test.plugin.gone'), feature('rival', 'test.plugin.shared'), feature('setting'))
PARTLY_OFFERED = (feature('kept', 'test.plugin.kept', switch('kept'), choice('mode', 'a', 'a')),)
WITHHELD = feature('extra', 'test.plugin.gone')


def program_catalog(root):
    package(root, 'test.partly', *PARTLY_ALL)
    package(root, 'test.withheld', WITHHELD)
    package(root, 'test.sharing', feature('sharing', 'test.plugin.shared'))
    # Two versions of one package: each is the program's own.
    package(root, 'test.versions', feature('old'), feature('both'))
    package(root, 'test.versions', feature('new'), feature('both'), version='2.0.0')


def title_catalog(root):
    package(root, 'test.partly', *PARTLY_OFFERED)
    package(root, 'test.versions', feature('both'), version='2.0.0')
    package(root, 'test.sharing', feature('sharing', 'test.plugin.shared'))


@pytest.fixture(scope='module')
def build(tmp_path_factory):
    tmp = tmp_path_factory.mktemp('offer')
    program_catalog(tmp / 'program'), title_catalog(tmp / 'title')
    # The generator snesrecomp_add_game runs.
    script = tmp / 'offer.cmake'
    script.write_text(f'include("{(ROOT / "cmake" / "SnesTitleMetadata.cmake").as_posix()}")\n'
                      '_snesrecomp_write_builtin_offer("${OUT}" "${PROGRAM}" "${OFFERED}")\n', encoding='utf-8')
    subprocess.run([CMAKE, f'-DOUT={(tmp / "offer.cpp").as_posix()}', f'-DPROGRAM={(tmp / "program").as_posix()}',
                    f'-DOFFERED={(tmp / "title").as_posix()}', '-P', str(script)], check=True, capture_output=True)
    includes = ['-I', str(SRC), '-I', str(CORE / 'include')]
    sources = [ROOT / 'tests/mod_resources/builtin_offer_test.cpp', ROOT / 'tests/mod_resources/no_native_program.cpp',
               SRC / 'mod_runtime.cpp', CORE / 'src/runtime.cpp', CORE / 'src/rmod_crc32.c',
               CORE / 'src/rmod_sha256.c', SRC / 'sha256.c', SRC / 'snes/tier2_capture.c', SRC / 'crc32.c',
               SRC / 'rom_identity.c', SRC / 'sha1.c']
    cc = os.environ.get('CC') or shutil.which('gcc') or shutil.which('clang')
    objects = []
    for source in [*sources, tmp / 'offer.cpp']:
        cxx = source.suffix == '.cpp'
        objects.append(tmp / (source.stem + source.suffix.replace('.', '_') + '.o'))
        run = subprocess.run([CXX if cxx else cc, '-std=c++17' if cxx else '-std=c11', '-O1', '-Wall', '-Wextra',
                              *includes, '-c', str(source), '-o', str(objects[-1])], capture_output=True, text=True)
        assert run.returncode == 0, run.stderr[-3000:]
    exes = {}
    for name, linked in (('declares', objects), ('plain', objects[:-1])):
        exes[name] = tmp / f'{name}.exe'
        run = subprocess.run([CXX, *map(str, linked), '-o', str(exes[name])], capture_output=True, text=True)
        assert run.returncode == 0, run.stderr[-3000:]
    return exes


def enable(root, **packages):
    text = 'format_version = 1\n'
    for name, features in packages.items():
        name = name.replace('_', '.')
        text += f'[[package]]\nid = "{name}"\nversion = "1.0.0"\n'
        for item, values in features.items():
            text += f'[[feature]]\npackage_id = "{name}"\nid = "{item}"\nenabled = true\n'
            if values:
                text += '[feature.values]\n' + ''.join(f'{k} = "{v}"\n' for k, v in values.items())
    (root / 'state.toml').write_text(text, encoding='utf-8')


def output(exe, root, *archives):
    run = subprocess.run([str(exe), str(root), *map(str, archives)], capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr
    return run.stdout.splitlines(), run.stderr.splitlines()


def lines(exe, root, *archives):
    return output(exe, root, *archives)[0]


EVERYTHING = dict(test_partly={'kept': {'kept': 'true', 'gone': 'true', 'mode': 'b'}, 'gone': {}, 'setting': {}},
                  test_withheld={'extra': {}}, test_sharing={'sharing': {}})


def test_unlisted_builtins_are_absent(build, tmp_path):
    """The other executable's packages, and its saved choices, dropped in."""
    program_catalog(tmp_path)
    enable(tmp_path, **EVERYTHING)
    got, log = output(build['declares'], tmp_path)
    assert [l for l in got if l.startswith('package test')] == ['package test.partly', 'package test.sharing',
                                                               'package test.versions', 'package test.versions']
    # Every id left out is said, once. Packages load in the folder's own order.
    assert sorted(l for l in log if 'does not offer' in l) == [
        'mods: test.partly 1.0.0: this game does not offer gone, rival, setting, kept.gone, kept.mode=b',
        'mods: test.versions 1.0.0: this game does not offer old',
        'mods: test.versions 2.0.0: this game does not offer new',
        'mods: test.withheld 1.0.0: this game does not offer this built-in package: extra']
    assert [l for l in got if l.startswith('on test')] == ['on test.partly: kept', 'on test.sharing: sharing']
    assert [l for l in got if l.startswith('option')] == ['option kept=true', 'option mode=a']
    assert [l for l in got if l.startswith('ran')] == ['ran kept', 'ran shared']
    assert 'offered 101' in got and not any(l.startswith(('commit', 'error')) for l in got)


def test_listed_builtins_are_present(build, tmp_path):
    title_catalog(tmp_path)
    enable(tmp_path, test_partly={'kept': {'kept': 'true', 'mode': 'a'}}, test_sharing={'sharing': {}})
    got, log = output(build['declares'], tmp_path)
    assert not [l for l in log if 'does not offer' in l]
    assert [l for l in got if 'snesrecomp' not in l] == [
        'package test.partly', 'package test.sharing', 'package test.versions', 'on test.partly: kept', 'on test.sharing: sharing',
        'option kept=true', 'option mode=a', 'offered 101', 'ran kept', 'ran shared']


def archive(tmp_path, manifest):
    path = tmp_path / (manifest.parent.parent.name + '.snesmod')
    with zipfile.ZipFile(path, 'w') as z:
        z.write(manifest, 'manifest.toml')
    return path


def test_other_packages_are_accepted(build, tmp_path):
    """Somebody else's mod installs and runs, also under feature names of
    withheld built-ins, and also with a newer build of an offered built-in."""
    root, sources = tmp_path / 'mods', tmp_path / 'sources'
    title_catalog(root)
    theirs = archive(tmp_path, package(sources, 'other.mod', feature('gone', 'test.plugin.kept'), feature('data')))
    newer = archive(tmp_path, package(sources, 'test.withheld', WITHHELD, feature('added')))
    enable(root, other_mod={'gone': {}, 'data': {}}, test_withheld={'added': {}, 'extra': {}})
    got, log = output(build['declares'], root, newer, theirs)
    # The player is told what an install left out; the log says it once, though
    # each install reads the folder again.
    assert got[:4] == ['installed test.withheld', 'notice Installed without what this game does not offer: extra.',
                       'installed other.mod', 'notice ']
    assert [l for l in log if 'does not offer' in l] == ['mods: test.withheld 1.0.0: this game does not offer extra']
    assert 'on other.mod: gone,data' in got and 'on test.withheld: added' in got
    assert [l for l in got if l.startswith(('ran', 'commit'))] == ['ran kept']


def test_installing_a_withheld_builtin_says_so(build, tmp_path):
    root, sources = tmp_path / 'mods', tmp_path / 'sources'
    title_catalog(root)
    blob = archive(tmp_path, package(sources, 'test.withheld', WITHHELD))
    got = lines(build['declares'], root, blob)
    assert got[0].startswith('refused ') and got[0].endswith('is part of the program, and this game does not offer it.')
    assert not (root / 'packages' / 'test.withheld').exists()


def test_other_package_may_use_the_plugin_of_a_withheld_builtin(build, tmp_path):
    """Withholding is about this program's own packages. Whether that plugin can
    act on this image is for its own guards (mod_group.h) to say: the plan is
    accepted and the plugin is started, with the player's other mods."""
    program_catalog(tmp_path)
    package(tmp_path, 'other.mod', feature('back', 'test.plugin.gone'), feature('data'))
    enable(tmp_path, other_mod={'back': {}, 'data': {}}, test_partly={'kept': {}, 'gone': {}},
           test_withheld={'extra': {}})
    got = lines(build['declares'], tmp_path)
    assert not [l for l in got if l.startswith(('commit', 'error'))]
    assert [l for l in got if l.startswith('on ')] == ['on other.mod: back,data', 'on test.partly: kept']
    assert [l for l in got if l.startswith('ran')] == ['ran gone', 'ran kept']


def test_an_unregistered_plugin_is_still_a_refusal(build, tmp_path):
    """As in every title: a plugin this program does not contain cannot be left
    out in silence."""
    package(tmp_path, 'other.mod', feature('missing', 'other.plugin.unknown'))
    enable(tmp_path, other_mod={'missing': {}})
    assert [l for l in lines(build['declares'], tmp_path) if l.startswith('commit')]


def test_without_a_declaration_everything_is_offered(build, tmp_path):
    program_catalog(tmp_path)
    enable(tmp_path, test_partly=EVERYTHING['test_partly'], test_sharing={'sharing': {}})
    got = lines(build['plain'], tmp_path)
    assert [l for l in got if l.startswith('package test')] == ['package test.partly', 'package test.sharing',
                                                               'package test.versions', 'package test.versions',
                                                               'package test.withheld']
    assert 'on test.partly: kept,gone,setting' in got and 'offered 111' in got
    assert {'option gone=true', 'option mode=b', 'ran kept', 'ran gone', 'ran shared'} <= set(got)


@pytest.mark.parametrize('value,accepted', [
    ('mods/preloaded', True), ('base/mods..old/x', True), ('Base-1.0/mods', True),
    ('../other/mods', False), ('base/../../mods', False), ('base/..', False), ('..\\mods', False),
    ('/srv/mods', False), ('\\\\server\\mods', False), ('C:/mods', False), ('~/mods', False), ('', False)])
def test_the_catalog_is_inside_the_title(tmp_path, value, accepted):
    script = tmp_path / 'inside.cmake'
    script.write_text(f'include("{(ROOT / "cmake" / "SnesTitleMetadata.cmake").as_posix()}")\n'
                      f'_snesrecomp_check_inside_path(title.json builtin_mods [=[{value}]=])\n', encoding='utf-8')
    run = subprocess.run([CMAKE, '-P', str(script)], capture_output=True, text=True)
    assert (run.returncode == 0) == accepted, run.stderr
    assert accepted or 'builtin_mods must be a path inside this title' in ' '.join(run.stderr.split())
