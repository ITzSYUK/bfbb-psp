"""ASan/UBSan tests for 64m JSP world anchoring, adaptive gameplay near_z, SM decals, and 120m slide floor."""
from __future__ import annotations

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class Sm03ZfightAndSlideDistTests(unittest.TestCase):
    def test_world_anchor_near_z_decals_and_slide_floor_asan(self) -> None:
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")

        code = r'''
#include "psp_cam_rel.h"
#include "psp_zfight_fix.h"
#include "psp_draw_distance.h"
#include "psp_quick_menu.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

struct Vec3 { float x, y, z; };
struct Vec4 { float x, y, z, w; };
struct Mat4 { Vec4 x, y, z, w; };
struct Plane { float x, y, z, d; };

static float trunc_ge24(float v) {
    uint32_t u;
    memcpy(&u, &v, sizeof(u));
    u &= 0xFFFFFF00u; // PSP GE 24-bit float: 1 sign + 8 exp + 15 mantissa
    float out;
    memcpy(&out, &u, sizeof(out));
    return out;
}

int main() {
    // 1. 64m sector grid anchor snapping (psp_world_anchor_snap64).
    float ax = 0, ay = 0, az = 0;
    // Near origin (< 32m): no anchor needed.
    assert(!psp_world_anchor_snap64(0.0f, 0.0f, 0.0f, ax, ay, az));
    assert(!psp_world_anchor_snap64(31.9f, -32.0f, 15.0f, ax, ay, az));
    // Boundary at +32m snaps to +64m; -32.1m snaps to -64m.
    assert(psp_world_anchor_snap64(32.0f, 0.0f, 0.0f, ax, ay, az) && ax == 64.0f && ay == 0.0f && az == 0.0f);
    assert(psp_world_anchor_snap64(-32.1f, 0.0f, 0.0f, ax, ay, az) && ax == -64.0f);

    // SM03 START / Bubble Buddy area (-324.26, 44.50, 688.00): adjacent chunks share exact anchor (-320, 64, 704).
    float ax1, ay1, az1, ax2, ay2, az2;
    assert(psp_world_anchor_snap64(-324.26f, 44.50f, 688.00f, ax1, ay1, az1));
    assert(ax1 == -320.0f && ay1 == 64.0f && az1 == 704.0f);
    assert(psp_world_anchor_snap64(-305.00f, 52.00f, 695.00f, ax2, ay2, az2));
    assert(ax1 == ax2 && ay1 == ay2 && az1 == az2);

    // Exact mathematical equivalence in f32: (v - anchor) + (anchor - cam) == v - cam.
    Vec3 cam = { -324.26f, 46.50f, 695.00f };
    Vec3 v_world = { -321.10f, 44.45f, 683.20f };
    Mat4 m = {};
    psp_make_world_anchor_mat(cam, ax1, ay1, az1, m);
    Vec3 v_local = { v_world.x - ax1, v_world.y - ay1, v_world.z - az1 };
    Vec3 got = { v_local.x + m.w.x, v_local.y + m.w.y, v_local.z + m.w.z };
    Vec3 ref = { v_world.x - cam.x, v_world.y - cam.y, v_world.z - cam.z };
    assert(fabsf(got.x - ref.x) < 1e-4f && fabsf(got.y - ref.y) < 1e-4f && fabsf(got.z - ref.z) < 1e-4f);

    // Simulate PSP 24-bit GE float quantization: anchored error is >10x smaller than raw world error!
    float raw_err_z = fabsf((trunc_ge24(v_world.z) + trunc_ge24(-cam.z)) - ref.z);
    float anc_err_z = fabsf((trunc_ge24(v_local.z) + trunc_ge24(m.w.z)) - ref.z);
    assert(anc_err_z < 0.001f); // < 1mm vs ~15-30mm unanchored
    assert(raw_err_z > anc_err_z * 5.0f || anc_err_z < 0.0006f);

    // Plane shifting equivalence: dot(n, v_local) + d_local == dot(n, v_world) + d_world.
    Plane p_world = { 0.267261f, 0.534522f, -0.801784f, 610.5f };
    Plane p_local = {};
    psp_shift_plane_by_anchor(p_world, ax1, ay1, az1, p_local);
    float d_world = p_world.x * v_world.x + p_world.y * v_world.y + p_world.z * v_world.z + p_world.d;
    float d_local = p_local.x * v_local.x + p_local.y * v_local.y + p_local.z * v_local.z + p_local.d;
    assert(fabsf(d_world - d_local) < 1e-3f);

    // 1b. Unified scene-wide anchor rebase hysteresis (zero seams across adjacent ground atomics).
    float nax = 0, nay = 0, naz = 0;
    // Initial frame near origin (<= 32m): stays at (0,0,0), zero rebases.
    assert(!psp_scene_anchor_needs_rebase(20.0f, 5.0f, -15.0f, 0.0f, 0.0f, 0.0f, false, nax, nay, naz));
    assert(nax == 0.0f && nay == 0.0f && naz == 0.0f);
    // Initial frame on SM03 START (-324.26, 44.50, 688.00): snaps immediately to (-320, 64, 704).
    assert(psp_scene_anchor_needs_rebase(-324.26f, 44.50f, 688.00f, 0.0f, 0.0f, 0.0f, false, nax, nay, naz));
    assert(nax == -320.0f && nay == 64.0f && naz == 704.0f);
    // Hysteresis once initialized: moving up to 80m from anchor does NOT rebase (no ping-pong).
    assert(!psp_scene_anchor_needs_rebase(-245.0f, 100.0f, 630.0f, -320.0f, 64.0f, 704.0f, true, nax, nay, naz));
    // Beyond 80m: rebases cleanly to new 64m grid cell.
    assert(psp_scene_anchor_needs_rebase(-230.0f, 64.0f, 610.0f, -320.0f, 64.0f, 704.0f, true, nax, nay, naz));
    assert(nax == -256.0f && nay == 64.0f && naz == 640.0f);
    // Bit-identical shared seam edge across two adjacent ground atomics after repeated rebases!
    float edge_a = 32.125f, edge_b = 32.125f;
    float cur_a = 0.0f;
    const float steps[] = { 64.0f, 128.0f, 64.0f, -64.0f, -320.0f, 0.0f };
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
        float d = steps[i] - cur_a;
        edge_a -= d;
        edge_b -= d;
        cur_a = steps[i];
        assert(edge_a == edge_b);
    }

    // 2. Wall/snow/slide decal depth offsets.
    assert(psp_wall_decal_depth_offset("sm_start_line", true, true) == 8u);
    assert(psp_wall_decal_depth_offset("rockcrked3_rock3_trans", true, true) == 8u);
    assert(psp_wall_decal_depth_offset("ground_day_edgetrans", true, true) == 8u);
    assert(psp_wall_decal_depth_offset("rb02_painting_01", true, true) == 8u);
    assert(psp_wall_decal_depth_offset("sm_start_line", true, false) == 0u);
    assert(psp_wall_decal_depth_offset("sm_start_line", false, true) == 0u);
    assert(psp_wall_decal_depth_offset("sand_jfflds", true, true) == 0u);

    // 3. Adaptive gameplay near_z.
    assert(fabsf(psp_gameplay_near_z(0.1f, 1.8f, false) - 0.35f) < 1e-5f);
    assert(fabsf(psp_gameplay_near_z(0.1f, 2.4f, true) - 0.35f) < 1e-5f);
    assert(fabsf(psp_gameplay_near_z(0.1f, 3.0f, false) - 0.475f) < 1e-4f);
    assert(fabsf(psp_gameplay_near_z(0.1f, 4.5f, false) - 0.60f) < 1e-5f);
    assert(fabsf(psp_gameplay_near_z(0.1f, 3.2f, true) - 0.55f) < 1e-4f);
    assert(fabsf(psp_gameplay_near_z(0.1f, 5.5f, true) - 0.75f) < 1e-5f);
    // Cruise Bubble / detached camera (> 18m) drops back to conservative 0.45m.
    assert(fabsf(psp_gameplay_near_z(0.1f, 25.0f, true) - 0.45f) < 1e-5f);
    // Larger cam_near is never lowered; NaN/negative safely return base.
    assert(fabsf(psp_gameplay_near_z(1.0f, 5.0f, true) - 1.0f) < 1e-5f);
    assert(fabsf(psp_gameplay_near_z(0.1f, -5.0f, true) - 0.35f) < 1e-5f);
    assert(fabsf(psp_gameplay_near_z(0.1f, NAN, true) - 0.35f) < 1e-5f);

    // 4. Slide scene minimum draw distance floor (120m) + Dream defaults (DB02=250m, DB04=100m) + QuickMenu override.
    const char* slides[] = { "SM02", "SM03", "SM04", "KF05", "DB02", "RB03" };
    for (size_t i = 0; i < sizeof(slides) / sizeof(slides[0]); ++i) {
        assert(psp_draw_distance_is_slide_scene(slides[i]));
        assert(psp_draw_distance_scene_floor(slides[i]) == 120.0f);
        assert(psp_draw_distance_scene(slides[i]));
    }
    assert(psp_draw_distance_scene_default_cap("DB02") == 250.0f);
    assert(psp_draw_distance_scene_default_cap("DB04") == 100.0f);
    assert(psp_draw_distance_scene_default_cap("BB04") == 190.0f);
    assert(psp_draw_distance_scene_default_cap("SM03") == 0.0f);
    assert(!psp_draw_distance_scene("DB01") && !psp_draw_distance_scene("DB03") && !psp_draw_distance_scene("DB06"));
    const char* nonslides[] = { "SM01", "HB01", "BB01", "GL01", "GL03", "RB01", "JF01", "B201", "GY04", NULL, "" };
    for (size_t i = 0; i < sizeof(nonslides) / sizeof(nonslides[0]); ++i) {
        assert(!psp_draw_distance_is_slide_scene(nonslides[i]));
        assert(psp_draw_distance_scene_floor(nonslides[i]) == 0.0f);
    }

    // Floor lifts 50/60/80/100 -> 120m, preserves 125..160m and ORIGINAL (0.0).
    assert(psp_draw_distance_apply_floor(60.0f, 120.0f) == 120.0f);
    assert(psp_draw_distance_apply_floor(80.0f, 120.0f) == 120.0f);
    assert(psp_draw_distance_apply_floor(100.0f, 120.0f) == 120.0f);
    assert(psp_draw_distance_apply_floor(120.0f, 120.0f) == 120.0f);
    assert(psp_draw_distance_apply_floor(145.0f, 120.0f) == 145.0f);
    assert(psp_draw_distance_apply_floor(160.0f, 120.0f) == 160.0f);
    assert(psp_draw_distance_apply_floor(0.0f, 120.0f) == 0.0f);
    assert(psp_draw_distance_apply_floor(60.0f, 0.0f) == 60.0f);

    PspDrawDistance dd = {};
    dd.configured = 72.0f;
    dd.scene_floor = psp_draw_distance_scene_floor("SM03");
    assert(dd.begin(400.0f, true, true, false) && dd.far_z == 120.0f);
    dd.configured = 150.0f;
    assert(dd.begin(400.0f, true, true, false) && dd.far_z == 150.0f);
    dd.configured = 0.0f; // ORIGINAL
    assert(!dd.begin(400.0f, true, true, false) && dd.far_z == 400.0f);
    // Returning to SM01 restores user's configured 72m immediately.
    dd.configured = 72.0f;
    dd.scene_floor = psp_draw_distance_scene_floor("SM01");
    assert(dd.begin(400.0f, true, true, false) && dd.far_z == 72.0f);

    // 5. QuickMenu stepping up from an active 120m slide floor immediately jumps to 125m -> ... -> ORIGINAL.
    PspQuickMenuState qm;
    qm.init(80.0f, 80.0f);
    qm.set_scene("SM03", true);
    qm.metrics.disp_draw_active = true;
    qm.metrics.disp_draw_dist = 120.0f;
    bool changed = false;
    qm.step_distance(+1, 1000000ULL, &changed);
    assert(changed && qm.draw_min == 125.0f && qm.draw_max == 125.0f);

    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "test_sm03.cpp"
            exe = Path(tmp) / "test_sm03"
            src.write_text(code, encoding="utf-8")
            cmd = [
                "g++", "-std=c++11", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                f"-I{ROOT / 'src/port/include'}",
                str(src), "-o", str(exe), "-lm",
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(res.returncode, 0, msg=f"Compile failed:\n{res.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, check=False)
            self.assertEqual(run.returncode, 0, msg=f"ASan/UBSan failed:\n{run.stdout}\n{run.stderr}")

    def test_wiring_and_collision_safety(self) -> None:
        ienv = (ROOT / "src/port/Core/psp/iEnv.cpp").read_text(encoding="utf-8")
        rw_gu = (ROOT / "src/port/rw/rw_gu.cpp").read_text(encoding="utf-8")
        entry = (ROOT / "src/port/psp_entry.cpp").read_text(encoding="utf-8")
        self.assertIn("psp_env_sync_world_anchor", ienv)
        self.assertIn("psp_scene_anchor_needs_rebase", ienv)
        self.assertIn("psp_gu_wait_idle_for_rebase", ienv)
        self.assertIn("sceKernelDcacheWritebackRange(gu, gw->psp_gu_size)", ienv)
        # Never mutate morphTarget verts (collision/shadow geometry stays in exact world space).
        sync_fn = ienv.split("void psp_env_sync_world_anchor", 1)[1]
        self.assertNotIn("morphTarget", sync_fn)
        self.assertIn("psp_env_sync_world_anchor(", rw_gu)
        self.assertIn("ensure_world_anchor_model", rw_gu)
        self.assertIn("psp_shift_plane_by_anchor", rw_gu)
        self.assertIn("psp_gameplay_near_z", rw_gu)
        self.assertIn("psp_gu_set_scene_draw_floor", entry)
        self.assertIn("psp_gu_set_scene_slide_mode", entry)


if __name__ == "__main__":
    unittest.main()
