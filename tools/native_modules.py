"""Additional compiled cartridge modules, generated from the original input."""
from pathlib import Path
import hashlib
import re


def declarations(title, metadata):
    title = Path(title).resolve()
    result, names, prefixes = [], set(), set()
    for item in metadata.get('native_modules', []):
        name, prefix = item['id'], item['prefix']
        if (not re.fullmatch(r'[A-Za-z0-9_-]+', name) or name in names or
                not re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]*', prefix) or prefix in prefixes):
            raise ValueError('Native modules require unique IDs and C prefixes')
        cfg = Path(item.get('cfg_dir', metadata.get('cfg_dir', 'recomp')))
        if cfg.is_absolute() or '..' in cfg.parts or not (title / cfg).is_dir():
            raise ValueError('Native module cfg_dir must be a title directory')
        if ('define' in item and not re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]*', item['define'])):
            raise ValueError('Invalid native module availability definition')
        for overlay in item.get('image_overlays', []):
            path = Path(overlay['file'])
            source = title / path
            if (path.is_absolute() or '..' in path.parts or source.is_symlink() or
                    not source.resolve().is_relative_to(title) or not source.is_file() or
                    hashlib.sha256(source.read_bytes()).hexdigest() != overlay['sha256']):
                raise ValueError('Invalid native module image overlay')
        for profile in item.get('profiles', []):
            path = Path(profile)
            source = title / path
            if (path.is_absolute() or '..' in path.parts or source.is_symlink() or
                    not source.resolve().is_relative_to(title) or not source.is_file()):
                raise ValueError('Native module profiles must be title files')
        names.add(name)
        prefixes.add(prefix)
        result.append(item)
    return result
