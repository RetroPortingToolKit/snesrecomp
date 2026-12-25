"""The pinned SDL3 linked into Linux packages carries its notices and the backends players need."""
import json
from pathlib import Path
import sys

import pytest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import package_game  # noqa: E402
from release import linux_notices  # noqa: E402


@pytest.fixture
def cache(tmp_path):
    source, binary = tmp_path / 'sdl3-src', tmp_path / 'sdl3-build'
    for name in linux_notices.SDL_NOTICES:
        (source / name).parent.mkdir(parents=True, exist_ok=True)
        (source / name).write_text(f'terms of {name}\n')
    config = binary / 'include-config-release/build_config/SDL_build_config.h'
    config.parent.mkdir(parents=True)
    config.write_text(''.join(f'#define {macro} 1\n' for macro in linux_notices.SDL_BACKENDS))
    return {'SDL3_SOURCE_DIR': str(source), 'SDL3_BINARY_DIR': str(binary),
            'SNESRECOMP_SDL3_FETCH_VERSION': '3.4.10', 'SNESRECOMP_SDL3_FETCH_SHA256': 'ab' * 32}


def test_source_built_sdl_stages_its_notices_and_source(tmp_path, cache):
    linux_notices.collect_source_sdl(tmp_path / 'stage', cache)
    staged = tmp_path / 'stage/licenses/SDL3'
    record = json.loads((staged / 'SOURCE.json').read_text())
    assert record['version'] == '3.4.10' and record['sha256'] == 'ab' * 32
    assert set(record['notices']) == set(linux_notices.SDL_NOTICES)
    assert (staged / 'src/video/yuv2rgb/LICENSE').read_text() == 'terms of src/video/yuv2rgb/LICENSE\n'


def test_sdl_without_a_player_backend_refuses(tmp_path, cache):
    config = next(Path(cache['SDL3_BINARY_DIR']).rglob('SDL_build_config.h'))
    config.write_text(config.read_text().replace('#define SDL_VIDEO_DRIVER_WAYLAND 1', '/* #undef SDL_VIDEO_DRIVER_WAYLAND */'))
    with pytest.raises(ValueError, match='SDL3 was built without Wayland; install'):
        linux_notices.collect_source_sdl(tmp_path / 'stage', cache)


def test_sdl_without_its_notices_or_verified_source_refuses(tmp_path, cache):
    with pytest.raises(ValueError, match='verified by its hash'):
        linux_notices.collect_source_sdl(tmp_path / 'stage', {**cache, 'SNESRECOMP_SDL3_SOURCE_DIR': '/tree'})
    (Path(cache['SDL3_SOURCE_DIR']) / 'src/hidapi/LICENSE-bsd.txt').unlink()
    with pytest.raises(ValueError, match='Missing notice of the SDL3 release: src/hidapi/LICENSE-bsd.txt'):
        linux_notices.collect_source_sdl(tmp_path / 'stage', cache)


def test_an_installed_sdl_is_left_to_its_package_owner(tmp_path):
    linux_notices.collect_source_sdl(tmp_path / 'stage', {})
    assert not (tmp_path / 'stage').exists()


def test_only_linux_releases_ignore_an_installed_sdl(monkeypatch):
    pinned = '-DCMAKE_DISABLE_FIND_PACKAGE_SDL3=ON'
    monkeypatch.setattr(package_game.sys, 'platform', 'linux')
    assert pinned in package_game.release_definitions(False)
    monkeypatch.setattr(package_game.sys, 'platform', 'win32')
    assert package_game.release_definitions(False) == ('-DSNESRECOMP_GAMEPLAY_CONTROL=OFF', '-DSNESRECOMP_PRIVATE_REVIEW=OFF')
