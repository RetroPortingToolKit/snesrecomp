"""What a Linux package carries, what it leaves to the system, and the oldest system it starts on."""
import argparse
from pathlib import Path
import re
import shutil
import subprocess
import sys

# The release container is Ubuntu 22.04 (tools/linux_container.py). SteamOS 3.5
# has glibc 2.37, so a program linked on a newer system does not start there.
FLOOR = {'GLIBC': (2, 35), 'GLIBCXX': (3, 4, 30), 'CXXABI': (1, 3, 13), 'GCC': (12, 0, 0)}

# The C library, the graphics and sound drivers, and libraries that every
# desktop system has. Ours would be older than what the player's drivers and
# desktop plugins expect, and the process can hold only one copy of each.
SYSTEM = re.compile(
    r'(linux-vdso|linux-gate|ld-linux[^/]*|lib(c|m|dl|pthread|rt|resolv|util|stdc\+\+|gcc_s|z|freetype|harfbuzz))\.so'
    r'|lib(GL|EGL|vulkan|drm|asound|pulse|wayland|X11|xcb)')


def provided_by_system(library):
    """True for a soname or a path; ldd names the loader by path when /lib is a link to /usr/lib."""
    return bool(SYSTEM.match(library.rsplit('/', 1)[-1]))


def dependencies(binary):
    """(soname, file) of each library the loader picks for an ELF file."""
    report = subprocess.run(['ldd', str(binary)], text=True, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, check=True).stdout
    for line in report.splitlines():
        if 'not found' in line:
            raise ValueError(f'Unresolved ELF dependency: {line.strip()}')
        match = re.match(r'\s*(\S+)\s+=>\s+(/\S+)', line)
        if match:
            yield match[1], Path(match[2])


def needed(path):
    """The sonames that one ELF file itself asks for and a player's system may lack."""
    return [name for name in re.findall(r'^\s+NEEDED\s+(\S+)', dynamic_section(path), re.M) if not provided_by_system(name)]


def packaged_libraries(*executables):
    """The libraries that a package of these programs carries; {soname: source}.

    Only direct needs are followed: what a library of the system needs itself
    also comes from the system, never in our older copy.
    """
    pending, libraries = list(executables), {}
    while pending:
        binary = pending.pop()
        files = dict(dependencies(binary))
        for name in needed(binary):
            if name not in libraries:
                libraries[name] = files[name]
                pending.append(files[name])
    return libraries


def copy_libraries(executable, destination):
    libraries = packaged_libraries(executable)
    for name, source in libraries.items():
        destination.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source.resolve(), destination / name)
    return libraries


def dynamic_section(path):
    return subprocess.check_output(['objdump', '-p', str(path)], text=True, stderr=subprocess.STDOUT)


def required_versions(path):
    """Symbol versions that one ELF file needs, such as GLIBC_2.35."""
    # Rows of "Version References": hash, flags, index, name. A library's own
    # "Version definitions" have another shape.
    return re.findall(r'^\s*0x[0-9a-f]+\s+0x[0-9a-f]+\s+\d+\s+(\S+)', dynamic_section(path), re.M)


def elf_files(root):
    for path in sorted(Path(root).rglob('*')):
        if path.is_symlink() or not path.is_file():
            continue
        with path.open('rb') as stream:
            if stream.read(4) == b'\x7fELF':
                yield path


def assert_complete(root):
    """Refuse a package that counts on a library which only the build machine is known to have."""
    root = Path(root)
    carried = {path.name for path in root.rglob('*')}
    problems = [f'{path.relative_to(root).as_posix()} needs {name}'
                for path in elf_files(root) for name in needed(path) if name not in carried]
    if problems:
        raise ValueError('The package lacks a library that a player may not have: ' + '; '.join(problems))


def assert_floor(root):
    """Refuse a package with a program or library that needs a newer system than FLOOR."""
    problems = set()
    for path in elf_files(root):
        for version in required_versions(path):
            family, _, number = version.partition('_')
            # GLIBC_ABI_DT_RELR and its like mark features that came after 2.35.
            if version.startswith('GLIBC_ABI_') or family in FLOOR and re.fullmatch(r'\d+(\.\d+)*', number) and \
                    tuple(map(int, number.split('.'))) > FLOOR[family]:
                problems.add(f'{path.relative_to(root).as_posix()} needs {version}')
    if problems:
        oldest = '.'.join(map(str, FLOOR['GLIBC']))
        raise ValueError(f'The package would not start on a system with glibc {oldest}: ' + '; '.join(sorted(problems)) +
                         '. Build releases with tools/linux_container.py; a package for this computer only is '
                         'package_game.py --purpose local')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description='Check that the ELF files of a folder start on the oldest supported system.')
    parser.add_argument('folder', type=Path, nargs='?')
    parser.add_argument('--libraries-of', type=Path, nargs='+', metavar='PROGRAM',
                        help='Instead print the library files that a package of these programs carries')
    args = parser.parse_args()
    if bool(args.folder) == bool(args.libraries_of):
        parser.error('give a folder or --libraries-of')
    try:
        if args.libraries_of:
            print(*packaged_libraries(*args.libraries_of).values(), sep='\n')
        else:
            assert_complete(args.folder)
            assert_floor(args.folder)
    except ValueError as error:
        sys.exit(f'linux_runtime: {error}')
