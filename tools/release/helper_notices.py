"""Stage notices for third-party code inside a frozen content helper; fail closed.

Run with the Python environment that froze the helper (build-python.json):
native modules are attributed by complete hash to that environment's core
Python installation or to a RECORD-verified distribution, never by name
alone. The pinned Linux Python is attributed by the reviewed hashes of its
own archive. Every native module, and the PyInstaller bootloader itself, must be a
reviewed entry in licenses/content-helpers/SOURCES.json, carry the binary
evidence recorded there, and have every listed component's notice. A known
library family found in a module that lists no component of that family, an
unknown module or owner, or a missing notice stops packaging.
"""
from __future__ import annotations

import argparse
import base64
import fnmatch
import hashlib
import importlib.metadata
import io
import json
from pathlib import Path
import platform
import posixpath
import re
import shutil
import struct
import sys
import sysconfig
import zipfile
import zlib

CATALOG_ROOT = Path(__file__).with_name('licenses') / 'content-helpers'
COOKIE_MAGIC = b'MEI\014\013\012\013\016'
COOKIE = struct.Struct('!8sIIII64s')
TOC_ENTRY = struct.Struct('!IIIIBc')
NATIVE_NAME = re.compile(r'\.(?:pyd|dll|dylib|exe|so(?:\.\d+)*)$', re.I)
NATIVE_MAGIC = (b'MZ', b'\x7fELF', b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe')
BOOTLOADER = '<bootloader>'


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def frozen_members(data):
    """(bootloader bytes, [(name, bytes)]) of a PyInstaller CArchive executable."""
    cookie = data.rfind(COOKIE_MAGIC)
    if cookie < 0 or cookie + COOKIE.size > len(data):
        raise ValueError('Content helper is not a PyInstaller archive')
    _, length, toc_offset, toc_length, _, _ = COOKIE.unpack_from(data, cookie)
    end = cookie + COOKIE.size
    start = end - length
    if start < 0 or toc_offset + toc_length > length:
        raise ValueError('Corrupt PyInstaller archive cookie')
    toc, members, links, position = data[start + toc_offset:start + toc_offset + toc_length], [], [], 0
    while position < len(toc):
        entry_length, offset, stored, size, compressed, typecode = TOC_ENTRY.unpack_from(toc, position)
        if entry_length < TOC_ENTRY.size or position + entry_length > len(toc):
            raise ValueError('Corrupt PyInstaller table of contents')
        name = toc[position + TOC_ENTRY.size:position + entry_length].rstrip(b'\0').decode('utf-8')
        position += entry_length
        if typecode == b'o':
            continue
        if offset + stored > length:
            raise ValueError(f'PyInstaller entry outside its archive: {name}')
        payload = data[start + offset:start + offset + stored]
        if compressed:
            payload = zlib.decompress(payload)
        if len(payload) != size:
            raise ValueError(f'PyInstaller entry has the wrong size: {name}')
        name = name.replace('\\', '/')
        (links if typecode == b'n' else members).append((name, payload))
    names = {name for name, _ in members}
    for name, payload in links:
        # A link carries no code of its own: it must lead to a member checked here.
        target = posixpath.normpath(posixpath.join(posixpath.dirname(name), payload.rstrip(b'\0').decode('utf-8')))
        if target not in names:
            raise ValueError(f'PyInstaller link does not lead to a file of its archive: {name} -> {target}')
    return data[:start], members


def native_modules(data):
    """Every native module of a frozen helper, including ones inside zip members."""
    bootloader, members = frozen_members(data)
    result = [(BOOTLOADER, bootloader)]
    for name, payload in members:
        if NATIVE_NAME.search(name) or payload.startswith(NATIVE_MAGIC):
            result.append((name, payload))
        elif payload.startswith(b'PK\x03\x04'):
            with zipfile.ZipFile(io.BytesIO(payload)) as archive:
                for member in archive.namelist():
                    inner = archive.read(member)
                    if NATIVE_NAME.search(member) or inner.startswith(NATIVE_MAGIC):
                        result.append((name + '!' + member, inner))
    return result


def pinned_python_owners(core, catalog):
    """Files of a downloaded interpreter that are the reviewed bytes of its pin."""
    pins = {}
    for python in catalog.get('pythons', {}).values():
        if 'url' in python:
            for entry in catalog['owners'][python['owner']].values():
                pins[entry['sha256']] = python['owner']
    owners = {}
    for path in [*core.glob('lib/libpython3*.so*'), *core.glob('lib/python3*/lib-dynload/*.so')]:
        if path.is_file() and not path.is_symlink():
            digest = sha256(path.read_bytes())
            if digest in pins:
                owners[digest] = pins[digest]
    return owners


def bootloader_owner():
    owner = 'pyinstaller-' + importlib.metadata.version('PyInstaller') + '-bootloader'
    return owner if sys.platform == 'win32' else f'{owner}-{sysconfig.get_platform()}'


def environment_owners():
    """Complete native-file hashes of the freezing environment, by owner."""
    core = Path(sys.base_prefix)
    owners = pinned_python_owners(core, json.loads((CATALOG_ROOT / 'SOURCES.json').read_text(encoding='utf-8')))
    if sys.platform == 'win32' and any((core / name).is_file() for name in ('LICENSE', 'LICENSE.txt')):
        owner = f'cpython-{platform.python_version()}-{sysconfig.get_platform()}'
        candidates = [*core.glob('*.dll'), *core.glob('DLLs/*.pyd'), *core.glob('DLLs/*.dll')]
        for path in candidates:
            if path.is_file() and not path.is_symlink():
                owners.setdefault(sha256(path.read_bytes()), owner)
    prefix = Path(sys.prefix).resolve()
    for distribution in importlib.metadata.distributions():
        files = distribution.files or ()
        if not any('license' in str(e).lower() or 'copying' in str(e).lower() for e in files):
            continue
        owner = f'{distribution.metadata["Name"].lower()}-{distribution.version}'
        for entry in files:
            if not NATIVE_NAME.search(str(entry)) or not entry.hash:
                continue
            if entry.hash.mode not in ('sha256', 'sha384', 'sha512'):
                continue
            path = Path(distribution.locate_file(entry))
            if path.is_symlink() or not path.is_file() or not path.resolve().is_relative_to(prefix):
                continue
            data = path.read_bytes()
            if base64.urlsafe_b64encode(hashlib.new(entry.hash.mode, data).digest()).decode().rstrip('=') == entry.hash.value:
                owners.setdefault(sha256(data), owner)
    return owners


def _matches(pattern, data):
    return re.search(pattern.encode('latin-1'), data) is not None


def _catalog_entry(modules, name):
    if name in modules:
        return modules[name]
    leaf = name.rsplit('/', 1)[-1].lower()
    for key, entry in modules.items():
        if '*' in key and fnmatch.fnmatchcase(leaf, key.lower()):
            return entry
    return None


def plan(data, notices_dir, owners, bootloader_owner, catalog=None, catalog_root=CATALOG_ROOT):
    """Rows and committed texts for one helper; raises listing every problem."""
    catalog = catalog or json.loads((catalog_root / 'SOURCES.json').read_text(encoding='utf-8'))
    problems, rows, texts = [], [], {}
    microsoft = catalog['owners'].get('microsoft-runtime', {})
    for name, payload in native_modules(data):
        digest = sha256(payload)
        if name == BOOTLOADER:
            owner = bootloader_owner
        else:
            owner = owners.get(digest)
            if owner is None and _catalog_entry(microsoft, name) is not None:
                owner = 'microsoft-runtime'
        if owner is None:
            problems.append(f'{name}: native module of no verified owner (sha256 {digest})')
            continue
        entry = _catalog_entry(catalog['owners'].get(owner, {}), name)
        if entry is None:
            problems.append(f'{name}: not a reviewed module of {owner}')
            continue
        if entry.get('sha256', digest) != digest:
            problems.append(f'{name}: differs from the reviewed file (sha256 {digest})')
        for pattern in entry['evidence']:
            if not _matches(pattern, payload):
                problems.append(f'{name}: evidence {pattern!r} missing (unreviewed version?)')
        # Only exact reviewed bytes may name a library family without containing it.
        listed = set(entry.get('names_only', ()) if entry.get('sha256') else ())
        for component in entry['components']:
            listed.update(catalog['components'][component].get('families', ()))
        for family, patterns in catalog['families'].items():
            if family not in listed and any(_matches(p, payload) for p in patterns):
                problems.append(f'{name}: contains {family} code that maps to no notice')
        files = []
        for component in entry['components']:
            for notice in catalog['components'][component]['notices']:
                if 'helper' in notice:
                    source = notices_dir / notice['helper']
                    leaf = notice['helper']
                else:
                    leaf = notice['file']
                    meta = catalog['texts'].get(leaf)
                    source = catalog_root / leaf
                    if (meta is None or source.is_symlink() or not source.is_file() or
                            sha256(source.read_bytes()) != meta['sha256']):
                        problems.append(f'{name}: committed notice differs from its provenance: {leaf}')
                        continue
                    texts[leaf] = source
                if source.is_symlink() or not source.is_file():
                    problems.append(f'{name}: notice {leaf} for {component} is missing')
                    continue
                if 'contains' in notice and notice['contains'].encode('utf-8') not in source.read_bytes():
                    problems.append(f'{name}: notice {leaf} lacks the {component} text')
                    continue
                if leaf not in files:
                    files.append(leaf)
        rows.append((name, owner, digest, ' '.join(entry['components']), ' '.join(files)))
    if problems:
        raise ValueError('Refusing packaging, helper notices are incomplete:\n  ' + '\n  '.join(problems))
    return rows, texts


def stage(helper, notices_dir, owners, bootloader_owner, catalog_root=CATALOG_ROOT):
    catalog = json.loads((catalog_root / 'SOURCES.json').read_text(encoding='utf-8'))
    rows, texts = plan(Path(helper).read_bytes(), Path(notices_dir), owners, bootloader_owner,
                       catalog, catalog_root)
    for leaf, source in texts.items():
        shutil.copyfile(source, Path(notices_dir) / leaf)
    (Path(notices_dir) / 'NOTICES.tsv').write_text(
        'module\towner\tsha256\tcomponents\tnotices\n' +
        ''.join('\t'.join(row) + '\n' for row in rows), encoding='utf-8')
    (Path(notices_dir) / 'third-party-SOURCES.json').write_text(
        json.dumps({leaf: catalog['texts'][leaf] for leaf in sorted(texts)}, indent=2) + '\n',
        encoding='utf-8')
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--helper', type=Path, required=True)
    parser.add_argument('--notices', type=Path, required=True)
    parser.add_argument('--compression-dir', type=Path)
    args = parser.parse_args()
    owners = environment_owners()
    if args.compression_dir:
        # Attribute only the exact library built alongside the worker.
        leaf = {'win32': 'recomp_compression_core.dll', 'darwin': 'librecomp_compression_core.dylib'}.get(
            sys.platform, 'librecomp_compression_core.so')
        owners[sha256((args.compression_dir / leaf).read_bytes())] = 'recomp-compression-core'
    rows = stage(args.helper, args.notices, owners, bootloader_owner())
    print(f'{args.helper.name}: {len(rows)} native modules attributed')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError) as error:
        print(f'helper_notices: {error}', file=sys.stderr)
        raise SystemExit(1)
