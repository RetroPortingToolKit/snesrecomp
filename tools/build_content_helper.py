"""Freeze a declared content extractor; players need no Python installation."""
import argparse
import hashlib
import importlib.metadata
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import sysconfig
from content_helpers import COMPRESSION_CORE, declarations, source_digest, helper_data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--title', type=Path, required=True)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--name', required=True)
    parser.add_argument('--declaration', type=Path, required=True)
    args = parser.parse_args()
    title, build = args.title.resolve(), args.build_dir.resolve()
    metadata = {'content_helpers': [json.loads(args.declaration.read_text(encoding='utf-8'))]}
    item = next(x for x in declarations(title, metadata) if x['name'] == args.name)
    work = build / 'content-helpers' / args.name
    notices = work / 'licenses'
    notices.mkdir(parents=True, exist_ok=True)
    freezer = ['-m', 'PyInstaller']
    if item.get('compression'):
        freezer = [str(COMPRESSION_CORE / 'tools/freeze_python.py'),
                   '--work-dir', str(work / 'compression'), '--', '--noupx']
    command = [sys.executable, *freezer, '--noconfirm', '--clean',
        '--onefile', '--paths', str(Path(__file__).parent), '--name', args.name, '--distpath', str(build),
        '--workpath', str(work / 'build'), '--specpath', str(work)]
    for module in item.get('exclude', []):
        command += ['--exclude-module', module]
    for source, destination in helper_data(title, item):
        command += ['--add-data', str(source) + os.pathsep + destination.parent.as_posix()]
    command.append(str(title / item['entry']))
    subprocess.run(command, cwd=title, check=True)
    notice_names = []
    if item.get('compression'):
        leaf = 'recomp-compression-LICENSE.txt'
        shutil.copyfile(COMPRESSION_CORE / 'LICENSE', notices / leaf)
        notice_names.append(leaf)
    for package in item.get('notices', ['PyInstaller']):
        distribution = importlib.metadata.distribution(package)
        copied = 0
        for entry in distribution.files or ():
            if '.dist-info/' not in str(entry) or not any(
                    p.lower().startswith(('license', 'copying')) for p in entry.parts):
                continue
            source = Path(distribution.locate_file(entry))
            if source.is_file():
                leaf = package + '-' + source.name
                shutil.copyfile(source, notices / leaf)
                notice_names.append(leaf)
                copied += 1
        if not copied:
            raise RuntimeError(f'Missing redistribution notice for {package}')
    version = f'{sys.version_info.major}.{sys.version_info.minor}'
    candidates = [Path(sys.base_prefix) / 'LICENSE.txt',
        Path(sys.base_prefix) / 'LICENSE',
        Path(sysconfig.get_path('stdlib')) / 'LICENSE.txt',
        Path(f'/usr/share/doc/python{version}/copyright')]
    for root in (Path(sys.base_prefix) / 'share/licenses', Path('/usr/share/licenses')):
        if root.is_dir():
            for directory in root.glob('python*'):
                candidates.extend(directory / leaf for leaf in ('LICENSE', 'LICENSE.txt', 'copyright'))
    python_license = next((p for p in candidates if p.is_file()), None)
    if python_license is None:
        raise RuntimeError('Cannot locate Python redistribution notice')
    shutil.copyfile(python_license, notices / 'Python.txt')
    notice_names.append('Python.txt')
    executable = build / (args.name + ('.exe' if os.name == 'nt' else ''))
    record = dict(source_digest=source_digest(title, item),
        python_version=sys.version, pyinstaller_version=importlib.metadata.version('PyInstaller'),
        sha256=hashlib.sha256(executable.read_bytes()).hexdigest(),
        notices={leaf: hashlib.sha256((notices / leaf).read_bytes()).hexdigest()
                 for leaf in notice_names})
    (build / 'content-helpers' / (args.name + '.json')).write_text(
        json.dumps(record, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
