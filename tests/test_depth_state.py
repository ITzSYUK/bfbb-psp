"""Verify PSP GU depth mode mapping for ZTEST=0 + ZWRITE=1 (Newsfish / OOBFade)."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class DepthStateTests(unittest.TestCase):
    def test_depth_state_modes_and_transitions_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        gu = (ROOT / "src/port/rw/rw_gu.cpp").read_text(encoding="utf-8")
        self.assertIn('#include "psp_depth_state.h"', gu)
        self.assertIn("GU_ALWAYS", gu)
        self.assertIn("apply_gu_depth_state();", gu)

        code = r'''
#include <assert.h>
#include "psp_depth_state.h"

int main() {
    // 1. Both off (HUD/Font/SkyBack): GU_DEPTH_TEST off, write masked.
    int off = psp_gu_depth_mode(false, false);
    assert(off == PSP_GU_DEPTH_OFF);
    assert(!psp_gu_depth_needs_test(off));
    assert(!psp_gu_depth_uses_always(off));
    assert(psp_gu_depth_mask_disable_write(off));

    // 2. Test only (Particles/Lightning/Shadows): GU_DEPTH_TEST on, GEQUAL, write masked.
    int test_only = psp_gu_depth_mode(true, false);
    assert(test_only == PSP_GU_DEPTH_TEST_ONLY);
    assert(psp_gu_depth_needs_test(test_only));
    assert(!psp_gu_depth_uses_always(test_only));
    assert(psp_gu_depth_mask_disable_write(test_only));

    // 3. ZTEST=0 + ZWRITE=1 (SDRS_Newsfish, SDRS_OOBFade):
    //    GU_DEPTH_TEST MUST stay on with GU_ALWAYS so PSP GE writes depth!
    int write_always = psp_gu_depth_mode(false, true);
    assert(write_always == PSP_GU_DEPTH_WRITE_ALWAYS);
    assert(psp_gu_depth_needs_test(write_always));
    assert(psp_gu_depth_uses_always(write_always));
    assert(!psp_gu_depth_mask_disable_write(write_always));

    // 4. Normal 3D opaque (SDRS_OpaqueModels, SDRS_Environment):
    //    GU_DEPTH_TEST on, GEQUAL, write enabled.
    int test_write = psp_gu_depth_mode(true, true);
    assert(test_write == PSP_GU_DEPTH_TEST_WRITE);
    assert(psp_gu_depth_needs_test(test_write));
    assert(!psp_gu_depth_uses_always(test_write));
    assert(!psp_gu_depth_mask_disable_write(test_write));

    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "depth_state.cpp"
            exe = Path(tmp) / "depth_state"
            src.write_text(code, encoding="utf-8")
            inc = str(ROOT / "src/port/include")
            res = subprocess.run(
                ["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", f"-I{inc}", str(src), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
