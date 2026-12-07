"""Match native binaries to the engine's versioned upstream notice catalog."""
import hashlib
import json
from pathlib import Path
import re


def static_third_party(stage, attributed, *, headers=(b'MZ',)):
    """Recognised code at an unreviewed version stops packaging."""
    root = Path(__file__).with_name('licenses') / 'static'
    catalog = json.loads((root / 'SOURCES.json').read_text(encoding='utf-8'))
    found = []
    for binary in sorted(stage.rglob('*')):
        relative = binary.relative_to(stage).as_posix()
        if (not binary.is_file() or binary.is_symlink() or relative in attributed or
                relative.split('/', 1)[0] == 'licenses'):
            continue
        with binary.open('rb') as stream:
            if not stream.read(max(map(len, headers))).startswith(headers):
                continue
        data = binary.read_bytes()
        for name, entry in catalog.items():
            if not any(re.search(marker.encode('latin-1'), data) for marker in entry['markers']):
                continue
            if not all(re.search(item.encode('latin-1'), data) for item in entry['evidence']):
                raise ValueError(f'Unreviewed version of statically linked {entry["component"]} in {relative}')
            for notice in entry['notices']:
                source = root / notice['file']
                if (source.is_symlink() or not source.is_file() or
                        hashlib.sha256(source.read_bytes()).hexdigest() != notice['sha256']):
                    raise ValueError(f'Static library notice differs from its provenance: {notice["file"]}')
            found.append((relative, name, entry))
    return found
