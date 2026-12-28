"""Run the real portable save transaction with injected I/O failures and power cuts."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class SaveStoreTests(unittest.TestCase):
    def test_transaction_faults_and_validation(self):
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        with tempfile.TemporaryDirectory() as tmp:
            executable = Path(tmp) / "save_store"
            subprocess.run(["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-I", str(ROOT / "src/port/include"),
                            str(ROOT / "tests/cpp/save_store.cpp"), "-o", str(executable)],
                           check=True, capture_output=True, text=True)
            subprocess.run([str(executable)], check=True, capture_output=True, text=True)

    def test_isavegame_handles_real_psp_fatms_quirks(self):
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        with tempfile.TemporaryDirectory() as tmp:
            include = Path(tmp)
            for name in ("isavegame.h", "platform.h", "pspiofilemgr.h", "pspiofilemgr_devctl.h", "psprtc.h"):
                (include / name).write_text("#pragma once\n")
            executable = include / "isavegame_fatms"
            subprocess.run(["g++", "-std=c++98", "-O2", "-Wall", "-Wextra",
                            "-fsanitize=address,undefined", "-I", str(include),
                            "-I", str(ROOT / "src/port/include"),
                            str(ROOT / "tests/cpp/isavegame_fatms.cpp"), "-o", str(executable)],
                           check=True, capture_output=True, text=True)
            subprocess.run([str(executable)], cwd=tmp, check=True, capture_output=True, text=True)
