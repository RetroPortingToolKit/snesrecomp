"""Static-library and frozen-helper notices are detected, attributed and fail closed."""
import hashlib
import json
from pathlib import Path
import struct
import sys
import zipfile
import io
import zlib

import pytest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from release import windows_notices, helper_notices  # noqa: E402

WINPTHREADS_MARKER = b'../mingw-w64/mingw-w64-libraries/winpthreads/src/clock.c\0'


def pe(path, payload=b'', symbols=()):
    """A minimal PE image carrying payload bytes and optional defined COFF symbols."""
    data = bytearray(0x200)
    data[:2] = b'MZ'
    struct.pack_into('<I', data, 0x3c, 0x80)
    data[0x80:0x84] = b'PE\0\0'
    struct.pack_into('<HH', data, 0x84, 0x8664, 1)
    data += payload
    if symbols:
        table, strings = bytearray(), bytearray(4)
        for name in symbols:
            entry = bytearray(18)
            raw = name.encode()
            if len(raw) <= 8:
                entry[:len(raw)] = raw
            else:
                struct.pack_into('<II', entry, 0, 0, len(strings))
                strings += raw + b'\0'
            struct.pack_into('<IhHBB', entry, 8, 0, 1, 0x20, 2, 0)
            table += entry
        struct.pack_into('<I', strings, 0, len(strings))
        struct.pack_into('<II', data, 0x8c, len(data), len(symbols))
        data += table + strings
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(bytes(data))
    return path


def package(root, name, version, files, base=None, licence='custom'):
    entry = root / 'var/lib/pacman/local' / f'{name}-{version}'
    entry.mkdir(parents=True)
    desc = f'%NAME%\n{name}\n\n%VERSION%\n{version}\n\n%BASE%\n{base or name}\n\n%LICENSE%\n{licence}\n\n%URL%\nhttps://example.invalid/{name}\n\n'
    (entry / 'desc').write_text(desc, encoding='utf-8')
    (entry / 'files').write_text('%FILES%\n' + ''.join(f + '\n' for f in files) + '\n', encoding='utf-8')
    for relative in files:
        target = root / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        if not target.exists():
            target.write_bytes(b'licence text of ' + relative.encode() + b'\n')


@pytest.fixture
def toolchain(tmp_path):
    """An MSYS2-shaped root: CRT, split GCC (licences in gcc-libs), winpthreads, a cross GCC."""
    root = tmp_path / 'msys64'
    gcc_dir = 'mingw64/lib/gcc/x86_64-w64-mingw32/15.2.0/'
    package(root, 'mingw-w64-x86_64-crt-git', '13.0.0-1', [
        'mingw64/lib/crt2.o', 'mingw64/lib/libmingw32.a', 'mingw64/lib/libmingwex.a',
        'mingw64/share/licenses/crt/COPYING', 'mingw64/share/licenses/crt/COPYING.MinGW-w64-runtime.txt'])
    package(root, 'mingw-w64-x86_64-gcc', '15.2.0-9', [
        'mingw64/bin/gcc.exe', gcc_dir + 'libgcc.a', gcc_dir + 'libgcc_eh.a',
        'mingw64/lib/libstdc++.a', 'mingw64/lib/libgomp.a'], base='mingw-w64-gcc', licence='GPL3')
    package(root, 'mingw-w64-x86_64-gcc-libs', '15.2.0-9', [
        'mingw64/bin/libgcc_s_seh-1.dll', 'mingw64/share/licenses/gcc-libs/COPYING.RUNTIME',
        'mingw64/share/licenses/gcc-libs/COPYING3'], base='mingw-w64-gcc', licence='GPL3')
    package(root, 'mingw-w64-x86_64-winpthreads', '13.0.0-1', [
        'mingw64/lib/libwinpthread.a', 'mingw64/share/licenses/winpthreads/COPYING'],
        base='mingw-w64-winpthreads', licence='MIT BSD')
    package(root, 'mingw-w64-x86_64-libwinpthread', '13.0.0-1', [
        'mingw64/bin/libwinpthread-1.dll', 'mingw64/share/licenses/libwinpthread/COPYING'],
        base='mingw-w64-winpthreads', licence='MIT BSD')
    package(root, 'mingw-w64-x86_64-arm-none-eabi-gcc', '13.3.0-1', [
        'mingw64/bin/arm-none-eabi-gcc.exe', 'mingw64/lib/gcc/arm-none-eabi/13.3.0/libgcc.a',
        'mingw64/share/licenses/arm-none-eabi-gcc/COPYING'])
    pe(root / 'mingw64/bin/libwinpthread-1.dll', WINPTHREADS_MARKER)
    return root


