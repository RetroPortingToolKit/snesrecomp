"""Which checkouts a title is packaged from (tools/title_sources.py): a plain
title pins the engine and the launcher; a derived one (title.json
"base_title") pins its base, which pins them. Every packaging tool uses it."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

import pytest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import build_game  # noqa: E402
import build_identity  # noqa: E402
import package_game  # noqa: E402
import title_sources  # noqa: E402

pytestmark = pytest.mark.skipif(shutil.which('git') is None, reason='git required')


def git(root, *args):
    return subprocess.run(['git', '-C', str(root), '-c', 'user.name=t', '-c', 'user.email=t@t', *args],
                          check=True, capture_output=True, text=True).stdout.strip()


def commit(root, message='x', **pins):
    """Commit ROOT with its submodules at the revisions their folders have
    (or PINS gives), as the tip of its default branch."""
    for folder in [p.parent.name for p in root.glob('*/.git')]:
        sha = pins.get(folder.replace('-', '_')) or git(root / folder, 'rev-parse', 'HEAD')
        git(root, 'update-index', '--add', '--cacheinfo', f'160000,{sha},{folder}')
    git(root, 'add', '--', *[p.name for p in root.iterdir() if p.is_file()])
    git(root, 'commit', '-q', '-m', message)
    git(root, 'update-ref', 'refs/remotes/origin/main', 'HEAD')
    git(root, 'symbolic-ref', 'refs/remotes/origin/HEAD', 'refs/remotes/origin/main')
    return git(root, 'rev-parse', 'HEAD')


def repo(root, **files):
    root.mkdir(parents=True)
    git(root, 'init', '-q')
    for name, text in files.items():
        (root / name).write_text(text, encoding='utf-8', newline='')
    return root


def plain_title(root, metadata='{}'):
    """A title with its engine and launcher checkouts, committed."""
    repo(root)
    (root / 'title.json').write_text(metadata, encoding='utf-8')
    commit(repo(root / 'snesrecomp', engine='1'))
    commit(repo(root / 'recomp-ui', ui='1'))
    commit(root)
    return root


@pytest.fixture
def plain(tmp_path, monkeypatch):
    title = plain_title(tmp_path / 'Plain')
    monkeypatch.setattr(title_sources, 'ENGINE', title / 'snesrecomp')
    return title


@pytest.fixture
def derived(tmp_path, monkeypatch):
    title = repo(tmp_path / 'Derived')
    (title / 'title.json').write_text('{"base_title": "Base"}', encoding='utf-8')
    base = plain_title(title / 'Base')
    commit(title)
    monkeypatch.setattr(title_sources, 'ENGINE', base / 'snesrecomp')
    return title


def check(title, purpose='release', build=None):
    """The source checks of a package run."""
    package_game.assert_release_sources(title, build)
    package_game.assert_source_history(title, purpose)


def cache(folder, ui, engine):
    folder.mkdir()
    (folder / 'CMakeCache.txt').write_text(f'RECOMP_UI_ROOT:PATH={ui.as_posix()}\n'
                                           f'SNESRECOMP_ROOT:PATH={engine.as_posix()}\n', encoding='utf-8')
    return folder


def test_plain_title(plain, tmp_path):
    found = title_sources.resolve(plain)
    engine, ui = plain / 'snesrecomp', plain / 'recomp-ui'
    assert found.roots == (plain, engine, ui) and found.base is None and found.engine_checkout == engine
    assert found.pins == ((plain, 'snesrecomp', engine, 'engine'), (plain, 'recomp-ui', ui, 'UI'))
    check(plain, build=cache(tmp_path / 'build', ui, engine))
    with pytest.raises(ValueError, match='Release build RECOMP_UI_ROOT must use'):
        check(plain, build=cache(tmp_path / 'other', tmp_path, engine))
    # A title from before title.json is a plain one.
    (plain / 'title.json').unlink()
    assert title_sources.resolve(plain) == found
    with pytest.raises(FileNotFoundError):
        title_sources.resolve(plain, 'variants/no.json')


def test_derived_title(derived, tmp_path):
    base = derived / 'Base'
    engine, ui = base / 'snesrecomp', base / 'recomp-ui'
    found = title_sources.resolve(derived)
    assert found.roots == (derived, base, engine, ui) and found.engine_checkout == engine
    assert found.pins == ((derived, 'Base', base, 'base title'), (base, 'snesrecomp', engine, 'engine'),
                          (base, 'recomp-ui', ui, 'UI'))
    assert title_sources.resolve(derived, {'base_title': 'Base'}) == found
    check(derived, build=cache(tmp_path / 'build', ui, engine))
    check(derived, 'review')
    # The base stays a title of its own.
    check(base)


def test_plain_pins(plain):
    commit(plain, 'old launcher', recomp_ui=git(plain / 'snesrecomp', 'rev-parse', 'HEAD'))
    with pytest.raises(ValueError, match='^Title UI pin differs from the actual UI checkout$'):
        package_game.assert_source_history(plain, 'release')
    commit(plain, 'right again')
    (plain / 'snesrecomp' / 'engine').write_text('2', encoding='utf-8')
    commit(plain / 'snesrecomp')
    with pytest.raises(ValueError, match='^Title engine pin differs from the compiled engine inputs$'):
        package_game.assert_source_history(plain, 'release')


def test_dirty_base(derived):
    (derived / 'Base' / 'title.json').write_text('{"x": 1}', encoding='utf-8')
    with pytest.raises(ValueError) as error:
        check(derived)
    assert f"uncommitted changes: {derived / 'Base'}\n M title.json" in str(error.value)


def test_base_pin_mismatch(derived):
    base = derived / 'Base'
    (base / 'new.c').write_text('x', encoding='utf-8')
    commit(base)
    with pytest.raises(ValueError, match='uncommitted changes'):        # the title shows its submodule moved
        check(derived)
    with pytest.raises(ValueError, match='^Title base title pin differs from the actual base title checkout$'):
        package_game.assert_source_history(derived, 'release')
    commit(derived)
    check(derived)


def test_base_pins_engine_and_launcher(derived):
    base = derived / 'Base'
    for folder, message in (('recomp-ui', 'Base title UI pin differs'), ('snesrecomp', 'Base title engine pin differs')):
        (base / folder / 'more').write_text('x', encoding='utf-8')
        commit(base / folder)
        with pytest.raises(ValueError, match=message):
            package_game.assert_source_history(derived, 'release')
        commit(base)
        commit(derived)
        check(derived)


def test_base_outside_its_history(derived):
    base = derived / 'Base'
    before = git(base, 'rev-parse', 'HEAD')
    (base / 'new.c').write_text('x', encoding='utf-8')
    commit(base)
    commit(derived)
    git(base, 'update-ref', 'refs/remotes/origin/main', before)
    with pytest.raises(ValueError, match='outside its required default history: .*Base$'):
        package_game.assert_source_history(derived, 'release')
    package_game.assert_source_history(derived, 'review')


def test_base_that_is_no_submodule(derived):
    git(derived, 'rm', '-q', '--cached', 'Base')
    git(derived, 'commit', '-q', '-m', 'unpinned')
    git(derived, 'update-ref', 'refs/remotes/origin/main', 'HEAD')
    with pytest.raises(ValueError, match='does not pin its base title as a submodule: Base'):
        package_game.assert_source_history(derived, 'release')


@pytest.mark.parametrize('which', ['Plain', 'Derived'])
def test_title_without_commits(tmp_path, monkeypatch, which):
    if which == 'Derived':
        title = repo(tmp_path / which)
        (title / 'title.json').write_text('{"base_title": "Base"}', encoding='utf-8')
        owner = plain_title(title / 'Base')
    else:
        title = owner = repo(tmp_path / which)
        commit(repo(title / 'snesrecomp', engine='1'))
        commit(repo(title / 'recomp-ui', ui='1'))
    monkeypatch.setattr(title_sources, 'ENGINE', owner / 'snesrecomp')
    with pytest.raises(ValueError) as error:
        check(title)
    assert str(error.value) == (f'Release source has no commits yet: {title}\n'
                                'Commit it (with its submodules pinned) before packaging.')


def test_folder_that_is_no_checkout(derived):
    shutil.rmtree(derived / 'Base' / 'recomp-ui' / '.git', onerror=lambda f, p, e: (os.chmod(p, 0o700), f(p)))
    with pytest.raises(ValueError, match='not an initialized checkout: .*recomp-ui'):
        check(derived)


@pytest.mark.parametrize('folder', ['../x', '/x', 'a/../../x', 'c:/x', 'a\\b', '', '.', 3])
def test_base_folder_stays_inside(plain, folder):
    with pytest.raises(ValueError, match='base_title must name a folder inside the title'):
        title_sources.resolve(plain, {'base_title': folder})


def test_missing_base(plain):
    with pytest.raises(ValueError, match="The base title's checkout is missing: .*Nowhere"):
        title_sources.resolve(plain, {'base_title': 'Nowhere'})


class Compiled(Exception):
    pass


@pytest.mark.parametrize('define', [None, 'Elsewhere'])
@pytest.mark.parametrize('kind', ['plain', 'derived'])
def test_build_identifies_the_same_checkouts(tmp_path, monkeypatch, kind, define):
    """build_game records the checkouts packaging looks at."""
    if os.name == 'nt' and tmp_path.drive.lower() == 'c:':
        pytest.skip('build_game refuses C: work folders; use --basetemp on another drive')
    title = tmp_path / 'T'
    base = title / 'Base' if kind == 'derived' else None
    for folder in filter(None, (base, title)):
        folder.mkdir(parents=True, exist_ok=True)
    (title / 'title.json').write_text(json.dumps({'executable': 'x', **({'base_title': 'Base'} if base else {})}),
                                      encoding='utf-8')
    (tmp_path / 'rom').write_bytes(b'x')

    def recorded(*roots):
        raise Compiled(*roots)
    monkeypatch.setattr(build_game, 'run', lambda *a, **k: None)
    monkeypatch.setattr(build_game, 'generation_key', lambda *a: 'k')
    # Checkout identity is independent of the installed compiler and build tools.
    monkeypatch.setattr(build_game, 'optional_tools', lambda **kwargs: [])
    monkeypatch.setattr(build_game, 'cmake_compilers', lambda **kwargs: [])
    monkeypatch.setattr(build_identity, 'sources', recorded)
    defines = [f'-DRECOMP_UI_ROOT={tmp_path / define}'] if define else []
    with pytest.raises(Compiled) as seen:
        build_game.build(title, tmp_path / 'rom', tmp_path / 'b', tmp_path / 'c', definitions=defines)
    ui = tmp_path / define if define else (base or title) / 'recomp-ui'
    assert seen.value.args == (title, build_game.ENGINE, ui, base)


def receipt(folder, title, base, owner, **changes):
    head = {k: git(r, 'rev-parse', 'HEAD') for k, r in
            (('title', title), ('sdk', owner / 'snesrecomp'), ('ui', owner / 'recomp-ui'))}
    artifact = b'\x7fELF\x02\x01' + bytes(12) + (62).to_bytes(2, 'little') + b' 1.2.3 '
    digest = hashlib.sha256(artifact).hexdigest()
    identity = {'target': 'Game', 'version': '1.2.3', 'titleSource': head['title'], 'sdkSource': head['sdk'],
                'uiSource': head['ui'], 'generatedCorpusSha256': '0' * 64, 'reusedObjectsSha256': '0' * 64,
                'compiledTUs': 1,
                'profile': {'raster': 'r', 'frame': 'HLE', 'apuTime': 'NATIVE', 'dspMix': 'NATIVE',
                            'executionDefault': 'on', 'host': 'Linux-x86_64', 'trace': False, 'lua': False, 'sdl': 'SDL3'}}
    if base:
        identity['baseSource'] = git(base, 'rev-parse', 'HEAD')
    identity.update(changes)
    identity = {k: v for k, v in identity.items() if v is not None}
    folder.mkdir(exist_ok=True)
    (folder / 'game').write_bytes(artifact)
    canonical = json.dumps(identity, sort_keys=True, separators=(',', ':')).encode()
    (folder / 'receipt.json').write_text(json.dumps({'buildIdentity': identity, 'artifactSha256': digest,
        'buildIdentitySha256': hashlib.sha256(canonical).hexdigest()}), encoding='utf-8')
    run = subprocess.run([sys.executable, '-B', str(ROOT / 'tools/release/verify_prebuilt.py'), str(folder / 'game'),
                          digest, str(folder / 'receipt.json'), '1.2.3', str(title), 'Game', 'prod', 'OFF', 'SDL3', ''],
                         capture_output=True, text=True)
    return run.stdout.strip() if run.returncode == 0 else run.stderr.strip()


def test_prebuilt_receipt(tmp_path, plain):
    out = tmp_path / 'out'
    assert receipt(out, plain, None, plain).startswith('Qualified native ELF identity verified:')
    assert receipt(out, plain, None, plain, uiSource='0' * 40) == 'prebuilt: UI source mismatch'
    assert receipt(out, plain, None, plain, sdkSource='0' * 40) == 'prebuilt: SDK source mismatch'


def test_prebuilt_receipt_of_a_derived_title(tmp_path, derived):
    out, base = tmp_path / 'out', derived / 'Base'
    assert receipt(out, derived, base, base).startswith('Qualified native ELF identity verified:')
    assert receipt(out, derived, base, base, baseSource='0' * 40) == 'prebuilt: base title source mismatch'
    assert receipt(out, derived, base, base, baseSource=None) == 'prebuilt: base title source mismatch'
    assert receipt(out, derived, base, base, uiSource='0' * 40) == 'prebuilt: UI source mismatch'


@pytest.mark.parametrize('kind', ['plain', 'derived'])
def test_linux_build_finds_the_launcher(tmp_path, kind):
    """build_linux.sh up to its configure step, with a cmake that only says
    it was reached."""
    bash = Path('C:/Program Files/Git/bin/bash.exe') if os.name == 'nt' else shutil.which('bash')
    if not bash or not Path(bash).is_file():
        pytest.skip('bash required')
    title = tmp_path / 'T'
    (title / 'tools').mkdir(parents=True)
    owner = title / 'Base' if kind == 'derived' else title
    owner.mkdir(exist_ok=True)
    (title / 'title.json').write_text('{"base_title": "Base"}' if kind == 'derived' else '{}', encoding='utf-8')
    (title / 'tools' / 'linux-release.sh').write_text(
        'APP_NAME=Game; CMAKE_TARGET=Game; PREBUILD_CMD=; POSTBUILD_CMD=; REGEN_CMD=\n'
        'PROD_CMAKE_FLAGS=(); DEBUG_CMAKE_FLAGS=()\n', encoding='utf-8', newline='\n')
    tools = tmp_path / 'bin'
    tools.mkdir()
    for name, body in (('cmake', 'echo configure reached; exit 7'), ('python3', f'exec "{Path(sys.executable).as_posix()}" "$@"')):
        (tools / name).write_text(f'#!/bin/sh\n{body}\n', encoding='utf-8', newline='\n')
        (tools / name).chmod(0o755)

    def build():
        run = subprocess.run([str(bash), '-c', 'PATH="$(cd "$1" && pwd):$PATH"; exec bash "$2" --project-root "$3" --no-package',
                              'x', tools.as_posix(), (ROOT / 'tools/release/build_linux.sh').as_posix(), title.as_posix()],
                             capture_output=True, text=True, timeout=120)
        return run.returncode, run.stdout + run.stderr
    code, output = build()
    assert code == 1 and 'recomp-ui is not initialized' in output, output
    (owner / 'recomp-ui').mkdir()
    (owner / 'recomp-ui' / 'recomp_ui.cmake').write_text('', encoding='utf-8')
    code, output = build()
    assert code == 7 and 'configure reached' in output, output
