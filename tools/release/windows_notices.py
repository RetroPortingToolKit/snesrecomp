"""Attribute bundled Windows libraries to the build toolchain's MSYS2 packages."""
from __future__ import annotations

import hashlib
import base64
import importlib.metadata
import json
from pathlib import Path
import re
import shutil
import sys


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def fields(path):
    result, key = {}, None
    for line in path.read_text(encoding='utf-8').splitlines():
        if re.fullmatch(r'%[A-Z0-9]+%', line):
            key = line.strip('%')
            result[key] = []
        elif not line:
            key = None
        elif key:
            result[key].append(line)
    return result


def _installed_packages(paths):
    roots = []
    for path in map(Path, paths):
        for root in (path.resolve(), *path.resolve().parents):
            if (root / 'var/lib/pacman/local').is_dir():
                if root not in roots:
                    roots.append(root)
                break
    by_name, by_path = {}, {}
    for root in roots:
        for entry in (root / 'var/lib/pacman/local').iterdir():
            if not (entry / 'desc').is_file() or not (entry / 'files').is_file():
                continue
            description = fields(entry / 'desc')
            files = [p for p in fields(entry / 'files').get('FILES', []) if not p.endswith('/')]
            package = (root, description, files)
            for relative in files:
                leaf = relative.rsplit('/', 1)[-1].lower()
                if leaf.endswith('.dll'):
                    by_name.setdefault(leaf, []).append((package, relative))
                if leaf in ('crt2.o', 'libmingw32.a', 'libmingwex.a'):
                    by_path[root / relative] = package
    return by_name, by_path


def _attributed_libraries(stage, by_name):
    for library in sorted(stage.rglob('*')):
        if library.suffix.lower() != '.dll' or not library.is_file():
            continue
        if library.is_symlink():
            raise ValueError(f'Runtime library is a link: {library.name}')
        package = None
        wanted = digest(library)
        for candidate, relative in by_name.get(library.name.lower(), []):
            original = candidate[0] / relative
            if original.is_file() and not original.is_symlink() and digest(original) == wanted:
                package = candidate
                break
        if package is None:
            raise ValueError(f'Cannot attribute bundled Windows runtime: {library.relative_to(stage)}')
        yield library.relative_to(stage).as_posix(), package, wanted


def verified_windows_libraries(stage: Path, search_dirs):
    """Full hashes of unmodified package-owned DLLs, for original-image scans."""
    by_name, _ = _installed_packages(search_dirs)
    return {wanted for _, _, wanted in _attributed_libraries(stage, by_name)}


def verified_python_libraries():
    """Exact native runtime hashes from the environment that froze a helper.

    Wheel extensions must match their cryptographic RECORD entry and have
    distribution licence texts. Core modules must come from the licensed
    Python installation itself. Neither names nor PE/extension types exempt
    arbitrary payloads: the scanner compares the complete frozen member hash.
    """
    result=set();prefix=Path(sys.prefix).resolve()
    for distribution in importlib.metadata.distributions():
        files=distribution.files or ()
        if not any('license' in str(entry).lower() or 'copying' in str(entry).lower() for entry in files):
            continue
        for entry in files:
            if Path(entry).suffix.lower() not in ('.pyd','.dll','.so'):
                continue
            record=entry.hash
            if not record or record.mode not in ('sha256','sha384','sha512'):
                continue
            path=Path(distribution.locate_file(entry))
            if path.is_symlink() or not path.resolve().is_relative_to(prefix) or not path.is_file():
                continue
            with path.open('rb') as stream:
                actual=hashlib.file_digest(stream,record.mode).digest()
            if base64.urlsafe_b64encode(actual).decode().rstrip('=')==record.value:
                result.add(digest(path))
    core=Path(sys.base_prefix)
    if any((core/name).is_file() for name in ('LICENSE','LICENSE.txt')):
        candidates=[core/'python3.dll',core/f'python{sys.version_info.major}{sys.version_info.minor}.dll']
        if (core/'DLLs').is_dir():candidates+=list((core/'DLLs').glob('*.pyd'))
        for path in candidates:
            if path.is_file() and not path.is_symlink():result.add(digest(path))
    return result


def collect_windows_notices(stage: Path, search_dirs, compiler: Path) -> None:
    """Fail on an unattributed DLL or static CRT; copy all owning-package notices.

    A staged DLL must match the installed package's complete file hash. The
    package database, rather than a fixed DLL allow-list, defines the closure.
    """
    by_name, by_path = _installed_packages([compiler, *search_dirs])
    components = [(name, package) for name, package, _ in _attributed_libraries(stage, by_name)]
    # These startup/runtime objects are statically linked into MinGW programs.
    prefix = compiler.resolve().parent.parent
    for name in ('crt2.o', 'libmingw32.a', 'libmingwex.a'):
        source = prefix / 'lib' / name
        package = by_path.get(source.resolve())
        if package is None or not source.is_file() or source.is_symlink():
            raise ValueError(f'Cannot attribute static MinGW-w64 runtime: {name}')
        components.append(('static MinGW-w64: ' + name, package))
    reference_root = Path(__file__).with_name('licenses') / 'windows'
    references = json.loads((reference_root / 'SOURCES.json').read_text(encoding='utf-8'))
    output = stage / 'licenses/windows'
    output.mkdir(parents=True, exist_ok=True)
    staged, rows = {}, []
    for component, (root, description, files) in components:
        notices = []
        for relative in files:
            parts = Path(relative).parts
            if len(parts) >= 5 and parts[1:3] == ('share', 'licenses'):
                source = root / relative
                if not source.is_file() or source.is_symlink():
                    raise ValueError(f'Missing Windows runtime licence: {relative}')
                destination = Path(*parts[3:])
                if destination.suffix.lower() != '.txt':
                    destination = destination.with_name(destination.name + '.txt')
                if destination in staged and digest(staged[destination]) != digest(source):
                    raise ValueError(f'Conflicting Windows runtime notices: {destination}')
                staged[destination] = source
                notices.append(destination)
        if not notices:
            # Some MSYS2 packages omit upstream notices. Committed copies
            # cover only the attributed package/version, never an unknown DLL.
            reference = references.get(description['NAME'][0] + '=' + description['VERSION'][0])
            if reference is None:
                raise ValueError(f'No licence texts for bundled runtime package: {description["NAME"][0]}')
            source = reference_root / reference['file']
            if digest(source) != reference['sha256']:
                raise ValueError('Windows runtime reference notice differs from its provenance')
            staged[Path('upstream') / source.name] = source
        rows.append('\t'.join((component, description['NAME'][0], description['VERSION'][0],
            (description.get('BASE') or description['NAME'])[0], ' '.join(description.get('LICENSE', [])),
            (description.get('URL') or [''])[0])))
    for relative, source in staged.items():
        destination = output / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, destination)
    (output / 'packages.tsv').write_text('component\tpackage\tversion\tsource_package\tlicense\turl\n' +
        '\n'.join(rows) + '\n', encoding='utf-8')
    shutil.copyfile(reference_root / 'SOURCES.json', output / 'upstream-SOURCES.json')
    (output / 'README.txt').write_text(
        'These unmodified runtime libraries and statically linked MinGW-w64 runtime come from the\n'
        'MSYS2 toolchain packages in packages.tsv. All installed licence texts for each owning\n'
        'package are included here, including the GCC runtime exception and MinGW-w64 notices.\n'
        'Corresponding source packages at the listed versions are available from\n'
        'https://github.com/msys2/MINGW-packages and https://repo.msys2.org/mingw/sources/.\n',
        encoding='utf-8')