def collect(stage, root):
    windows_notices.collect_windows_notices(stage, [root / 'mingw64/bin'], root / 'mingw64/bin/gcc.exe')
    return (stage / 'licenses/windows/packages.tsv').read_text(encoding='utf-8')


def test_plain_program_keeps_runtime_rows_and_attributes_libgcc(tmp_path, toolchain):
    stage = tmp_path / 'stage'
    pe(stage / 'game.exe', b'Mingw-w64 runtime failure:\0')
    rows = collect(stage, toolchain).splitlines()
    assert [r.split('\t')[0] for r in rows[1:]] == [
        'static MinGW-w64: crt2.o', 'static MinGW-w64: libmingw32.a', 'static MinGW-w64: libmingwex.a',
        'static GCC: libgcc.a', 'static GCC: libgcc_eh.a']
    assert rows[4].split('\t')[1:3] == ['mingw-w64-x86_64-gcc', '15.2.0-9']
    # libgcc's own package ships no licence: the split sibling's texts are staged.
    assert (stage / 'licenses/windows/gcc-libs/COPYING.RUNTIME.txt').is_file()
    assert not (stage / 'licenses/windows/winpthreads').exists()
    assert not (stage / 'licenses/windows/static-libraries.tsv').exists()


def test_static_winpthreads_marker_stages_its_notice(tmp_path, toolchain):
    stage = tmp_path / 'stage'
    pe(stage / 'game.exe', WINPTHREADS_MARKER)
    rows = collect(stage, toolchain)
    assert 'static MinGW-w64: libwinpthread.a\tmingw-w64-x86_64-winpthreads\t13.0.0-1' in rows
    assert (stage / 'licenses/windows/winpthreads/COPYING.txt').read_bytes() == \
        (toolchain / 'mingw64/share/licenses/winpthreads/COPYING').read_bytes()
    evidence = (stage / 'licenses/windows/static-libraries.tsv').read_text(encoding='utf-8')
    assert evidence.splitlines()[1].startswith('game.exe\twinpthreads\tlibwinpthread.a\t')


def test_stripped_markers_absent_but_symbols_still_detect_winpthreads(tmp_path, toolchain):
    stage = tmp_path / 'stage'
    pe(stage / 'tool.exe', symbols=['main', 'pthread_create', 'nanosleep'])
    assert 'static MinGW-w64: libwinpthread.a' in collect(stage, toolchain)


def test_attributed_package_dll_is_not_a_static_link(tmp_path, toolchain):
    stage = tmp_path / 'stage'
    pe(stage / 'game.exe')
    (stage / 'libwinpthread-1.dll').write_bytes((toolchain / 'mingw64/bin/libwinpthread-1.dll').read_bytes())
    rows = collect(stage, toolchain)
    assert 'libwinpthread-1.dll\tmingw-w64-x86_64-libwinpthread' in rows
    assert 'libwinpthread.a' not in rows


def test_unattributable_static_winpthreads_refuses(tmp_path, toolchain):
    (toolchain / 'mingw64/lib/libwinpthread.a').unlink()
    stage = tmp_path / 'stage'
    pe(stage / 'game.exe', WINPTHREADS_MARKER)
    with pytest.raises(ValueError, match='statically linked winpthreads found in game.exe'):
        collect(stage, toolchain)


def test_static_library_without_any_notice_refuses(tmp_path, toolchain):
    local = toolchain / 'var/lib/pacman/local'
    (local / 'mingw-w64-x86_64-winpthreads-13.0.0-1/files').write_text(
        '%FILES%\nmingw64/lib/libwinpthread.a\n\n', encoding='utf-8')
    (local / 'mingw-w64-x86_64-libwinpthread-13.0.0-1/files').write_text(
        '%FILES%\nmingw64/bin/libwinpthread-1.dll\n\n', encoding='utf-8')
    stage = tmp_path / 'stage'
    pe(stage / 'game.exe', WINPTHREADS_MARKER)
    with pytest.raises(ValueError, match='No licence texts'):
        collect(stage, toolchain)


