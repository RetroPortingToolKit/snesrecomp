"""Attribute bundled ELF libraries to installed Debian-family packages, and a source-built SDL3 to its release."""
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
    raise ValueError(f'No installed package owns bundled ELF library: {source.name} (from {source})')


# A build machine without these development packages still compiles SDL3, but
# players would lose the display server, sound or controllers.
SDL_BACKENDS = {'SDL_VIDEO_DRIVER_X11': 'X11', 'SDL_VIDEO_DRIVER_WAYLAND': 'Wayland',
                'SDL_AUDIO_DRIVER_PULSEAUDIO': 'PulseAudio', 'SDL_AUDIO_DRIVER_PIPEWIRE': 'PipeWire',
                'SDL_AUDIO_DRIVER_ALSA': 'ALSA', 'SDL_JOYSTICK_HIDAPI': 'HIDAPI', 'HAVE_LIBUDEV_H': 'udev'}
SDL_NOTICES = ('LICENSE.txt', 'src/hidapi/LICENSE.txt', 'src/hidapi/LICENSE-bsd.txt', 'src/video/yuv2rgb/LICENSE')


def collect_source_sdl(stage, cache):
    """Carry the notices of the pinned SDL3 linked into the game; cache is the build's CMake cache."""
    if 'SDL3_SOURCE_DIR' not in cache:
        return  # An installed SDL3 is a bundled library with a package owner.
    if cache.get('SNESRECOMP_SDL3_SOURCE_DIR'):
        raise ValueError('A package needs the SDL3 release verified by its hash, not SNESRECOMP_SDL3_SOURCE_DIR')
    configs = list(Path(cache['SDL3_BINARY_DIR']).glob('include-config-*/build_config/SDL_build_config.h'))
    if len(configs) != 1:
        raise ValueError('Cannot find the configuration of the SDL3 built for this package')
    defined = set(re.findall(r'^#define (\w+) ', configs[0].read_text(encoding='utf-8'), re.M))
    missing = [name for macro, name in SDL_BACKENDS.items() if macro not in defined]
    if missing:
        raise ValueError(f'SDL3 was built without {", ".join(missing)}; install their development packages '
                         'and use a new build directory')
    version = cache['SNESRECOMP_SDL3_FETCH_VERSION']
    row = {'component': 'SDL3', 'version': version, 'linked': 'static',
           'source': f'https://github.com/libsdl-org/SDL/releases/download/release-{version}/SDL3-{version}.tar.gz',
           'sha256': cache['SNESRECOMP_SDL3_FETCH_SHA256'], 'notices': {}}
    for name in SDL_NOTICES:
        source = Path(cache['SDL3_SOURCE_DIR']) / name
        if source.is_symlink() or not source.is_file():
            raise ValueError(f'Missing notice of the SDL3 release: {name}')
        destination = stage / 'licenses/SDL3' / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, destination)
        row['notices'][name] = digest(destination)
    (stage / 'licenses/SDL3/SOURCE.json').write_text(json.dumps(row, indent=2) + '\n', encoding='utf-8')


def collect_linux_notices(stage, libraries):
    """Carry exact package notices and referenced common licences, before archiving."""
    if libraries and not shutil.which('dpkg-query'):
        raise ValueError('The notices of bundled libraries come from a Debian-family package database (dpkg-query): '
                         + ', '.join(sorted(libraries)) + '. Build releases with tools/linux_container.py; a package '
                         'for this computer only is package_game.py --purpose local')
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
