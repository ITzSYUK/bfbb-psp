import math
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import ps2_geometry as pg  # noqa: E402
import convert_hip_psp as chp  # noqa: E402


class TestB3GroupAOpts(unittest.TestCase):
    def test_ptank_fast_header_asan_ubsan(self):
        hdr = ROOT / "src" / "port" / "include" / "psp_ptank_fast.h"
        self.assertTrue(hdr.is_file())
        cpp_src = r'''
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include "psp_ptank_fast.h"

struct TestPlane { float x, y, z, d; };

static void make_frustum(TestPlane clip[6], TestPlane guard[6]) {
    // Simple view box: z in [1, 100], |x| <= z, |y| <= z; guardband strictly tighter (0.5x).
    clip[0] = { 0.0f,  0.0f,  1.0f, -1.0f};   // near: z >= 1
    clip[1] = { 0.0f,  0.0f, -1.0f, 100.0f};  // far:  z <= 100
    clip[2] = { 1.0f,  0.0f,  1.0f,  0.0f};   // left
    clip[3] = {-1.0f,  0.0f,  1.0f,  0.0f};   // right
    clip[4] = { 0.0f,  1.0f,  1.0f,  0.0f};   // bottom
    clip[5] = { 0.0f, -1.0f,  1.0f,  0.0f};   // top

    guard[0] = { 0.0f,  0.0f,  1.0f, -2.0f};  // near guard: z >= 2
    guard[1] = { 0.0f,  0.0f, -1.0f, 50.0f};  // far guard: MUST be ignored (GE clips far Z)
    guard[2] = { 1.0f,  0.0f,  0.5f,  0.0f};
    guard[3] = {-1.0f,  0.0f,  0.5f,  0.0f};
    guard[4] = { 0.0f,  1.0f,  0.5f,  0.0f};
    guard[5] = { 0.0f, -1.0f,  0.5f,  0.0f};
}

int main() {
    TestPlane clip[6], guard[6];
    make_frustum(clip, guard);

    // Strictly behind near plane
    assert(psp_ptank_classify_sphere_5plus1(clip, guard, 0.0f, 0.0f, 0.0f, 0.5f) == -1);
    // Strictly beyond far plane
    assert(psp_ptank_classify_sphere_5plus1(clip, guard, 0.0f, 0.0f, 105.0f, 1.0f) == -1);
    // Strictly outside left/right/top/bottom
    assert(psp_ptank_classify_sphere_5plus1(clip, guard, -20.0f, 0.0f, 10.0f, 1.0f) == -1);
    assert(psp_ptank_classify_sphere_5plus1(clip, guard,  20.0f, 0.0f, 10.0f, 1.0f) == -1);
    assert(psp_ptank_classify_sphere_5plus1(clip, guard, 0.0f, -20.0f, 10.0f, 1.0f) == -1);
    assert(psp_ptank_classify_sphere_5plus1(clip, guard, 0.0f,  20.0f, 10.0f, 1.0f) == -1);

    // Straddling near guardband (z=1.5, r=1.0 -> z-r=0.5 < 2.0, visible but needs clip)
    assert(psp_ptank_classify_sphere_5plus1(clip, guard, 0.0f, 0.0f, 1.5f, 1.0f) == 0);
    // Straddling side guardband (x=6.0, z=10.0 -> -6+5 < 0.5, visible inside clip [-10,10])
    assert(psp_ptank_classify_sphere_5plus1(clip, guard, 6.0f, 0.0f, 10.0f, 0.5f) == 0);

    // Fully inside guardband (even past guard[1]=50 because far Z plane index 1 is ignored!)
    assert(psp_ptank_classify_sphere_5plus1(clip, guard, 0.0f, 0.0f, 10.0f, 0.5f) == 1);
    assert(psp_ptank_classify_sphere_5plus1(clip, guard, 0.0f, 0.0f, 80.0f, 0.5f) == 1);

    // Radius helpers and RGBA packing
    assert(fabsf(psp_ptank_quad_radius(2.0f, 1.0f) - 2.84f) < 1e-4f);
    assert(fabsf(psp_ptank_guard_radius(1.0f, 2.0f, -0.5f, 0.25f) - (2.84f + 0.75f)) < 1e-4f);
    assert(psp_ptank_pack_rgba(0x11, 0x22, 0x33, 0x44) == 0x44332211u);
    printf("ptank_fast_ok\n");
    return 0;
}
'''
        compiler = None
        for cand in ("g++", "clang++"):
            if subprocess.run(["which", cand], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
                compiler = cand
                break
        if compiler is None:
            self.skipTest("No host C++ compiler available")
        with tempfile.TemporaryDirectory() as td:
            src_p = Path(td) / "test_ptank.cpp"
            bin_p = Path(td) / "test_ptank"
            src_p.write_text(cpp_src, encoding="utf-8")
            cmd = [
                compiler, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                f"-I{hdr.parent}",
                str(src_p), "-o", str(bin_p), "-lm",
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, msg=f"compile failed:\n{res.stdout}\n{res.stderr}")
            run_res = subprocess.run([str(bin_p)], capture_output=True, text=True)
            self.assertEqual(run_res.returncode, 0, msg=f"run failed:\n{run_res.stdout}\n{run_res.stderr}")
            self.assertIn("ptank_fast_ok", run_res.stdout)

    def test_build_port_par_and_cmd_patches(self):
        bp = (ROOT / "tools" / "build_port.py").read_text(encoding="utf-8")
        # xParSys.cpp fast sphere test + zero-alpha/size skip + pivot hoist
        self.assertIn("psp_gu_sphere_visible(p->m_pos.x, p->m_pos.y, p->m_pos.z, p->m_size)", bp)
        self.assertIn("p->m_size <= 0.0f || p->m_c[3] == 0", bp)
        self.assertIn("if (pivot & 0x78u)", bp)
        # xParCmd.cpp O(1) lookup
        self.assertIn("if (parType < XPARCMD_TYPE_COUNT && sCmdInfo[parType].type == parType)", bp)
        # xParGroup.cpp skip zero-velocity RGBA clamps
        self.assertIn("if (i->m_cvel[0] != 0.0f) i->m_c[0] = i->m_cfl[0] = clamp(", bp)

    def test_rw_gu_ptank_fast_path_present(self):
        rw = (ROOT / "src" / "port" / "rw" / "rw_gu.cpp").read_text(encoding="utf-8")
        self.assertIn('#include "psp_ptank_fast.h"', rw)
        self.assertIn("psp_ptank_classify_sphere_5plus1", rw)
        self.assertIn("kFastBatchQuads = 256", rw)
        self.assertNotIn("ptank_sphere_visible_inline(", rw)
        self.assertNotIn("ptank_sphere_inside_guard(", rw)

    def test_psk1_v3_fallback_stats_and_skip_dec_protection(self):
        self.assertIn("psk1_v3_fallback_blobs", pg.GEOMETRY_STATS)
        src = (ROOT / "tools" / "convert_hip_psp.py").read_text(encoding="utf-8")
        for protected in (
            "boss_sb",
            "plankton_boss",
            "b303_brain",
            "b303_legs",
            "b303_snot",
            "duplicatotron3000",
            "water_trampoline",
            "b301_lod",
            "newscaster",
            "lassoguide",
        ):
            self.assertIn(f'"{protected}"', src)

        # Verify fallback_skin_w8 defaults to False (existing contract preserved) and builds PSK1 v3
        # when enabled for a prelit / out-of-range skinned geometry.
        ident = struct.pack("<16f", 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1)
        kw = dict(
            num_bones=2,
            inv_matrices=ident * 2,
            verts=[(0.0, 20.0, 0.0), (1.0, 20.0, 0.0), (0.0, 21.0, 0.0)],
            uvs=[(0.1, 0.1), (0.9, 0.1), (0.1, 0.9)],
            colors=[(128, 192, 255, 255)] * 3,
            normals=[(0.0, 1.0, 0.0)] * 3,
            geom_flags=0x2F,
            has_prelit=True,
            has_normals=True,
            vert_indices=[(0, 1, 0, 0)] * 3,
            vert_weights=[(0.75, 0.25, 0.0, 0.0)] * 3,
            all_tris=[(0, 1, 2, 0)],
            mat_alphas=[255],
            version=0x1003FFFF,
            skin_strips=False,
        )
        st = dict.fromkeys(pg.GEOMETRY_STATS, 0)
        self.assertIsNone(pg._build_psp_baked_skin_chunk(**kw, skin_q16=True, stats_out=st))
        self.assertEqual(st["psk1_v4_fallback_skipped"], 1)
        v3_chunk = pg._build_psp_baked_skin_chunk(**kw, compact=False, skin_w8=True, skin_q16=False, stats_out=st)
        self.assertIsNotNone(v3_chunk)
        magic, ver = struct.unpack_from("<4sI", v3_chunk, 12)
        self.assertEqual(magic, b"PSK1")
        self.assertEqual(ver, pg.PSP_BAKED_SKIN_VERSION_W8)
        self.assertTrue(hasattr(chp, "convert_hip_bytes"))


if __name__ == "__main__":
    unittest.main()
