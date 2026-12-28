"""ASan/UBSan unit tests for SM01 safe render/anim optimizations and PSP stick sneak curve."""
from __future__ import annotations

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class Sm01OptsTests(unittest.TestCase):
    def test_anim_fast_ambient_pose_and_stick_curve_asan(self) -> None:
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")

        code = r'''
#include "psp_anim_fast.h"
#include "psp_ambient_pose.h"
#include "psp_stick_curve.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static int g_allocs = 0;
static void* test_alloc(size_t n) { ++g_allocs; return malloc(n); }
static void test_free(void* p) { if (p) { --g_allocs; free(p); } }

static void ref_quat_nlerp(float& ox, float& oy, float& oz, float& os,
                           float ax, float ay, float az, float as,
                           float bx, float by, float bz, float bs, float t) {
    float dot = ax*bx + ay*by + az*bz + as*bs;
    float sign = (dot < 0.0f) ? -1.0f : 1.0f;
    float omt = 1.0f - t;
    float x = omt*ax + t*sign*bx;
    float y = omt*ay + t*sign*by;
    float z = omt*az + t*sign*bz;
    float s = omt*as + t*sign*bs;
    float len2 = x*x + y*y + z*z + s*s;
    if (len2 > 1e-12f) {
        float inv = 1.0f / sqrtf(len2);
        ox = x*inv; oy = y*inv; oz = z*inv; os = s*inv;
    } else { ox = 0; oy = 0; oz = 0; os = 1; }
}

int main() {
    // 1. psp_fast_inv_sqrt accuracy across wide positive range.
    const float xs[] = { 1e-8f, 1e-6f, 0.001f, 0.25f, 0.9999f, 1.0f, 3.7f, 100.0f, 1e5f, 1e8f };
    for (size_t i = 0; i < sizeof(xs) / sizeof(xs[0]); ++i) {
        float got = psp_fast_inv_sqrt(xs[i]);
        float ref = 1.0f / sqrtf(xs[i]);
        float rel = fabsf(got - ref) / ref;
        assert(rel < 6e-6f);
    }
    assert(psp_fast_inv_sqrt(0.0f) == 0.0f);

    // 2. psp_quat_nlerp_fast matches reference including opposite-hemisphere flip.
    for (int i = 0; i <= 20; ++i) {
        float t = (float)i / 20.0f;
        float gx, gy, gz, gs, rx, ry, rz, rs;
        psp_quat_nlerp_fast(gx, gy, gz, gs, 0.1f, 0.2f, -0.3f, 0.92736f,
                            -0.4f, 0.3f, 0.2f, -0.8426f, t);
        ref_quat_nlerp(rx, ry, rz, rs, 0.1f, 0.2f, -0.3f, 0.92736f,
                       -0.4f, 0.3f, 0.2f, -0.8426f, t);
        assert(fabsf(gx - rx) < 1e-5f && fabsf(gy - ry) < 1e-5f &&
               fabsf(gz - rz) < 1e-5f && fabsf(gs - rs) < 1e-5f);
    }

    // 3. psp_rwmat_mul_affine_scalar matches row-vector affine transform and clears w pads.
    float a[16] = { 1,0,0,99, 0,0,1,99, 0,-1,0,99, 2,3,4,99 };
    float b[16] = { 0,1,0,88, -1,0,0,88, 0,0,1,88, 10,20,30,88 };
    float out[16];
    psp_rwmat_mul_affine_scalar(out, a, b);
    // Point (0,0,0) -> a -> (2,3,4) -> b -> (-3+10, 2+20, 4+30) = (7, 22, 34).
    assert(fabsf(out[12] - 7.0f) < 1e-5f && fabsf(out[13] - 22.0f) < 1e-5f &&
           fabsf(out[14] - 34.0f) < 1e-5f);
    assert(out[3] == 0.0f && out[7] == 0.0f && out[11] == 0.0f && out[15] == 0.0f);

    // 4. PspAmbientPoseCache lifecycle + exact PSK1 v4 baking math (w/128, pos*16/32768).
    PspAmbientPoseCache cache;
    cache.init_zero();
    uint16_t indices[3] = { 0, 1, 2 };
    int arch = cache.find_or_register((void*)0x1000, (void*)0x2000, 4.0f, 3, 3, 2, 1, 0, indices, test_alloc);
    assert(arch == 0 && g_allocs == 1);
    assert(cache.find_or_register((void*)0x1000, (void*)0x2000, 4.0f, 3, 3, 2, 1, 0, indices, test_alloc) == 0);
    assert(g_allocs == 1);
    int ph = psp_ambient_pose_phase_idx(2.0f, 4.0f);
    assert(ph == 24);
    cache.bind_pending((void*)0x3000, (void*)0x1000, 77u, arch, ph);
    const PspAmbientPendingEntry* pe = cache.lookup_pending((void*)0x3000, (void*)0x1000, 77u);
    assert(pe != NULL && pe->arch_idx == 0 && pe->phase_idx == 24);
    assert(cache.lookup_pending((void*)0x3000, (void*)0x1000, 78u) == NULL);

    // Bake 1 vertex blended 50/50 between two translated bone matrices.
    PspSkinHwBatch batch;
    memset(&batch, 0, sizeof(batch));
    batch.bone_count = 2;
    batch.bones[0] = 0;
    batch.bones[1] = 1;
    batch.vertex_count = 1;
    batch.count = 3;
    const uint32_t stride = psp_skin_q16_stride(2); // 14 bytes
    uint8_t vbuf[32];
    memset(vbuf, 0, sizeof(vbuf));
    vbuf[0] = 64; vbuf[1] = 64; // 0.5 + 0.5
    uint16_t uv[2] = { 1024, 2048 };
    uint16_t col = 0xFFFFu;
    int16_t pos[3] = { 2048, -4096, 0 }; // (1.0, -2.0, 0.0) in local units
    memcpy(vbuf + psp_skin_q16_uv_off(2), uv, 4);
    memcpy(vbuf + psp_skin_q16_col_off(2), &col, 2);
    memcpy(vbuf + psp_skin_q16_pos_off(2), pos, 6);
    float bms[32] = {
        1,0,0,0, 0,1,0,0, 0,0,1,0, 10,0,0,1,
        1,0,0,0, 0,1,0,0, 0,0,1,0, 20,6,0,1
    };
    PspAmbientPoseVert20 dst;
    psp_ambient_pose_bake_q16_batch(&dst, vbuf, batch, bms, 2);
    // Expected: (1+10)*0.5 + (1+20)*0.5 = 16.0, (-2+0)*0.5 + (-2+6)*0.5 = 1.0, 0.0.
    assert(fabsf(dst.x - 16.0f) < 1e-4f && fabsf(dst.y - 1.0f) < 1e-4f && fabsf(dst.z) < 1e-4f);
    assert(dst.u == 1024 && dst.v == 2048 && dst.col5551 == 0xFFFFu && stride == 14u);
    cache.release_all(test_free);
    assert(g_allocs == 0);

    // 5. psp_apply_stick_curve: exact deadzone, exact max, angle preservation, monotonic sneak zone.
    float ox = 0.0f, oy = 0.0f;
    psp_apply_stick_curve(20.0f, -32.0f, PSP_STICK_SOFT, false, &ox, &oy);
    assert(ox == 20.0f && oy == -32.0f);
    psp_apply_stick_curve(110.0f, -80.0f, PSP_STICK_SOFT, false, &ox, &oy);
    assert(ox == 110.0f && oy == -80.0f);
    psp_apply_stick_curve(0.0f, -71.0f, PSP_STICK_LINEAR, false, &ox, &oy);
    assert(oy == -71.0f);
    psp_apply_stick_curve(0.0f, -71.0f, PSP_STICK_SOFT, true, &ox, &oy);
    assert(oy == -71.0f);
    float prev_r = 32.0f;
    for (int r = 33; r <= 110; ++r) {
        psp_apply_stick_curve(0.0f, -(float)r, PSP_STICK_SOFT, false, &ox, &oy);
        float out_r = -oy;
        assert(out_r > prev_r && out_r <= (float)r + 1e-4f);
        prev_r = out_r;
    }
    // Diagonal preserves exact angle atan2(x, y).
    psp_apply_stick_curve(40.0f, -80.0f, PSP_STICK_SOFT, false, &ox, &oy);
    assert(fabsf(atan2f(ox, oy) - atan2f(40.0f, -80.0f)) < 1e-5f);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "t.cpp"
            exe = Path(tmp) / "t"
            src.write_text(code, encoding="utf-8")
            res = subprocess.run(
                [
                    "g++", "-std=c++98", "-O2", "-Wall", "-Wextra",
                    "-fsanitize=address,undefined",
                    "-I", str(ROOT / "src/port/include"),
                    str(src), "-o", str(exe),
                ],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            res = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr)

    def test_no_banned_logic_hacks_regression(self) -> None:
        bp = (ROOT / "tools/build_port.py").read_text(encoding="utf-8")
        rw = (ROOT / "src/port/rw/rw_gu.cpp").read_text(encoding="utf-8")
        qm = (ROOT / "src/port/rw/psp_quick_menu_gu.cpp").read_text(encoding="utf-8")
        self.assertNotIn("psp_robot_col_freq", bp)
        self.assertIn("psp_grav_substep", bp)
        self.assertNotIn("num_updates <= 4", bp)
        self.assertNotIn("TEMP_DIAG", bp)
        self.assertIn("psp_ambient_pose_ensure_bones", bp)
        self.assertIn("psp_ambient_pose_ensure_bones", rw)
        self.assertGreaterEqual(bp.count("psp_ambient_pose_try_render("), 2)
        self.assertIn("ent->animTime > dt", bp)
        self.assertIn("UI_VBUF_BYTES = 28672", qm)
        pc_start = rw.index("psp_gu_pause_cache_try_blit(")
        pc_end = rw.index("Immediate Mode 2D", pc_start)
        self.assertNotIn("|| !s_screen_draw_buffer", rw[pc_start:pc_end])
        self.assertNotIn("if (!s_screen_draw_buffer)", rw[pc_start:pc_end])
        self.assertIn("s_rtt_raster != NULL", rw[pc_start:pc_end])


if __name__ == "__main__":
    unittest.main()
