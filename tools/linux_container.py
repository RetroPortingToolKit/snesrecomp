#!/usr/bin/env python3
"""Build and package a title for Linux in the release container.

    python snesrecomp/tools/linux_container.py --title . --work /big/linux \\
        --rom original.sfc --output Title-linux-v1.2.3-x86_64.tar.gz -- --jobs 8 --appimage

packaging/linux/release.Dockerfile defines the container. Everything that a
build writes goes to --work on the host, never into the image:

    /work/title  the title checkout, with its engine and recomp-ui submodules
    /work/out    --work: build/, cache/, stage/ and the finished package
    /input       --rom as /input/original.sfc, each --input by its file name;
                 read only

The words after -- go to tools/package_game.py. With --shell they are a command
to run in the same environment instead.
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys

ENGINE = Path(__file__).resolve().parents[1]
IMAGE = 'snesrecomp-linux-release:ubuntu22.04'
RECIPE = 'packaging/linux/release.Dockerfile'


def image_command(image):
    return ['docker', 'build', '-t', image, '-f', str(ENGINE / RECIPE), str(ENGINE)]


def mount(source, target, read_only=False):
    # --mount, unlike -v, refuses a missing source instead of creating it.
    if ',' in str(source):
        raise ValueError(f'Docker cannot mount a path with a comma: {source}')
    return ['--mount', f'type=bind,source={Path(source).resolve()},target={target}' + (',readonly' if read_only else '')]


def run_command(args, words):
    title = args.title.resolve()
    if not (title / 'title.json').is_file():
        raise ValueError(f'Not a title checkout: {title}')
    if not (title / '.git').is_dir():
        raise ValueError('Use a normal clone of the title: a git worktree names a directory outside the container')
    if not (title / 'snesrecomp/tools/package_game.py').is_file():
        raise ValueError('The title checkout has no engine: git submodule update --init --recursive')
    command = ['docker', 'run', '--rm', '--init', '--workdir', '/work/title',
               *mount(title, '/work/title'), *mount(args.work, '/work/out'),
               '--env', 'HOME=/work/out/home', '--env', 'PYTHONDONTWRITEBYTECODE=1',
               # The mounted checkout belongs to the host's user, and a Windows
               # host shows every file as executable.
               '--env', 'GIT_CONFIG_COUNT=2',
               '--env', 'GIT_CONFIG_KEY_0=safe.directory', '--env', 'GIT_CONFIG_VALUE_0=*',
               '--env', 'GIT_CONFIG_KEY_1=core.fileMode', '--env', 'GIT_CONFIG_VALUE_1=false']
    if hasattr(os, 'getuid'):
        command += ['--user', f'{os.getuid()}:{os.getgid()}']
    if args.rom:
        command += mount(args.rom, '/input/original.sfc', True)
    names = {'original.sfc'}
    for path in args.input:
        if path.name in names:
            raise ValueError(f'Two inputs have the same name: {path.name}')
        names.add(path.name)
        command += mount(path, '/input/' + path.name, True)
    command.append(args.image)
    if args.shell:
        return [*command, *words]
    if not args.rom or not args.output:
        raise ValueError('Packaging needs --rom and --output')
    if Path(args.output).name != args.output:
        raise ValueError('--output is a file name; the package is written to --work')
    return [*command, 'python3', '/work/title/snesrecomp/tools/package_game.py', '--title', '/work/title',
            '--rom', '/input/original.sfc', '--build-dir', '/work/out/build', '--cache', '/work/out/cache',
            '--stage', '/work/out/stage', '--output', '/work/out/' + args.output, *words]


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    words = []
    if '--' in argv:
        at = argv.index('--')
        argv, words = argv[:at], argv[at + 1:]
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--title', type=Path, required=True, help='Title checkout')
    parser.add_argument('--work', type=Path, required=True, help='Host directory for everything the build writes')
    parser.add_argument('--rom', type=Path)
    parser.add_argument('--input', type=Path, action='append', default=[], help='Extra read-only file at /input/<name>')
    parser.add_argument('--output', help='File name of the package, written to --work')
    parser.add_argument('--image', default=IMAGE)
    parser.add_argument('--shell', action='store_true')
    args = parser.parse_args(argv)
    if args.shell and not words:
        parser.error('Give a command after --')
    if args.work.resolve().drive.upper() == 'C:':
        parser.error(f'Choose a non-system drive: {args.work}')
    try:
        (args.work / 'home').mkdir(parents=True, exist_ok=True)
        command = run_command(args, words)
    except ValueError as error:
        parser.error(str(error))
    # Docker reuses every finished step, so an unchanged recipe costs seconds
    # and a changed pin is never missed.
    subprocess.run(image_command(args.image), check=True)
    print('[container] ' + subprocess.list2cmdline(command), flush=True)
    return subprocess.run(command).returncode


if __name__ == '__main__':
    sys.exit(main())
