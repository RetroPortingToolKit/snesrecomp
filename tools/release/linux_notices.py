"""Attribute bundled ELF libraries to installed Debian-family packages."""
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess

from .static_notices import static_third_party


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def package_owner(source):
    candidates = [source.resolve(), source]
    if str(source.resolve()).startswith('/usr/lib/'):
        candidates.append(Path(str(source.resolve())[4:]))
    for candidate in dict.fromkeys(candidates):
        result = subprocess.run(['dpkg-query', '-S', str(candidate)], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        owners = {line.rsplit(': ', 1)[0] for line in result.stdout.splitlines()
                  if line.endswith(': ' + str(candidate))}
        if result.returncode == 0 and len(owners) == 1:
            owner = owners.pop()
            if re.fullmatch(r'[a-z0-9][a-z0-9+.-]*(?::[a-z0-9][a-z0-9-]*)?', owner):
                return owner
    raise ValueError(f'No installed package owns bundled ELF library: {source.name}')


def collect_linux_notices(stage, libraries):
    """Carry exact package notices and referenced common licences, before archiving."""
    if libraries and not shutil.which('dpkg-query'):
        raise ValueError('Linux runtime notice collection requires a Debian-family package database (dpkg-query)')
    output = stage / 'licenses/linux'
    output.mkdir(parents=True, exist_ok=True)
    manifest = output / 'libraries.json'
    rows = json.loads(manifest.read_text(encoding='utf-8')) if manifest.exists() else {}
    for soname, source in sorted(libraries.items()):
        staged = stage / 'lib' / soname
        if digest(staged) != digest(source):
            raise ValueError(f'Bundled ELF differs from its resolved dependency: {soname}')
        owner = package_owner(source)
        version = subprocess.check_output(['dpkg-query', '-W', '-f=${Version}', owner], text=True).strip()
        copyright_file = Path('/usr/share/doc') / owner.split(':')[0] / 'copyright'
        if not copyright_file.is_file():
            raise ValueError(f'Missing copyright notice for bundled Linux package: {owner}')
        notices = {Path(owner.replace(':', '_')) / 'copyright': copyright_file}
        text = copyright_file.read_text(encoding='utf-8', errors='replace')
        for name in re.findall(r'/usr/share/common-licenses/([A-Za-z0-9][A-Za-z0-9_.+-]*)', text):
            name = name.rstrip('.')
            common = Path('/usr/share/common-licenses') / name
            if not common.is_file():
                raise ValueError(f'Missing referenced common license: {name} ({owner})')
            notices[Path('common-licenses') / name] = common
        hashes = {}
        for relative, source_notice in sorted(notices.items()):
            destination = output / relative
            destination.parent.mkdir(parents=True, exist_ok=True)
            if destination.exists() and digest(destination) != digest(source_notice):
                raise ValueError(f'Conflicting Linux runtime notice: {relative}')
            shutil.copyfile(source_notice, destination)
            hashes[relative.as_posix()] = digest(destination)
        row = {'package': owner, 'version': version, 'sha256': digest(staged), 'notices': hashes}
        if soname in rows and rows[soname] != row:
            raise ValueError(f'Conflicting Linux runtime attribution: {soname}')
        rows[soname] = row
    manifest.write_text(json.dumps(rows, indent=2, sort_keys=True) + '\n', encoding='utf-8')
    static_root = Path(__file__).with_name('licenses') / 'static'
    static_rows = []
    for binary, name, entry in static_third_party(stage, {}, headers=(b'\x7fELF',)):
        for notice in entry['notices']:
            destination = stage / 'licenses/static' / notice['file']
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(static_root / notice['file'], destination)
        static_rows.append({'binary': binary, 'component': name, 'version': entry['version'],
                            'notices': entry['notices']})
    if static_rows:
        (stage / 'licenses/static/libraries.json').write_text(
            json.dumps(static_rows, indent=2, sort_keys=True) + '\n', encoding='utf-8')
