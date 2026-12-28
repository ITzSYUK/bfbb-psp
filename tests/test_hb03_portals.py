"""Unit tests for HB03 Squidward house two-porthole portal culling and occluder AABB checks."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class Hb03PortalsTests(unittest.TestCase):
    def test_hb03_portals_and_occluder_aabb_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        code = r'''
#include <assert.h>
#include "psp_hb03_portals.h"
#include "psp_occluder_cull.h"

int main() {
    PspHb03Portals p = {};
    // Non-HB03 or outside room -> inactive
    assert(!p.begin("HB02", -35.0f, 2.0f, 5.0f, true, true));
    assert(!p.begin("HB03", 61.0f, 27.5f, 4.0f, true, true));
    assert(!p.begin("HB03", -35.0f, 2.0f, 5.0f, false, true));
    assert(!p.begin("HB03", -35.0f, 2.0f, 5.0f, true, false));

    // Inside Squidward's room looking toward windows
    assert(p.begin("HB03", -35.22f, 2.0f, 5.08f, true, true));
    assert(p.active);

    // Interior room geometry is NEVER occluded
    assert(!p.occludes_aabb(-32.0f, 2.5f, 7.0f, 6.0f, 3.0f, 6.0f));
    assert(!p.occludes_sphere(-30.0f, 2.0f, 9.0f, 2.0f));

    // Distant exterior HB01 street diorama (>55m away) IS occluded
    assert(p.occludes_aabb(59.0f, -7.0f, 114.0f, 41.0f, 23.0f, 27.0f));
    assert(p.occludes_sphere(60.0f, -5.0f, 110.0f, 20.0f));

    // Giant exterior ground slab under Squidward's floor (Y <= 0.15, span > 20m) behind/beside windows
    assert(p.occludes_aabb(-90.0f, -3.5f, -15.0f, 40.0f, 2.5f, 30.0f));

    // Nearby exterior sand patch directly through Porthole 1 ray (-31.45, 2.40, 10.97) stays visible!
    // Ray from (-35.22, 2.0, 5.08) through (-31.45, 2.40, 10.97): dir ~ (+0.538, +0.057, +0.841)
    // At t = 25m: point = (-21.8, 3.4, 26.1) (dist from room center ~22m < 55m)
    assert(!p.occludes_aabb(-21.8f, 3.4f, 26.1f, 2.0f, 2.0f, 2.0f));
    assert(!p.occludes_sphere(-21.8f, 3.4f, 26.1f, 2.0f));

    // Nearby exterior object behind solid left wall (outside both window pyramids) IS occluded!
    assert(p.occludes_aabb(-55.0f, 2.0f, 5.0f, 3.0f, 3.0f, 3.0f));
    assert(p.occludes_sphere(-55.0f, 2.0f, 5.0f, 3.0f));

    // Camera right up against porthole -> conservatively disables portal culling
    assert(!p.begin("HB03", -31.4f, 2.4f, 10.5f, true, true));

    // Verify PspOccluderCull::aabb_visible matches tight AABB behind wall
    const PspOccluderQuad wall = { -5.0f, 10.0f, 5.0f, 10.0f, 0.0f, 10.0f };
    PspOccluderCull occ = { true, 0, {} };
    assert(occ.begin_with_quads(&wall, 1, 0.0f, 5.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.35f, true, true, false, false) == 1);
    assert(!occ.aabb_visible(0.0f, 5.0f, 20.0f, 3.0f, 2.0f, 2.0f));
    assert(occ.aabb_visible(0.0f, 5.0f, 20.0f, 12.0f, 2.0f, 2.0f)); // protrudes left/right -> visible
    assert(occ.aabb_visible(0.0f, 5.0f, 5.0f, 2.0f, 2.0f, 2.0f));   // in front -> visible
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "hb03_portals.cpp"
            exe = Path(tmp) / "hb03_portals"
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