def test_static_libstdcxx_uses_gcc_split_sibling_notices(tmp_path, toolchain):
    stage = tmp_path / 'stage'
    pe(stage / 'game.exe', b'St9exception\0')
    rows = collect(stage, toolchain)
    assert 'static GCC: libstdc++.a\tmingw-w64-x86_64-gcc\t15.2.0-9\tmingw-w64-gcc\tGPL3' in rows
    assert (stage / 'licenses/windows/gcc-libs/COPYING3.txt').is_file()


def test_split_sibling_must_have_the_same_version(tmp_path, toolchain):
    desc = toolchain / 'var/lib/pacman/local/mingw-w64-x86_64-gcc-libs-15.2.0-9/desc'
    desc.write_text(desc.read_text(encoding='utf-8').replace('15.2.0-9', '15.2.0-8'), encoding='utf-8')
    stage = tmp_path / 'stage'
    pe(stage / 'game.exe')
    with pytest.raises(ValueError, match='No licence texts for bundled runtime package: mingw-w64-x86_64-gcc'):
        collect(stage, toolchain)


def test_static_third_party_code_stages_its_pinned_text(tmp_path, toolchain):
    stage = tmp_path / 'stage'
    pe(stage / 'game.exe', b'tiny file dialogs on Windows needs:\0\x003.21.3\0')
    collect(stage, toolchain)
    staged = stage / 'licenses/windows/static/tinyfiledialogs-3.21.3-notice.txt'
    assert staged.read_bytes() == (ROOT / 'tools/release/licenses/static/tinyfiledialogs-3.21.3-notice.txt').read_bytes()
    assert (stage / 'licenses/windows/static-SOURCES.json').is_file()
    assert 'game.exe\ttinyfiledialogs' in (stage / 'licenses/windows/static-libraries.tsv').read_text(encoding='utf-8')


def test_static_third_party_code_at_an_unreviewed_version_refuses(tmp_path, toolchain):
    stage = tmp_path / 'stage'
    pe(stage / 'game.exe', b'tiny file dialogs on Windows needs:\0\x003.22.2\0')
    with pytest.raises(ValueError, match='Unreviewed version of statically linked tinyfiledialogs'):
        collect(stage, toolchain)


def test_committed_static_and_helper_texts_match_their_provenance():
    static = ROOT / 'tools/release/licenses/static'
    for entry in json.loads((static / 'SOURCES.json').read_text(encoding='utf-8')).values():
        for notice in entry['notices']:
            assert hashlib.sha256((static / notice['file']).read_bytes()).hexdigest() == notice['sha256']
    helpers = ROOT / 'tools/release/licenses/content-helpers'
    catalog = json.loads((helpers / 'SOURCES.json').read_text(encoding='utf-8'))
    for leaf, meta in catalog['texts'].items():
        assert hashlib.sha256((helpers / leaf).read_bytes()).hexdigest() == meta['sha256'], leaf
    for component in catalog['components'].values():
        for family in component.get('families', ()):
            assert family in catalog['families']
        for notice in component['notices']:
            assert 'helper' in notice or notice['file'] in catalog['texts']
    for modules in catalog['owners'].values():
        for entry in modules.values():
            assert all(c in catalog['components'] for c in entry['components'])
    assert {p.name for p in helpers.iterdir()} == {'SOURCES.json', *catalog['texts']}


# Frozen helpers -------------------------------------------------------------

def carchive(bootloader, entries):
    """A PyInstaller CArchive executable image (format of PyInstaller 6)."""
    body, toc = bytearray(), bytearray()
    for name, data, *kind in entries:
        packed = zlib.compress(data)
        raw = name.encode() + b'\0'
        raw += b'\0' * (-(struct.calcsize('!IIIIBc') + len(raw)) % 16)
        toc += struct.pack('!IIIIBc', struct.calcsize('!IIIIBc') + len(raw), len(body), len(packed), len(data),
                           1, kind[0] if kind else b'b') + raw
        body += packed
    toc_offset = len(body)
    archive = body + toc
    cookie = struct.pack('!8sIIII64s', b'MEI\014\013\012\013\016', len(archive) + 88, toc_offset, len(toc), 312,
                         b'python312.dll')
    return bootloader + bytes(archive) + cookie


