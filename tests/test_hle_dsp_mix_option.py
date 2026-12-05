"""SNESRECOMP_HLE_DSP_MIX: the S-DSP of a native build, chosen at configure time."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CMAKE = os.environ.get('CMAKE') or shutil.which('cmake')


@unittest.skipUnless(CMAKE, 'CMake is required for configure checks')
class HleDspMixOptionTest(unittest.TestCase):
    def configure(self, *options):
        with tempfile.TemporaryDirectory(prefix='snes-hle-dsp-mix-') as folder:
            work = Path(folder)
            profile = (ROOT / 'cmake/SnesBuildProfile.cmake').as_posix()
            (work / 'CMakeLists.txt').write_text(
                'cmake_minimum_required(VERSION 3.20)\nproject(profile NONE)\n'
                f'include("{profile}")\nsnesrecomp_configure_build_profile()\n'
                'file(WRITE "${CMAKE_BINARY_DIR}/selected.txt" '
                '"${SNESRECOMP_DSP_MIX_IMPL};${SNESRECOMP_EXECUTION_DEFAULT};'
                '${SNESRECOMP_APU_TIME_IMPL}")\n', encoding='utf-8')
            run = subprocess.run([CMAKE, '-S', str(work), '-B', str(work / 'build'), *options],
                                 capture_output=True, text=True)
            selected = work / 'build/selected.txt'
            return run, selected.read_text().split(';') if selected.exists() else None

    def test_native_build_defaults_to_the_sample_mixer(self):
        run, selected = self.configure()
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertEqual(selected, ['NATIVE', 'on', 'NATIVE'])

    def test_native_build_can_take_the_per_clock_dsp(self):
        for path in ('hle', 'qa-stop'):
            with self.subTest(path=path):
                run, selected = self.configure(f'-DSNESRECOMP_ENGINE_PATH={path}',
                                               '-DSNESRECOMP_HLE_DSP_MIX=LLE')
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                self.assertEqual(selected, ['LLE', 'on', 'NATIVE'])

    def test_reference_build_keeps_its_own_selection(self):
        run, selected = self.configure('-DSNESRECOMP_ENGINE_PATH=lle',
                                       '-DSNESRECOMP_HLE_DSP_MIX=NATIVE')
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertEqual(selected, ['LLE', 'off', 'LLE'])

    def test_invalid_choice_is_rejected(self):
        run, selected = self.configure('-DSNESRECOMP_HLE_DSP_MIX=per-clock')
        self.assertNotEqual(run.returncode, 0)
        self.assertIn('SNESRECOMP_HLE_DSP_MIX must be NATIVE or LLE', run.stderr)
        self.assertIsNone(selected)


if __name__ == '__main__':
    unittest.main()
