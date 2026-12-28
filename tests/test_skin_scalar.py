"""Verify scalar bone matrix multiplication and skinning transforms under ASan/UBSan."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class SkinScalarTests(unittest.TestCase):
    def test_scalar_bone_matrix_and_point_transform_parity_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        code = r'''
#include "psp_skin_scalar.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>

struct Vec3 { float x, y, z; };
struct RwMat { Vec3 right; uint32_t f0; Vec3 up; uint32_t f1; Vec3 at; uint32_t f2; Vec3 pos; uint32_t f3; };
struct Vec4 { float x, y, z, w; };
struct PspMat { Vec4 x, y, z, w; };

static uint32_t rng = 0x13579BDFu;
static float frand() {
    rng = rng * 1664525u + 1013904223u;
    return ((float)(int32_t)(rng >> 8) / 8388608.0f) * 4.0f - 2.0f;
}
static RwMat rand_rw() {
    RwMat m = {};
    m.right.x = frand(); m.right.y = frand(); m.right.z = frand();
    m.up.x = frand();    m.up.y = frand();    m.up.z = frand();
    m.at.x = frand();    m.at.y = frand();    m.at.z = frand();
    m.pos.x = frand();   m.pos.y = frand();   m.pos.z = frand();
    return m;
}
static void ref_mul4(const PspMat& a, const PspMat& b, PspMat& out) {
    const float* am = &a.x.x;
    const float* bm = &b.x.x;
    float* om = &out.x.x;
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) s += am[k * 4 + row] * bm[col * 4 + k];
            om[col * 4 + row] = s;
        }
    }
}

int main() {
    for (int i = 0; i < 1000; ++i) {
        RwMat ltm = rand_rw();
        RwMat hier = rand_rw();
        RwMat inv = rand_rw();
        PspMat pl, ph, pi, tmp_ref, baked_ref, tmp_s, baked_s;
        psp_rwmat_to_psp_scalar(ltm, pl);
        psp_rwmat_to_psp_scalar(hier, ph);
        psp_rwmat_to_psp_scalar(inv, pi);

        ref_mul4(ph, pi, tmp_ref);
        ref_mul4(pl, tmp_ref, baked_ref);

        psp_mul_rw_rw_to_psp(hier, inv, tmp_s);
        psp_mul_rw_psp_to_psp(ltm, tmp_s, baked_s);

        const float* r1 = &tmp_ref.x.x;
        const float* s1 = &tmp_s.x.x;
        const float* r2 = &baked_ref.x.x;
        const float* s2 = &baked_s.x.x;
        for (int k = 0; k < 16; ++k) {
            assert(fabsf(r1[k] - s1[k]) < 1e-4f);
            assert(fabsf(r2[k] - s2[k]) < 1e-3f);
        }

        float px = frand(), py = frand(), pz = frand();
        float x1, y1, z1, x2, y2, z2, ox, oy, oz;
        psp_skin_xform_point(pi, px, py, pz, x1, y1, z1);
        psp_skin_xform_point(ph, x1, y1, z1, x2, y2, z2);
        psp_skin_xform_point(pl, x2, y2, z2, x1, y1, z1);
        psp_skin_xform_point(baked_s, px, py, pz, ox, oy, oz);
        assert(fabsf(ox - x1) < 1e-3f);
        assert(fabsf(oy - y1) < 1e-3f);
        assert(fabsf(oz - z1) < 1e-3f);
    }
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = Path(tmp) / "test.cpp"
            exe = Path(tmp) / "test"
            cpp.write_text(code)
            p = subprocess.run(
                ["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-I", str(ROOT / "src/port/include"),
                 str(cpp), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(p.returncode, 0, p.stderr)
            p = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr)

    def test_camera_relative_floating_origin_f24_precision_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        code = r'''
#include "psp_cam_rel.h"
#include "psp_skin_scalar.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

struct Vec3 { float x, y, z; };
struct RwMat { Vec3 right; uint32_t f0; Vec3 up; uint32_t f1; Vec3 at; uint32_t f2; Vec3 pos; uint32_t f3; };
struct Vec4 { float x, y, z, w; };
struct PspMat { Vec4 x, y, z, w; };
struct Vert { float u, v; uint32_t color; float x, y, z; };

static float f24(float x) {
    uint32_t u = 0;
    memcpy(&u, &x, 4);
    u &= 0xFFFFFF00u;
    float out = 0.0f;
    memcpy(&out, &u, 4);
    return out;
}

int main() {
    // Reproduce JF01 Squidward / HB01 Plankton world coordinates (~90-150m from origin)
    Vec3 cam = { 28.97f, 3.01f, 90.62f };
    RwMat model = {};
    model.right.x = 1.0f; model.up.y = 1.0f; model.at.z = 1.0f;
    model.pos.x = 28.97f; model.pos.y = 3.01f; model.pos.z = 91.22f;

    PspMat rel_m;
    psp_rwmat_to_cam_rel(model, cam, rel_m);
    assert(fabsf(rel_m.w.x) < 1e-5f);
    assert(fabsf(rel_m.w.y) < 1e-5f);
    assert(fabsf(rel_m.w.z - 0.60f) < 1e-5f);

    // Two layers separated by 2.0 mm (eyelid vs eyeball)
    float z_front_local = 0.000f;
    float z_back_local  = 0.002f;

    // World-space GE 24-bit float loses the 2mm gap at 91m
    float w_front = f24(f24(model.pos.z) + f24(z_front_local));
    float w_back  = f24(f24(model.pos.z) + f24(z_back_local));
    float eye_world_gap = f24(w_back - f24(cam.z)) - f24(w_front - f24(cam.z));

    // Camera-relative GE 24-bit float preserves the 2mm gap to <0.05 mm
    float r_front = f24(f24(rel_m.w.z) + f24(z_front_local));
    float r_back  = f24(f24(rel_m.w.z) + f24(z_back_local));
    float eye_rel_gap = r_back - r_front;
    assert(fabsf(eye_rel_gap - 0.002f) < 0.0001f);
    assert(fabsf(eye_world_gap - 0.002f) > fabsf(eye_rel_gap - 0.002f));

    // Verify vertex shift and copy helpers
    Vert src[2] = {
        { 0.1f, 0.2f, 0x11223344u, 28.97f, 3.01f, 91.220f },
        { 0.3f, 0.4f, 0x55667788u, 28.97f, 3.01f, 91.222f }
    };
    Vert dst[2];
    psp_copy_verts_cam_rel(dst, src, 2, cam);
    assert(dst[0].color == 0x11223344u && dst[1].color == 0x55667788u);
    assert(fabsf(dst[0].z - 0.600f) < 1e-5f);
    assert(fabsf(dst[1].z - 0.602f) < 1e-5f);

    psp_shift_verts_cam_rel(src, 2, cam);
    assert(fabsf(src[0].x - dst[0].x) < 1e-6f && fabsf(src[1].z - dst[1].z) < 1e-6f);

    PspMat wm;
    psp_make_world_origin_mat(cam, wm);
    assert(fabsf(wm.w.x + cam.x) < 1e-5f && fabsf(wm.w.y + cam.y) < 1e-5f && fabsf(wm.w.z + cam.z) < 1e-5f);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = Path(tmp) / "test_cam_rel.cpp"
            exe = Path(tmp) / "test_cam_rel"
            cpp.write_text(code)
            p = subprocess.run(
                ["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-I", str(ROOT / "src/port/include"),
                 str(cpp), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(p.returncode, 0, p.stderr)
            p = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr)

    def test_static_world_clip_batch_matches_hw_run_world_model(self):
        src = (ROOT / "src/port/rw/rw_gu.cpp").read_text(encoding="utf-8")
        m = re.search(
            r"(?:inline|static) void flush_static_clip_batch\([^)]*\)\s*\{.*?\n\}",
            src,
            re.S,
        )
        self.assertIsNotNone(m, "flush_static_clip_batch not found")
        body = m.group(0)
        self.assertIn("if (identity)", body)
        self.assertIn("ensure_static_world_model(world_anchor);", body)
        self.assertNotIn("psp_shift_verts_cam_rel(", body)
        self.assertIn("ensure_cam_origin_model();", body)
        self.assertIn("const float mpx_rel = mpx - s_cam_pos.x;", src)
        self.assertIn("psp_copy_verts_cam_rel(dst + emitted, clipped_local, ov, s_cam_pos);", src)
        # Ensure all call sites pass identity
        self.assertNotIn("flush_static_clip_batch(clip_batch_start, clip_batch_verts, model_loaded)", src)
        self.assertIn("flush_static_clip_batch(clip_batch_start, clip_batch_verts, identity, model_loaded, world_anchor)", src)


if __name__ == "__main__":
    unittest.main()