CATALOG = {
    'texts': {'libz-LICENSE.txt': {'sha256': None}},
    'families': {'zlib': ['inflate \\d'], 'expat': ['expat_\\d']},
    'components': {
        'core': {'notices': [{'helper': 'Core.txt', 'contains': 'CORE LICENCE'}]},
        'zlib-9': {'families': ['zlib'], 'notices': [{'file': 'libz-LICENSE.txt'}]},
        'expat-9': {'families': ['expat'], 'notices': [{'helper': 'Core.txt', 'contains': 'expat terms'}]},
        'loader': {'notices': [{'helper': 'Loader.txt'}]},
    },
    'owners': {
        'core-1': {'core1.dll': {'components': ['core'], 'evidence': []},
                   'pyexpat.pyd': {'components': ['core', 'expat-9'], 'evidence': ['expat_9\\.0']}},
        'loader-1': {'<bootloader>': {'components': ['loader', 'zlib-9'], 'evidence': ['inflate 9\\.1 ']}},
        'microsoft-runtime': {'api-ms-win-*.dll': {'components': ['core'], 'evidence': ['M\\x00S']}},
    },
}

def helper_fixture(tmp_path, *, expat=b'expat_9.0', extra=(), core_text=b'CORE LICENCE; expat terms'):
    catalog_root = tmp_path / 'catalog'
    catalog_root.mkdir()
    (catalog_root / 'libz-LICENSE.txt').write_bytes(b'zlib licence\n')
    catalog = json.loads(json.dumps(CATALOG))
    catalog['texts']['libz-LICENSE.txt']['sha256'] = hashlib.sha256(b'zlib licence\n').hexdigest()
    (catalog_root / 'SOURCES.json').write_text(json.dumps(catalog), encoding='utf-8')
    notices = tmp_path / 'licenses/content-helpers/helper'
    notices.mkdir(parents=True)
    (notices / 'Core.txt').write_bytes(core_text)
    (notices / 'Loader.txt').write_bytes(b'bootloader exception\n')
    core = b'MZ core module'
    pyexpat = b'MZ parser ' + expat
    entries = [('core1.dll', core), ('pyexpat.pyd', pyexpat), ('api-ms-win-crt-heap-l1-1-0.dll', b'MZ M\0S\0'),
               ('struct.pyc', b'not native'), *extra]
    helper = tmp_path / 'helper.exe'
    helper.write_bytes(carchive(b'MZ loader inflate 9.1 Copyright', entries))
    owners = {hashlib.sha256(core).hexdigest(): 'core-1', hashlib.sha256(pyexpat).hexdigest(): 'core-1'}
    return helper, notices, owners, catalog_root


def run_helper(helper, notices, owners, catalog_root):
    return helper_notices.stage(helper, notices, owners, 'loader-1', catalog_root)


def test_helper_with_every_module_reviewed_stages_texts_and_listing(tmp_path):
    rows = run_helper(*helper_fixture(tmp_path))
    notices = tmp_path / 'licenses/content-helpers/helper'
    assert [r[0] for r in rows] == ['<bootloader>', 'core1.dll', 'pyexpat.pyd', 'api-ms-win-crt-heap-l1-1-0.dll']
    assert (notices / 'libz-LICENSE.txt').read_bytes() == b'zlib licence\n'
    listing = (notices / 'NOTICES.tsv').read_text(encoding='utf-8').splitlines()
    assert listing[1].split('\t')[1] == 'loader-1' and listing[1].endswith('Loader.txt libz-LICENSE.txt')
    assert json.loads((notices / 'third-party-SOURCES.json').read_text(encoding='utf-8')).keys() == {'libz-LICENSE.txt'}


def test_helper_module_of_no_verified_owner_refuses(tmp_path):
    with pytest.raises(ValueError, match='mystery.pyd: native module of no verified owner'):
        run_helper(*helper_fixture(tmp_path, extra=[('mystery.pyd', b'MZ unknown')]))


def test_helper_module_not_reviewed_under_its_owner_refuses(tmp_path):
    helper, notices, owners, root = helper_fixture(tmp_path, extra=[('new.pyd', b'MZ new core module')])
    owners[hashlib.sha256(b'MZ new core module').hexdigest()] = 'core-1'
    with pytest.raises(ValueError, match='new.pyd: not a reviewed module of core-1'):
        run_helper(helper, notices, owners, root)


