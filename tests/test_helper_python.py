"""Only the reviewed interpreter freezes a released content helper, and it is chosen before any build."""
import hashlib
import io
import json
from pathlib import Path
import sys
import tarfile

import pytest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import build_content_helper  # noqa: E402
import helper_python  # noqa: E402

HELPERS = {'content_helpers': [{'name': 'conv'}]}


@pytest.fixture
def title(tmp_path):
    root = tmp_path / 'title'
    root.mkdir()
    (root / 'build-requirements.txt').write_text('PyInstaller==6.21.0\n')
    return root


def interpreters(monkeypatch, tmp_path, versions, platform='win-amd64', entry=None):
    """Fake installed interpreters; returns their paths by version."""
    paths = {}
    for version in versions:
        paths[version] = tmp_path / version / 'python.exe'
        paths[version].parent.mkdir()
        paths[version].write_bytes(b'')
    names = {str(path): version for version, path in paths.items()}
    monkeypatch.delenv(helper_python.OVERRIDE, raising=False)
    monkeypatch.setattr(helper_python, 'host_platform', lambda: platform)
    monkeypatch.setattr(helper_python, 'reviewed', lambda: entry or {
        'version': '3.12.5', 'owner': 'x', 'install': 'https://example.invalid/python-3125'})
    monkeypatch.setattr(helper_python, 'probe', lambda python: {
        'version': names[str(python)], 'platform': platform, 'base': ''} if str(python) in names else None)
    monkeypatch.setattr(helper_python, 'installed_candidates', lambda version: iter(paths.values()))
    return paths


def test_the_reviewed_version_is_picked_over_the_running_one(tmp_path, title, monkeypatch):
    paths = interpreters(monkeypatch, tmp_path, ['3.12.10', '3.12.5'])
    assert helper_python.require(title, HELPERS, tmp_path, tmp_path) == paths['3.12.5']


def test_a_missing_reviewed_version_is_named(tmp_path, title, monkeypatch):
    interpreters(monkeypatch, tmp_path, ['3.12.10'])
    with pytest.raises(ValueError, match=r'must be frozen with Python 3\.12\.5 \(win-amd64\).*python-3125'):
        helper_python.require(title, HELPERS, tmp_path, tmp_path)


def test_a_named_interpreter_must_be_the_reviewed_one(tmp_path, title, monkeypatch):
    paths = interpreters(monkeypatch, tmp_path, ['3.12.10', '3.12.5'])
    monkeypatch.setenv(helper_python.OVERRIDE, str(paths['3.12.10']))
    with pytest.raises(ValueError, match='is not it'):
        helper_python.require(title, HELPERS, tmp_path, tmp_path)


def test_titles_without_helpers_need_no_reviewed_python(tmp_path, title, monkeypatch):
    monkeypatch.setattr(helper_python, 'reviewed', lambda: pytest.fail('not needed'))
    assert helper_python.require(title, {}, tmp_path, tmp_path) is None


def test_helpers_without_pinned_requirements_refuse(tmp_path, title, monkeypatch):
    interpreters(monkeypatch, tmp_path, ['3.12.5'])
    (title / 'build-requirements.txt').unlink()
    with pytest.raises(ValueError, match='must pin PyInstaller'):
        helper_python.require(title, HELPERS, tmp_path, tmp_path)


def test_package_only_checks_the_interpreter_that_froze_the_build(tmp_path, title, monkeypatch):
    paths = interpreters(monkeypatch, tmp_path, ['3.12.10', '3.12.5'])
    record = tmp_path / 'build-python.json'
    record.write_text(json.dumps({'executable': str(paths['3.12.5'])}))
    helper_python.require(title, HELPERS, tmp_path, tmp_path, package_only=True)
    record.write_text(json.dumps({'executable': str(paths['3.12.10'])}))
    with pytest.raises(ValueError, match=r'frozen with Python 3\.12\.10; packages need 3\.12\.5'):
        helper_python.require(title, HELPERS, tmp_path, tmp_path, package_only=True)


def test_an_unreviewed_platform_refuses(monkeypatch):
    monkeypatch.setattr(helper_python, 'host_platform', lambda: 'plan9-mips')
    with pytest.raises(ValueError, match='No reviewed Python can freeze content helpers on plan9-mips'):
        helper_python.reviewed()


def test_the_packager_checks_before_it_builds(tmp_path, monkeypatch):
    import package_game
    (tmp_path / 'title.json').write_text(json.dumps({'executable': 'game', **HELPERS}))
    monkeypatch.setattr(package_game, 'assert_release_sources', lambda *a: None)
    monkeypatch.setattr(package_game, 'tracked_tree', lambda *a: {})
    monkeypatch.setattr(package_game, 'build', lambda *a, **k: pytest.fail('built before the check'))

    def refuse(*args):
        raise ValueError('needs Python 3.12.5')
    monkeypatch.setattr(package_game.helper_python, 'require', refuse)
    options = [value for name in ('title', 'rom', 'build-dir', 'cache', 'stage', 'output')
               for value in ('--' + name, str(tmp_path if name == 'title' else tmp_path / name))]
    monkeypatch.setattr(sys, 'argv', ['package_game.py', *options])
    with pytest.raises(ValueError, match='needs Python 3.12.5'):
        package_game.main()


def pinned_archive(tmp_path):
    archive = tmp_path / 'python.tar.gz'
    with tarfile.open(archive, 'w:gz') as bundle:
        info = tarfile.TarInfo('python/bin/python3')
        info.size, info.mode = 5, 0o755
        bundle.addfile(info, io.BytesIO(b'#!pin'))
    return {'version': '3.12.16', 'url': archive.as_uri(), 'sha256': hashlib.sha256(archive.read_bytes()).hexdigest()}


def test_the_pinned_download_is_verified_and_reused(tmp_path):
    entry = pinned_archive(tmp_path)
    python = helper_python.download(entry, tmp_path / 'cache')
    assert python.read_bytes() == b'#!pin'
    (tmp_path / 'python.tar.gz').unlink()
    assert helper_python.download(entry, tmp_path / 'cache') == python


def test_a_download_that_differs_from_its_pin_refuses(tmp_path):
    entry = dict(pinned_archive(tmp_path), sha256='0' * 64)
    with pytest.raises(ValueError, match='differs from its pin'):
        helper_python.download(entry, tmp_path / 'cache')
    assert list((tmp_path / 'cache/python-base').iterdir()) == []


def test_linux_specifications_leave_out_only_the_system_libraries():
    spec = 'a = Analysis()\npyz = PYZ(a.pure)\nexe = EXE(pyz, a.binaries)\n'
    edited = build_content_helper.without_system_libraries(spec)

    class Analysis:
        pure = ()
        binaries = [('libz.so.1', '/x', 'BINARY'), ('libstdc++.so.6', '/x', 'BINARY'), ('libgcc_s.so.1', '/x', 'BINARY'),
                    ('libother.so.1', '/x', 'BINARY'), ('pillow.libs/libzstd.so.1', '/x', 'BINARY')]
    kept = []
    exec(edited, {'Analysis': Analysis, 'PYZ': lambda pure: None, 'EXE': lambda pyz, binaries: kept.extend(binaries)})
    assert [entry[0] for entry in kept] == ['libother.so.1', 'pillow.libs/libzstd.so.1']
    with pytest.raises(RuntimeError, match='Unexpected PyInstaller specification'):
        build_content_helper.without_system_libraries('exe = EXE()\n')
