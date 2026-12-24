"""A minimal title configured by the engine's own snesrecomp_add_game: real
metadata, engine sources and generators; stub generated code and launcher."""
import json
from pathlib import Path
import shutil
import subprocess

import pytest

import c_toolchain

ROOT = Path(__file__).resolve().parents[1]
CMAKE = shutil.which('cmake')
CC = c_toolchain.find_c_compiler()
AVAILABLE = (CMAKE is not None and CC is not None and all(map(shutil.which, ('ninja', 'git')))
             and (ROOT / 'external' / 'shared-cores' / 'recomp-mod-core' / 'CMakeLists.txt').is_file())
NEEDS = 'cmake, ninja, git, a C compiler and the shared-core submodule required'

# The launcher contributes no engine sources; its entry points are enough.
UI_STUB = '''
function(recomp_target_launcher_ui target)
endfunction()
function(_recomp_ui_resolve_console_assets out console)
    set(${out} "" PARENT_SCOPE)
endfunction()
'''
ENGINE = 'include("${SNESRECOMP_ROOT}/cmake/SnesGame.cmake")\n'


def project(name, body):
    return f'cmake_minimum_required(VERSION 3.20)\nproject({name} LANGUAGES C CXX)\n{body}'


def metadata(executable, **changes):
    return {'executable': executable, 'name': 'Fixture', 'players': 1, 'identity': 'rom_identity.txt',
            'mods': 'NONE', 'widescreen': False, 'netplay': False, 'cover': 'cover.tga', **changes}


def write_title(folder, title):
    folder.mkdir(parents=True, exist_ok=True)
    for name, text in {'title.json': json.dumps(title), 'VERSION': '1.0.0\n',
                       'rom_identity.txt': 'display_name = "Fixture"\nexpected_sha256 = ' + '0' * 64 + '\n',
                       'cover.tga': '', 'main.c': 'int main(void) { return 0; }\n', 'config.ini': ''}.items():
        (folder / name).write_text(text, encoding='utf-8')


def configure(source, build):
    """(return code, output with CMake's wrapping undone); skips without SDL3."""
    generated, ui = build.parent / 'generated', build.parent / 'ui'
    for folder in (generated, ui):
        folder.mkdir(exist_ok=True)
    (generated / 'program.c').write_text('int program;\n', encoding='utf-8')
    (ui / 'recomp_ui.cmake').write_text(UI_STUB, encoding='utf-8')
    run = subprocess.run(
        [CMAKE, '-S', source, '-B', build, '-G', 'Ninja', f'-DCMAKE_C_COMPILER={Path(CC).as_posix()}',
         '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON', '-DSNESRECOMP_SDL3_FETCH=OFF',
         '-DSNESRECOMP_BUILD_PURPOSE=developer', '-DSNESRECOMP_BUILD_PROFILE=release',
         f'-DSNESRECOMP_ROOT={ROOT.as_posix()}', f'-DRECOMP_UI_ROOT={ui.as_posix()}',
         f'-DSNESRECOMP_GENERATED_DIR={generated.as_posix()}'],
        capture_output=True, text=True, timeout=600)
    if 'SDL3 was not found' in run.stderr:
        pytest.skip('SDL3 development package required')
    return run.returncode, ' '.join((run.stdout + run.stderr).split())


def commands(build):
    """[(source, target, command)] as handed to the compiler."""
    import re
    return [(Path(e['file']), re.search(r'CMakeFiles[\\/]([^\\/]+)\.dir', e['command']).group(1), e['command'])
            for e in json.loads((build / 'compile_commands.json').read_text(encoding='utf-8'))]
