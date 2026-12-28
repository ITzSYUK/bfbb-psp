"""Run controller fail-safe tests without launching an emulator."""
from pathlib import Path
import shutil
import subprocess
import unittest


class PpssppControllerTests(unittest.TestCase):
    def test_controller_input_release(self):
        node = shutil.which("node")
        if not node:
            self.skipTest("Node unavailable")
        script = Path(__file__).with_name("test_ppsspp_control.mjs")
        result = subprocess.run([node, "--test", str(script)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
