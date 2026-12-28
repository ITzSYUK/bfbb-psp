"""ASan/UBSan tests of the production ordered-strip builder and range selector."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

class OrderedStripTests(unittest.TestCase):
    def test_production_topology_ranges_budget_and_fallback(self):
        if not shutil.which('g++'):
            self.skipTest('Host G++ unavailable; run in WSL')
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp)/'strip'
            result = subprocess.run(['g++','-std=c++98','-O2','-Wall','-Wextra',
                '-fno-pie','-no-pie','-fsanitize=address,undefined',
                '-I',str(ROOT/'src/port/include'),str(ROOT/'tests/cpp/ordered_strip.cpp'),
                '-o',str(exe)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
            result = subprocess.run([str(exe)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
