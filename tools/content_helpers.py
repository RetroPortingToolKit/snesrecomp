"""Declared, source-built content tools; never arbitrary build-tree payloads."""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

COMPRESSION_CORE = Path(__file__).resolve().parents[1] / 'external/shared-cores/recomp-compression-core'


def helper_data(title, item):
    roots = {'title': Path(title).resolve(), 'engine': Path(__file__).resolve().parents[1]}
    for data in item.get('data', []):
        root = roots[data.get('source', 'title')]
        path, destination = Path(data['path']), Path(data.get('destination', data['path']))
        source = root / path
        if (path.is_absolute() or '..' in path.parts or destination.is_absolute() or
                '..' in destination.parts or source.is_symlink() or
                not source.resolve().is_relative_to(root) or not source.is_file() or
                destination.name != source.name):
            raise ValueError('Helper data must name a committed source file and relative destination')
        subprocess.run(['git', '-C', str(root), 'ls-files', '--error-unmatch', '--', path.as_posix()],
                       check=True, stdout=subprocess.DEVNULL)
        yield source, destination


def declarations(title, metadata):
    title = Path(title).resolve()
    result, names = [], set()
    for item in metadata.get('content_helpers', []):
        name, entry = item['name'], Path(item['entry'])
        if not isinstance(item.get('compression', False), bool):
            raise ValueError('The compression option must be a boolean')
        if not re.fullmatch(r'[A-Za-z0-9_-]+', name) or name in names:
            raise ValueError('Content helper names must be unique simple names')
        if name == metadata.get('executable') or name.lower() in ('assets', 'mods', 'licenses'):
            raise ValueError('Content helper name collides with package contents')
        if entry.is_absolute() or '..' in entry.parts or entry.suffix != '.py':
            raise ValueError('A content helper must name a title-owned Python entry')
        source = title / entry
        if source.is_symlink() or not source.resolve().is_relative_to(title) or not source.is_file():
            raise ValueError(f'Invalid content helper entry: {entry}')
        names.add(name)
        result.append(item)
    return result


def source_digest(title, item):
    title = Path(title).resolve()
    directory = Path(item['entry']).parent.as_posix()
    paths = subprocess.check_output(['git', '-C', str(title), 'ls-files', '-z', '--', directory])
    inputs = {}
    for raw in paths.split(b'\0'):
        if not raw:
            continue
        name = raw.decode('utf-8')
        source = title / name
        if source.suffix != '.py':
            continue
        if source.is_symlink() or not source.resolve().is_relative_to(title):
            raise ValueError(f'Linked helper input: {name}')
        inputs[name] = hashlib.sha256(source.read_bytes()).hexdigest()
    if Path(item['entry']).as_posix() not in inputs:
        raise ValueError('Content helper entry must be committed')
    for name in ('build_content_helper.py', 'content_helpers.py', 'content_lock.py',
                 'content_progress.py'):
        inputs['engine/' + name] = hashlib.sha256(Path(__file__).with_name(name).read_bytes()).hexdigest()
    for source, destination in helper_data(title, item):
        inputs['data/' + destination.as_posix()] = hashlib.sha256(source.read_bytes()).hexdigest()
    if item.get('compression'):
        for pattern in ('Cargo.toml', 'Cargo.lock', 'LICENSE', 'python/*.py', 'tools/*.py', 'src/*.rs'):
            for source in COMPRESSION_CORE.glob(pattern):
                key = 'compression/' + source.relative_to(COMPRESSION_CORE).as_posix()
                inputs[key] = hashlib.sha256(source.read_bytes()).hexdigest()
    blob = json.dumps([item, inputs], sort_keys=True).encode()
    return hashlib.sha256(blob).hexdigest()


def built_helpers(title, build_dir, metadata):
    """Validate the exact binaries and notices made by the shared recipe."""
    for item in declarations(title, metadata):
        name = item['name']
        record = json.loads((build_dir / 'content-helpers' / (name + '.json')).read_text())
        if record['source_digest'] != source_digest(title, item):
            raise ValueError(f'Content helper inputs changed: {name}')
        leaf = name + ('.exe' if os.name == 'nt' else '')
        source = build_dir / leaf
        if source.is_symlink() or hashlib.sha256(source.read_bytes()).hexdigest() != record['sha256']:
            raise ValueError(f'Content helper binary changed: {name}')
        yield source, Path(leaf)
        for leaf, digest in record['notices'].items():
            if not re.fullmatch(r'[A-Za-z0-9_.-]+', leaf) or leaf in ('.', '..'):
                raise ValueError('Invalid helper notice filename')
            source = build_dir / 'content-helpers' / name / 'licenses' / leaf
            if source.is_symlink() or hashlib.sha256(source.read_bytes()).hexdigest() != digest:
                raise ValueError(f'Content helper notice changed: {name}/{leaf}')
            yield source, Path('licenses/content-helpers') / name / leaf
