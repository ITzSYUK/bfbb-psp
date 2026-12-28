"""Run the actual decal cache and clipper against non-colliding and curved receivers."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[1]


class ShadowSurfaceTests(unittest.TestCase):
    def test_receiver_projection_cache_and_batches_asan(self):
        if not shutil.which('g++'):
            self.skipTest('Host G++ unavailable; run in WSL')
        source=(ROOT/'src/port/Core/psp/iShadowSurface.cpp').read_text()
        source=re.sub(r'^#include[^\n]*', '', source, flags=re.M)
        code=(ROOT/'tests/cpp/shadow_surface_fixture.h').read_text()+source+(ROOT/'tests/cpp/shadow_surfaces.cpp').read_text()
        with tempfile.TemporaryDirectory() as tmp:
            exe=Path(tmp)/'surface'
            r=subprocess.run(['g++','-std=c++98','-O2','-Wall','-Wextra',
                '-fsanitize=address,undefined','-fno-sanitize-recover=all','-I',str(ROOT/'src/port/include'),
                '-x','c++','-','-o',str(exe)],input=code,text=True,capture_output=True)
            self.assertEqual(r.returncode,0,r.stderr)
            r=subprocess.run([str(exe)],text=True,capture_output=True)
            self.assertEqual(r.returncode,0,r.stderr)
            self.assertIn('surfaces passed',r.stdout)


if __name__=='__main__':
    unittest.main()
