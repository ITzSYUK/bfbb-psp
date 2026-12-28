"""Compile-time size/alignment and host fallback tests for psp_scratchpad.h."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class ScratchpadTests(unittest.TestCase):
    def test_scratchpad_layout_fits_16kib_and_host_fallback_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        code = r'''
#include "psp_scratchpad.h"
#include <assert.h>
#include <stddef.h>
#include <stdint.h>

static PspScratchpadRam s_host_sp = {};
PspScratchpadRam* g_psp_scratchpad_ptr = &s_host_sp;
int g_psp_scratchpad_enabled = 0;

void psp_scratchpad_configure(int enable)
{
    (void)enable;
    g_psp_scratchpad_ptr = &s_host_sp;
    g_psp_scratchpad_enabled = 0;
}
void psp_scratchpad_shutdown(void) {}
const char* psp_scratchpad_mode(void) { return "ram-fallback"; }

int main()
{
    assert(sizeof(PspScratchpadRam) <= PSP_SCRATCHPAD_BYTES);
    assert(sizeof(PspScratchpadRam) <= 16384u);
    assert((offsetof(PspScratchpadRam, bone_mats) & 15u) == 0u);
    assert((offsetof(PspScratchpadRam, anim_scratch) & 15u) == 0u);
    assert((offsetof(PspScratchpadRam, clip_planes) & 15u) == 0u);
    assert((offsetof(PspScratchpadRam, guard_planes) & 15u) == 0u);
    assert(psp_scratchpad() == &s_host_sp);
    psp_scratchpad()->bone_mats[0][0] = 1.0f;
    psp_scratchpad()->anim_scratch[PSP_SCRATCH_ANIM_BYTES - 1] = 0x5Au;
    assert(s_host_sp.bone_mats[0][0] == 1.0f);
    assert(s_host_sp.anim_scratch[PSP_SCRATCH_ANIM_BYTES - 1] == 0x5Au);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "test_scratchpad.cpp"
            exe = Path(tmp) / "test_scratchpad"
            src.write_text(code, encoding="utf-8")
            comp = subprocess.run(
                [
                    "g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined",
                    "-I", str(ROOT / "src/port/include"),
                    str(src), "-o", str(exe),
                ],
                capture_output=True, text=True,
            )
            self.assertEqual(comp.returncode, 0, msg=comp.stderr + comp.stdout)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, msg=run.stderr + run.stdout)


if __name__ == "__main__":
    unittest.main()
