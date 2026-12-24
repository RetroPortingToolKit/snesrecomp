"""Exercise production CMake selections without a game, image or SDK build."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
CMAKE = os.environ.get('CMAKE') or shutil.which('cmake')


@unittest.skipUnless(CMAKE, 'CMake is required for configure checks')
class NativeDefaultsTest(unittest.TestCase):
    def configure(self, windows=False, processor='x86_64', pointer=8, options=()):
        production = (ROOT / 'runner/runner.cmake').read_text(encoding='utf-8')
        # Evaluate the real selection/validation statements; the remaining
        # runner adds unrelated SDL/net dependencies and source lists.
        start = production.index('set(_SNESRECOMP_FRAME_DEFAULT ')
        providers = production[start:production.index('set(SNESRECOMP_INTERP_READ_IMPL')]
        profile = (ROOT / 'cmake/SnesBuildProfile.cmake').as_posix()
        definitions = (ROOT / 'cmake/SnesSourceDefinitions.cmake').as_posix()
        with tempfile.TemporaryDirectory(prefix='snes-native-defaults-') as folder:
            work = Path(folder)
            (work / 'CMakeLists.txt').write_text(
                'cmake_minimum_required(VERSION 3.20)\nproject(defaults NONE)\n'
                f'set(WIN32 {"TRUE" if windows else "FALSE"})\n'
                'set(MINGW TRUE)\n'
                f'set(CMAKE_SYSTEM_PROCESSOR {processor})\nset(CMAKE_SIZEOF_VOID_P {pointer})\n'
                f'include("{profile}")\nsnesrecomp_configure_build_profile()\n'
                f'include("{definitions}")\n'
                + providers + '\nfile(WRITE "${CMAKE_BINARY_DIR}/selected.txt" '
                '"${SNESRECOMP_FRAME_IMPL};${SNESRECOMP_APU_TIME_IMPL};'
                '${SNESRECOMP_DSP_MIX_IMPL};${SNESRECOMP_EXECUTION_DEFAULT};${SNESRECOMP_CRC32_IMPL}")\n',
                encoding='utf-8')
            run = subprocess.run([CMAKE, '-S', str(work), '-B', str(work / 'build'), *options],
                                 capture_output=True, text=True)
            selected = work / 'build/selected.txt'
            return run, selected.read_text().split(';') if selected.exists() else None

    def test_fresh_native_choices(self):
        for windows, processor, pointer in ((True, 'AMD64', 8),
                (False, 'x86_64', 8), (False, 'aarch64', 8),
                (False, 'armv7', 4), (True, 'x86', 4)):
            with self.subTest(windows=windows, processor=processor):
                run, selected = self.configure(windows, processor, pointer)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                self.assertEqual(selected, ['AUTO', 'NATIVE', 'NATIVE', 'on', 'SLICE8'])

    def test_named_reference_build_selects_reference_providers(self):
        run, selected = self.configure(options=('-DSNESRECOMP_ENGINE_PATH=lle',))
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertEqual(selected, ['REFERENCE', 'LLE', 'LLE', 'off', 'BYTE'])

    def test_invalid_engine_path_is_rejected(self):
        run, selected = self.configure(options=('-DSNESRECOMP_ENGINE_PATH=unknown',))
        self.assertNotEqual(run.returncode, 0)
        self.assertIn('SNESRECOMP_ENGINE_PATH must be hle, lle or qa-stop', run.stderr)
        self.assertIsNone(selected)


if __name__ == '__main__':
    unittest.main()
