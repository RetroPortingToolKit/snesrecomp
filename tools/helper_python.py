"""The reviewed CPython that freezes content helpers for a release.

A frozen helper ships its interpreter, so the native modules it may contain
are reviewed for one exact build per platform: "pythons" in
release/licenses/content-helpers/SOURCES.json. Linux downloads that build by
URL and SHA-256 into the cache; Windows uses an installed copy.
"""
import json
import os
from pathlib import Path
import platform
import subprocess
import sys


CATALOG = Path(__file__).with_name('release') / 'licenses/content-helpers/SOURCES.json'
OVERRIDE = 'SNESRECOMP_HELPER_PYTHON'
PROBE = ('import json,platform,sys,sysconfig;print(json.dumps({"version":platform.python_version(),'
         '"platform":sysconfig.get_platform(),"base":sys.base_prefix}))')


def host_platform():
    machine = {'amd64': 'amd64', 'x86_64': 'amd64'}.get(platform.machine().lower(), platform.machine().lower())
    if os.name == 'nt':
        return 'win-' + machine
    if sys.platform.startswith('linux'):
        return 'linux-' + ('x86_64' if machine == 'amd64' else machine)
    return f'{sys.platform}-{machine}'


def reviewed():
    """The reviewed interpreter of this platform."""
    pythons = json.loads(CATALOG.read_text(encoding='utf-8'))['pythons']
    entry = pythons.get(host_platform())
    if entry is None:
        raise ValueError(f'No reviewed Python can freeze content helpers on {host_platform()} '
                         f'(reviewed: {", ".join(sorted(pythons))})')
    return entry


def probe(python):
    """Version, platform and base of an interpreter; None if it does not run."""
    try:
        result = subprocess.run([str(python), '-I', '-c', PROBE], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        return json.loads(result.stdout) if result.returncode == 0 else None
    except (OSError, ValueError):
        return None


def matches(python, entry):
    found = probe(python)
    return bool(found) and found['version'] == entry['version'] and found['platform'] == host_platform()


def installed_candidates(version):
    """Windows interpreters that may be the wanted version, without searching drives."""
    yield Path(sys.executable)
    import winreg
    tag = '.'.join(version.split('.')[:2])
    for hive in (winreg.HKEY_CURRENT_USER, winreg.HKEY_LOCAL_MACHINE):
        try:
            with winreg.OpenKey(hive, rf'Software\Python\PythonCore\{tag}\InstallPath') as key:
                yield Path(winreg.QueryValue(key, None)) / 'python.exe'
        except OSError:
            pass
    pyenv = Path(os.environ.get('PYENV_ROOT') or Path.home() / '.pyenv/pyenv-win')
    yield pyenv / 'versions' / version / 'python.exe'
    for directory in os.environ.get('PATH', '').split(os.pathsep):
        if directory:
            yield Path(directory) / 'python.exe'


def download(entry, cache):
    """The pinned build, unpacked once per SHA-256 under the cache."""
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "external/shared-cores/recomp-platform-core"))
    from recomp_toolchain import extract_pinned, fetch_pinned

    root = Path(cache) / 'python-base'
    home = root / entry['sha256']
    python = home / 'python/bin/python3'
    if python.is_file():
        return python
    archive = root / (entry['sha256'] + '.tar.gz')
    fetch_pinned(entry['url'], entry['sha256'], archive)
    try:
        extract_pinned(archive, entry['sha256'], home,
                       required=['python/bin/python3'], allow_links=True)
    except OSError:
        if not python.is_file():  # Another build may have finished first.
            raise
    return python


def select(cache):
    """Path of the reviewed interpreter; raises a message naming what is needed."""
    entry = reviewed()
    override = os.environ.get(OVERRIDE)
    if 'url' in entry:
        if override:
            raise ValueError(f'{OVERRIDE} is not used on {host_platform()}: the reviewed Python is a pinned download')
        python = download(entry, cache)
        if not matches(python, entry):
            raise ValueError(f'The reviewed Python {entry["version"]} does not run: {python}')
        return python
    seen = set()
    for candidate in [Path(override)] if override else installed_candidates(entry['version']):
        if candidate in seen or not candidate.is_file():
            continue
        seen.add(candidate)
        if matches(candidate, entry):
            return candidate
    where = f'{OVERRIDE}={override} is not it' if override else 'it is not installed'
    raise ValueError(f'Content helpers must be frozen with Python {entry["version"]} ({host_platform()}), and {where}; '
                     f'this is Python {platform.python_version()}. Install {entry["install"]} '
                     f'or set {OVERRIDE} to its python.exe')


def require(title, metadata, cache, build_dir, package_only=False):
    """Release preflight, before any build work: the interpreter for this title's helpers, or None."""
    if not metadata.get('content_helpers'):
        return None
    entry = reviewed()
    if not (Path(title) / 'build-requirements.txt').is_file():
        raise ValueError('A title with content helpers must pin PyInstaller in build-requirements.txt')
    if not package_only:
        return select(cache)
    record = Path(build_dir) / 'build-python.json'
    python = json.loads(record.read_text(encoding='utf-8'))['executable']
    if not matches(python, entry):
        found = probe(python)
        raise ValueError(f'The content helpers in {build_dir} were frozen with Python '
                         f'{found["version"] if found else "of an unknown version"}; packages need {entry["version"]} '
                         f'({host_platform()}). Build again without --package-only')
    return None
