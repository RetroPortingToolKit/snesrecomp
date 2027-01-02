#!/usr/bin/env python3
"""Run a build command in the Linux release container: Ubuntu 22.04, glibc 2.35.

    python linux_container.py --source . --work /big/linux --settings settings.json \\
        --input game.rom -- python3 tools/package.py --rom /input/game.rom --output /work/out/Game.tar.gz

The command after -- is the engine's or game's own. It runs in /work/source:

    /work/source  --source: the checkout, with its submodules
    /work/out     --work: put the build, its caches and the package here
    /input        each --input by its file name, read only

packaging/linux/release.Dockerfile defines the image and its build arguments.
--settings is a JSON object with values for them, such as RUST and
EXTRA_PACKAGES. An image is built once for each recipe and set of values.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

RECIPE = Path(__file__).resolve().parents[1] / 'packaging/linux/release.Dockerfile'


def image_name(recipe, settings):
    content = json.dumps([recipe.decode(), settings], sort_keys=True)
    return 'recomp-linux-release:' + hashlib.sha256(content.encode()).hexdigest()[:16]


def image_command(image, settings):
    return ['docker', 'build', '-t', image,
            *(word for name, value in sorted(settings.items()) for word in ('--build-arg', f'{name}={value}')), '-']


def read_settings(path, recipe):
    settings = json.loads(path.read_text(encoding='utf-8')) if path else {}
    known = {line.split()[1].partition('=')[0] for line in recipe.decode().splitlines() if line.startswith('ARG ')}
    if not isinstance(settings, dict) or not all(isinstance(value, str) for value in settings.values()):
        raise ValueError(f'Settings must be a JSON object of strings: {path}')
    if set(settings) - known:
        raise ValueError(f'The recipe has no argument {", ".join(sorted(set(settings) - known))}')
    return settings


def mount(source, target, read_only=False):
    # --mount, unlike -v, refuses a missing source instead of creating it.
    if ',' in str(source):
        raise ValueError(f'Docker cannot mount a path with a comma: {source}')
    return ['--mount', f'type=bind,source={Path(source).resolve()},target={target}' + (',readonly' if read_only else '')]


def run_command(args, image, words):
    if not words:
        raise ValueError('Give the build command after --')
    if (args.source / '.git').is_file():
        raise ValueError('Use a normal clone: a git worktree names a directory outside the container')
    command = ['docker', 'run', '--rm', '--init', '--workdir', '/work/source',
               *mount(args.source, '/work/source'), *mount(args.work, '/work/out'),
               '--env', 'HOME=/work/out/home', '--env', 'PYTHONDONTWRITEBYTECODE=1',
               # The mounted checkout belongs to the host's user, and a Windows
               # host shows every file as executable.
               '--env', 'GIT_CONFIG_COUNT=2',
               '--env', 'GIT_CONFIG_KEY_0=safe.directory', '--env', 'GIT_CONFIG_VALUE_0=*',
               '--env', 'GIT_CONFIG_KEY_1=core.fileMode', '--env', 'GIT_CONFIG_VALUE_1=false']
    if hasattr(os, 'getuid'):
        command += ['--user', f'{os.getuid()}:{os.getgid()}']
    names = set()
    for path in args.input:
        if path.name in names:
            raise ValueError(f'Two inputs have the same name: {path.name}')
        names.add(path.name)
        command += mount(path, '/input/' + path.name, True)
    return [*command, image, *words]


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    at = argv.index('--') if '--' in argv else len(argv)
    argv, words = argv[:at], argv[at + 1:]
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--source', type=Path, required=True, help='Checkout to build')
    parser.add_argument('--work', type=Path, required=True, help='Host directory for everything the build writes')
    parser.add_argument('--input', type=Path, action='append', default=[], help='Read-only file at /input/<name>')
    parser.add_argument('--settings', type=Path, help='JSON file with build arguments for the image')
    args = parser.parse_args(argv)
    # Docker reads the recipe itself, with the same bytes on every host.
    recipe = RECIPE.read_bytes().replace(b'\r\n', b'\n')
    settings = read_settings(args.settings, recipe)
    image = image_name(recipe, settings)
    (args.work / 'home').mkdir(parents=True, exist_ok=True)
    command = run_command(args, image, words)
    if subprocess.run(['docker', 'image', 'inspect', image], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode:
        subprocess.run(image_command(image, settings), input=recipe, check=True)
    return subprocess.run(command).returncode


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f'linux_container: {error}')
