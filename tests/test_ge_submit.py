"""Run actual GE submission wrappers with original PSPSDK command emitters."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class GeSubmitTests(unittest.TestCase):
    def test_sdk_emission_publication_cache_and_restart(self):
        if not shutil.which('g++'):
            self.skipTest('Host G++ unavailable; run in WSL')
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            # Only the OS entry points are simulated; command emitters below are
            # original PSPSDK .c files, production wrappers are a separate TU.
            (tmp/'pspgu.h').write_text('enum { GU_DIRECT=0 };\n')
            (tmp/'pspge.h').write_text('')
            (tmp/'pspdisplay.h').write_text('')
            (tmp/'pspuser.h').write_text('')
            (tmp/'pspkernel.h').write_text('extern "C" {\nvoid sceKernelDcacheWritebackRange(const void*,unsigned);\nvoid sceKernelDcacheWritebackInvalidateRange(const void*,unsigned);\n}\n')
            (tmp/'platform.h').write_text('void platform_log(const char*,...);\n')
            exe = tmp/'test'
            cmd = ['g++', '-std=c++98', '-O2', '-Wall', '-Wextra', '-fpermissive',
                   '-fno-pie', '-no-pie', '-fsanitize=address,undefined', '-DBFBB_GE_HOST_TEST',
                   '-I', str(tmp), '-I', str(ROOT/'tests/fixtures/pspsdk_gu'),
                   '-I', str(ROOT/'src/port/include'), str(ROOT/'tests/cpp/ge_submit.cpp'),
                   *[str(ROOT/'tests/fixtures/pspsdk_gu'/name) for name in
                     ('sceGuDrawArray.c', 'sceGuGetMemory.c', 'sceGuClear.c', 'sceGuFinishId.c',
                      'sceGuBeginObject.c', 'sceGuEndObject.c', 'sceGuSignal.c')],
                   str(ROOT/'src/port/rw/psp_ge_submit.cpp'),
                   '-Wl,--wrap=sceGuDrawArray,--wrap=sceGuGetMemory,--wrap=sceGuClear',
                   '-Wl,--wrap=sceGuFinishId,--wrap=sceGeListUpdateStallAddr', '-o', str(exe)]
            result = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
