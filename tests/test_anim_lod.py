"""Verify off-screen and distant skeletal xModelEval deferral + lazy safety eval."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class AnimLodTests(unittest.TestCase):
    def test_anim_lod_offscreen_defer_and_distant_throttle_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        code = r'''
#include <assert.h>
#include "psp_anim_lod.h"

struct Plane { float x, y, z, d; };

int main() {
    PspAnimLodState st;
    st.reset();
    // Inactive state never skips
    int dummy1 = 0, dummy2 = 0;
    assert(!st.should_skip_eval(&dummy1, 0, 0, -50, 1.0f, 1u));

    // Camera at origin looking +Z, FOV 90 deg, near=0.35, far=100
    Plane pl[6] = {
        {  0,  0,  1, -0.35f }, // near
        {  0,  0, -1, 100.0f }, // far
        {  1,  0,  1,   0.0f }, // left
        { -1,  0,  1,   0.0f }, // right
        {  0,  1,  1,   0.0f }, // bottom
        {  0, -1,  1,   0.0f }  // top
    };
    st.update_camera(pl, 0.0f, 0.0f, 0.0f, 10u, true);

    // 1. Nearby visible entity (z=10m): NEVER skipped
    assert(!st.should_skip_eval(&dummy1, 0.0f, 0.0f, 10.0f, 1.0f, 1u));
    assert(!st.consume_deferred(&dummy1));

    // 2. Behind camera (z=-20m): skipped AND marked for lazy eval on sudden snap
    assert(st.should_skip_eval(&dummy1, 0.0f, 0.0f, -20.0f, 1.0f, 1u));
    assert(st.consume_deferred(&dummy1));
    assert(!st.consume_deferred(&dummy1)); // consumed once

    // 3. Distant visible entity (z=25m > 18m): half-rate, NOT marked deferred
    st.update_camera(pl, 0.0f, 0.0f, 0.0f, 10u, true);
    bool s0 = st.should_skip_eval(&dummy2, 0.0f, 0.0f, 25.0f, 1.0f, 0u);
    st.update_camera(pl, 0.0f, 0.0f, 0.0f, 11u, true);
    bool s1 = st.should_skip_eval(&dummy2, 0.0f, 0.0f, 25.0f, 1.0f, 0u);
    assert(s0 != s1); // alternates every frame
    assert(!st.consume_deferred(&dummy2));

    // 4. Very distant visible entity (z=45m > 36m): 1/4 rate
    int evals = 0;
    for (uint32_t f = 0; f < 8; ++f) {
        st.update_camera(pl, 0.0f, 0.0f, 0.0f, f, true);
        if (!st.should_skip_eval(&dummy2, 0.0f, 0.0f, 45.0f, 1.0f, 3u)) ++evals;
    }
    assert(evals == 2);

    // 5. Distinct return modes: 0=eval, 1=distant throttle, 2=offscreen deferred + child mark_deferred
    int dummy3 = 0;
    st.update_camera(pl, 0.0f, 0.0f, 0.0f, 10u, true);
    assert(st.should_skip_eval_mode(&dummy1, 0.0f, 0.0f, 10.0f, 1.0f, 1u) == 0);
    assert(st.should_skip_eval_mode(&dummy1, 0.0f, 0.0f, -20.0f, 1.0f, 1u) == 2);
    st.mark_deferred(&dummy3); // child Next model marked deferred alongside off-screen parent
    assert(st.consume_deferred(&dummy1));
    assert(st.consume_deferred(&dummy3));
    assert(!st.consume_deferred(&dummy3));
    st.update_camera(pl, 0.0f, 0.0f, 0.0f, 11u, true);
    assert(st.should_skip_eval_mode(&dummy2, 0.0f, 0.0f, 25.0f, 1.0f, 0u) == 1);
    assert(!st.consume_deferred(&dummy2));

    // 6. Epoch reset clears stale deferred, skipped-hier, and throttled-hier entries
    assert(st.should_skip_eval(&dummy1, 0.0f, 0.0f, -20.0f, 1.0f, 1u));
    st.mark_skipped_hier(&dummy2);
    st.mark_throttled_hier(&dummy3);
    assert(st.was_hier_skipped(&dummy2));
    assert(st.was_hier_throttled(&dummy3));
    assert(!st.was_hier_skipped(&dummy1));
    st.end_frame();
    assert(!st.consume_deferred(&dummy1));
    assert(!st.was_hier_skipped(&dummy2));
    assert(!st.was_hier_throttled(&dummy3));

    // 7. Crowd mode (>=12 skinned models): nearby <=10m stays 1:1, 10..22m alternates 1/2
    //    and flags last_eval_throttled for bone LRU priming, >22m runs 1/4, bosses stay 1:1.
    st.update_camera(pl, 0.0f, 0.0f, 0.0f, 10u, true, true);
    assert(st.should_skip_eval_mode(&dummy1, 0.0f, 0.0f, 9.0f, 1.0f, 1u) == 0);
    assert(!st.last_eval_throttled);
    int c0 = st.should_skip_eval_mode(&dummy2, 0.0f, 0.0f, 14.0f, 1.0f, 0u);
    assert(st.last_eval_throttled);
    st.update_camera(pl, 0.0f, 0.0f, 0.0f, 11u, true, true);
    int c1 = st.should_skip_eval_mode(&dummy2, 0.0f, 0.0f, 14.0f, 1.0f, 0u);
    assert(st.last_eval_throttled);
    assert((c0 == 0 && c1 == 1) || (c0 == 1 && c1 == 0));
    int crowd_far_evals = 0;
    for (uint32_t f = 0; f < 8; ++f) {
        st.update_camera(pl, 0.0f, 0.0f, 0.0f, f, true, true);
        if (st.should_skip_eval_mode(&dummy2, 0.0f, 0.0f, 26.0f, 1.0f, 2u) == 0) ++crowd_far_evals;
    }
    assert(crowd_far_evals == 2);
    assert(st.should_skip_eval_mode(&dummy1, 0.0f, 0.0f, 26.0f, 5.5f, 1u) == 0); // boss exempt
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "anim_lod.cpp"
            exe = Path(tmp) / "anim_lod"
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