def test_helper_library_family_without_a_notice_refuses(tmp_path):
    helper, notices, owners, root = helper_fixture(tmp_path, extra=[('core2.dll', b'MZ core inflate 1.3')])
    owners[hashlib.sha256(b'MZ core inflate 1.3').hexdigest()] = 'core-1'
    catalog = json.loads((root / 'SOURCES.json').read_text(encoding='utf-8'))
    catalog['owners']['core-1']['core2.dll'] = {'components': ['core'], 'evidence': []}
    (root / 'SOURCES.json').write_text(json.dumps(catalog), encoding='utf-8')
    with pytest.raises(ValueError, match='core2.dll: contains zlib code that maps to no notice'):
        run_helper(helper, notices, owners, root)


def test_helper_unreviewed_library_version_refuses(tmp_path):
    with pytest.raises(ValueError, match=r"pyexpat.pyd: evidence 'expat_9\\\\.0' missing"):
        run_helper(*helper_fixture(tmp_path, expat=b'expat_9.1'))


def test_helper_committed_text_must_match_its_provenance(tmp_path):
    helper, notices, owners, root = helper_fixture(tmp_path)
    (root / 'libz-LICENSE.txt').write_bytes(b'edited\n')
    with pytest.raises(ValueError, match='committed notice differs from its provenance: libz-LICENSE.txt'):
        run_helper(helper, notices, owners, root)


def test_helper_recorded_notice_must_carry_the_component_text(tmp_path):
    with pytest.raises(ValueError, match='notice Core.txt lacks the expat-9 text'):
        run_helper(*helper_fixture(tmp_path, core_text=b'CORE LICENCE only'))


def test_helper_native_inside_a_zip_member_is_checked(tmp_path):
    payload = io.BytesIO()
    with zipfile.ZipFile(payload, 'w') as archive:
        archive.writestr('hidden/_native.pyd', b'MZ hidden')
    with pytest.raises(ValueError, match='base_library.zip!hidden/_native.pyd: native module of no verified owner'):
        run_helper(*helper_fixture(tmp_path, extra=[('base_library.zip', payload.getvalue())]))


def test_helper_module_with_a_pinned_hash_admits_only_those_bytes(tmp_path):
    helper, notices, owners, root = helper_fixture(tmp_path)
    catalog = json.loads((root / 'SOURCES.json').read_text(encoding='utf-8'))
    entry = catalog['owners']['core-1']['core1.dll']
    entry['sha256'] = hashlib.sha256(b'MZ core module').hexdigest()
    (root / 'SOURCES.json').write_text(json.dumps(catalog), encoding='utf-8')
    assert len(run_helper(helper, notices, owners, root)) == 4
    entry['sha256'] = hashlib.sha256(b'MZ other build').hexdigest()
    (root / 'SOURCES.json').write_text(json.dumps(catalog), encoding='utf-8')
    with pytest.raises(ValueError, match='core1.dll: differs from the reviewed file'):
        run_helper(helper, notices, owners, root)


def test_only_a_pinned_module_may_name_a_family_without_its_notice(tmp_path):
    payload = b'MZ core inflate 1.3 not supported'
    helper, notices, owners, root = helper_fixture(tmp_path, extra=[('core2.dll', payload)])
    owners[hashlib.sha256(payload).hexdigest()] = 'core-1'
    catalog = json.loads((root / 'SOURCES.json').read_text(encoding='utf-8'))
    entry = catalog['owners']['core-1']['core2.dll'] = {
        'components': ['core'], 'evidence': [], 'names_only': {'zlib': 'an error message'}}
    (root / 'SOURCES.json').write_text(json.dumps(catalog), encoding='utf-8')
    with pytest.raises(ValueError, match='core2.dll: contains zlib code that maps to no notice'):
        run_helper(helper, notices, owners, root)
    entry['sha256'] = hashlib.sha256(payload).hexdigest()
    (root / 'SOURCES.json').write_text(json.dumps(catalog), encoding='utf-8')
    assert run_helper(helper, notices, owners, root)[-1][0] == 'core2.dll'


def test_helper_links_must_lead_to_a_checked_member(tmp_path):
    rows = run_helper(*helper_fixture(tmp_path, extra=[('libs/alias.so.1', b'../core1.dll\0', b'n')]))
    assert len(rows) == 4 and not any('alias' in row[0] for row in rows)


@pytest.mark.parametrize('target', [b'/usr/lib/libz.so.1\0', b'../libz.so.1\0', b'absent.so\0', b'alias.so\0'])
def test_helper_links_that_leave_the_archive_refuse(tmp_path, target):
    with pytest.raises(ValueError, match='link does not lead to a file of its archive: alias.so'):
        run_helper(*helper_fixture(tmp_path, extra=[('alias.so', target, b'n')]))


def test_versioned_shared_libraries_are_native_modules():
    for name in ('libXau-154567c4.so.6.0.0', 'libpython3.12.so.1.0', '_bz2.cpython-312-x86_64-linux-gnu.so', 'A.DLL'):
        assert helper_notices.NATIVE_NAME.search(name), name
    for name in ('struct.pyc', 'notes.so.txt', 'base_library.zip', 'also'):
        assert not helper_notices.NATIVE_NAME.search(name), name


def test_downloaded_python_is_owned_only_by_its_reviewed_bytes(tmp_path):
    modules = tmp_path / 'lib/python3.12/lib-dynload'
    modules.mkdir(parents=True)
    (tmp_path / 'lib/libpython3.12.so.1.0').write_bytes(b'\x7fELF core')
    (modules / '_json.so').write_bytes(b'\x7fELF json')
    (modules / '_dbm.so').write_bytes(b'\x7fELF dbm')
    digest = lambda data: hashlib.sha256(data).hexdigest()
    catalog = {'pythons': {'linux-x86_64': {'url': 'u', 'owner': 'py'}, 'win-amd64': {'owner': 'installed'}},
               'owners': {'installed': {'x.dll': {}}, 'py': {
                   'libpython3.12.so.1.0': {'sha256': digest(b'\x7fELF core')},
                   'python3.12/lib-dynload/_json.so': {'sha256': digest(b'\x7fELF another build')}}}}
    assert helper_notices.pinned_python_owners(tmp_path, catalog) == {digest(b'\x7fELF core'): 'py'}


def test_committed_python_pins_are_exact():
    root = ROOT / 'tools/release/licenses/content-helpers'
    catalog = json.loads((root / 'SOURCES.json').read_text(encoding='utf-8'))
    for python in catalog['pythons'].values():
        modules = catalog['owners'][python['owner']]
        assert python['version'] in python['owner']
        if 'url' in python:
            assert len(python['sha256']) == 64 and python['version'] in python['url']
            assert all(len(entry['sha256']) == 64 for entry in modules.values())
            # Berkeley DB's licence is not one the helpers may carry.
            assert not any('_dbm' in name for name in modules)
    for modules in catalog['owners'].values():
        for name, entry in modules.items():
            assert 'names_only' not in entry or entry.get('sha256'), name


def test_package_runs_helper_notices_in_the_freezing_environment(tmp_path, monkeypatch):
    import package_game
    calls = []
    monkeypatch.setattr(package_game.subprocess, 'run', lambda argv, **kw: calls.append((argv, kw)))
    (tmp_path / 'build-python.json').write_text(json.dumps({'executable': 'X:/env/python.exe'}))
    package_game.stage_helper_notices(tmp_path, tmp_path / 'stage', {'content_helpers': [{'name': 'conv'}]})
    argv, options = calls[0]
    assert argv[0] == 'X:/env/python.exe' and argv[2].endswith('helper_notices.py') and options['check']
    assert Path(argv[argv.index('--notices') + 1]) == tmp_path / 'stage/licenses/content-helpers/conv'
    package_game.stage_helper_notices(tmp_path, tmp_path / 'stage', {})
    assert len(calls) == 1


def test_staging_a_helper_always_attributes_its_native_modules(tmp_path, monkeypatch):
    import package_game
    built = tmp_path / 'build/conv.exe'
    built.parent.mkdir()
    built.write_bytes(b'MZ frozen helper')
    calls = []
    monkeypatch.setattr(package_game, 'built_helpers', lambda *a: iter([(built, Path('conv.exe'))]))
    monkeypatch.setattr(package_game, 'assert_no_build_paths', lambda *a: None)
    monkeypatch.setattr(package_game, 'stage_helper_notices', lambda *a: calls.append(a))
    metadata = {'content_helpers': [{'name': 'conv'}]}
    package_game.stage_content_helpers(tmp_path, tmp_path / 'build', tmp_path / 'stage', metadata)
    assert (tmp_path / 'stage/conv.exe').read_bytes() == b'MZ frozen helper'
    assert calls == [(tmp_path / 'build', tmp_path / 'stage', metadata)]
    # package() stages helpers only through this step (no second copy path).
    import inspect
    source = inspect.getsource(package_game.package) + inspect.getsource(package_game.fill_stage)
    assert source.count('stage_content_helpers(title, build_dir, stage, metadata)') == 1
    assert 'built_helpers(' not in source
