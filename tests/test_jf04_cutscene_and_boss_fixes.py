"""Regression & C++98 ASan/UBSan tests for JF04 cutscene near_z and King Jellyfish low-FPS smoothness."""
from __future__ import annotations

from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SRC_ROOT = ROOT / "external" / "bfbb-zcanann"
sys.path.insert(0, str(ROOT / "tools"))
import build_port  # noqa: E402


class TestJf04CutsceneAndBossFixes(unittest.TestCase):
    def test_csn_near_exact_triangle_clip_and_boss_lod_asan(self) -> None:
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        code = r'''
#include <assert.h>
#include <math.h>
#include "psp_csn_near.h"
#include "psp_anim_lod.h"
#include "psp_update_lod.h"

struct Plane { float x, y, z, d; };

int main() {
    // --- 1. psp_csn_near.h: foreground grassy hill sloping across camera near plane ---
    // Camera at origin looking +Z, tan_x = 0.8, tan_y = 0.45.
    // A ground triangle spans z = -1.0 .. +2.0 at y = -0.15 (visible bottom edge hits
    // y = -tan_y * z => z = 0.15 / 0.45 = 0.3333m).
    {
        PspCsnVec3 a = { -5.0f, -0.15f, -1.0f };
        PspCsnVec3 b = {  5.0f, -0.15f, -1.0f };
        PspCsnVec3 c = {  0.0f, -0.15f,  2.0f };
        float best = 1.7f; // character behind the hill at 1.7m
        psp_csn_track_cam_triangle(a, b, c, 0.8f, 0.45f, 0.05f, best);
        // Must report exact visible exit depth ~0.333m, NOT leave best at 1.7m and NOT collapse to 0.05m!
        assert(best > 0.30f && best < 0.36f);
    }

    // Hill touching right in front of the camera lens (y = 0.0 from z=-0.5 to z=+1.5):
    // must clamp down to min_z = 0.05m so the foreground hill is never sliced.
    {
        PspCsnVec3 a = { -3.0f, 0.0f, -0.5f };
        PspCsnVec3 b = {  3.0f, 0.0f, -0.5f };
        PspCsnVec3 c = {  0.0f, 0.0f,  1.5f };
        float best = 2.0f;
        psp_csn_track_cam_triangle(a, b, c, 0.8f, 0.45f, 0.05f, best);
        assert(fabsf(best - 0.05f) < 0.002f);
    }

    // Wall entirely behind the camera or strictly outside the side frustum must NOT drop best_z.
    {
        PspCsnVec3 a = { -5.0f, -2.0f, -0.1f };
        PspCsnVec3 b = {  5.0f, -2.0f, -0.1f };
        PspCsnVec3 c = {  0.0f,  2.0f, -1.0f };
        float best = 1.5f;
        psp_csn_track_cam_triangle(a, b, c, 0.8f, 0.45f, 0.05f, best);
        assert(fabsf(best - 1.5f) < 1e-5f);

        // Side wall far to the right (x = +3.0, z = -1..+1, tan_x*1 = 0.8 < 3.0)
        PspCsnVec3 sa = { 3.0f, -2.0f, -1.0f };
        PspCsnVec3 sb = { 3.0f,  2.0f, -1.0f };
        PspCsnVec3 sc = { 3.0f,  0.0f,  1.0f };
        psp_csn_track_cam_triangle(sa, sb, sc, 0.8f, 0.45f, 0.05f, best);
        assert(fabsf(best - 1.5f) < 1e-5f);
    }

    // --- 2. psp_anim_lod.h: boss (radius >= 5m) and low-FPS frames never distant-throttle ---
    {
        PspAnimLodState st;
        st.reset();
        Plane pl[6] = {
            {  0,  0,  1, -0.35f },
            {  0,  0, -1, 100.0f },
            {  1,  0,  1,   0.0f },
            { -1,  0,  1,   0.0f },
            {  0,  1,  1,   0.0f },
            {  0, -1,  1,   0.0f }
        };
        int boss_model = 0, small_model = 0;
        for (uint32_t f = 0; f < 8; ++f) {
            st.update_camera(pl, 0.0f, 0.0f, 0.0f, f, true);
            // King Jellyfish at z=24m with radius=12m must NEVER skip visible xModelEval.
            assert(st.should_skip_eval_mode(&boss_model, 0.0f, 0.0f, 24.0f, 12.0f, 7u, true) == 0);
            // Large boss off-screen behind camera must also NEVER defer xModelEval (H1: live bone queries).
            assert(st.should_skip_eval_mode(&boss_model, 0.0f, 0.0f, -24.0f, 12.0f, 7u, true) == 0);
            assert(st.should_skip_eval_mode(&boss_model, 0.0f, 0.0f, -24.0f, 12.0f, 7u, false) == 0);
            // Small visible NPC at z=25m must NOT skip when allow_distant_throttle == false (low FPS).
            assert(st.should_skip_eval_mode(&small_model, 0.0f, 0.0f, 25.0f, 1.0f, 0u, false) == 0);
            // Off-screen behind camera still defers even when allow_distant_throttle == false.
            assert(st.should_skip_eval_mode(&small_model, 0.0f, 0.0f, -25.0f, 1.0f, 0u, false) == 2);
            st.end_frame();
        }
    }

    // --- 3. psp_update_lod.h: large bosses (radius >= 5m) never skip update even >30m ---
    {
        const float px[6] = { 0.0f,  0.0f,  1.0f, -1.0f,  0.0f,  0.0f };
        const float py[6] = { 0.0f,  0.0f,  0.0f,  0.0f,  1.0f, -1.0f };
        const float pz[6] = { 1.0f, -1.0f,  1.0f,  1.0f,  1.0f,  1.0f };
        const float pd[6] = { -0.35f, 80.0f, 0.0f, 0.0f,  0.0f,  0.0f };
        for (uint32_t f = 0; f < 8; ++f) {
            assert(psp_npc_update_mode(0, 0, -50, 10.0f, 0, 0, 0, 0, 0, 0,
                                       px, py, pz, pd, true, f, 1u, 20u, true, true, true) == 0);
        }
    }

    // --- 4. psp_csn_near.h: cutscene offset bind-pose sphere & live bone-AABB culling ---
    {
        assert(psp_csn_allow_skin_bind_sphere_cull(false) == true);
        assert(psp_csn_allow_skin_bind_sphere_cull(true) == false);

        // Camera at origin looking +Z, near=0.35, far=80, 90-deg FOV.
        const float px[6] = { 0.0f,  0.0f,  1.0f, -1.0f,  0.0f,  0.0f };
        const float py[6] = { 0.0f,  0.0f,  0.0f,  0.0f,  1.0f, -1.0f };
        const float pz[6] = { 1.0f, -1.0f,  1.0f,  1.0f,  1.0f,  1.0f };
        const float pd[6] = { -0.35f, 80.0f, 0.0f, 0.0f,  0.0f,  0.0f };

        // Plankton-like close-up in front of camera (even if bind sphere was at X=40m).
        PspCsnVec3 in_front[2] = { { 0.0f, 0.0f, 2.0f }, { 0.1f, 0.3f, 2.2f } };
        assert(!psp_csn_bones_aabb_outside_planes(in_front, 2, 2.5f, px, py, pz, pd));

        // Character standing far behind camera must be rejected to avoid wasted CPU skinning.
        PspCsnVec3 behind[2] = { { 0.0f, 0.0f, -12.0f }, { 0.5f, 1.0f, -10.0f } };
        assert(psp_csn_bones_aabb_outside_planes(behind, 2, 2.5f, px, py, pz, pd));

        // Character just behind camera within padding radius stays conservative (not culled).
        PspCsnVec3 near_behind[1] = { { 0.0f, 0.0f, -1.0f } };
        assert(!psp_csn_bones_aabb_outside_planes(near_behind, 1, 2.5f, px, py, pz, pd));

        // NaN bone position must never cause false culling.
        float zero = 0.0f;
        PspCsnVec3 nan_bone[1] = { { zero / zero, 0.0f, -20.0f } };
        assert(!psp_csn_bones_aabb_outside_planes(nan_bone, 1, 2.5f, px, py, pz, pd));
    }

    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "jf04_fixes.cpp"
            exe = Path(tmp) / "jf04_fixes"
            src.write_text(code, encoding="utf-8")
            res = subprocess.run(
                [
                    "g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", f"-I{ROOT / 'src/port/include'}",
                    str(src), "-o", str(exe),
                ],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)

    def test_engine_patches_for_zgame_xent_kingjelly(self) -> None:
        if not SRC_ROOT.is_dir():
            self.skipTest("external/bfbb-zcanann not cloned")
        zgame_raw = (SRC_ROOT / "src/SB/Game/zGame.cpp").read_text(encoding="utf-8")
        zgame_cooked = build_port.normalize_source_text("src/SB/Game/zGame.cpp", zgame_raw)
        self.assertEqual(zgame_cooked.count("if (0 && sHackSmoothedUpdate)"), 1)
        self.assertNotIn("        if (sHackSmoothedUpdate)", zgame_cooked)

        xent_raw = (SRC_ROOT / "src/SB/Core/x/xEnt.cpp").read_text(encoding="utf-8")
        xent_cooked = build_port.normalize_source_text("src/SB/Core/x/xEnt.cpp", xent_raw)
        self.assertEqual(xent_cooked.count("(psp_br > psp_mr) ? psp_br : psp_mr"), 1)

        kj_rel = "src/SB/Game/zNPCTypeKingJelly.cpp"
        kj_cooked = build_port.normalize_source_text(kj_rel, (SRC_ROOT / kj_rel).read_text(encoding="utf-8"))
        for needle in (
            "xpow(tweak.vel_decay, dt * 60.0f)",
            "if (total > 48) total = 48;",
            "tweak.thump.particles > 36.0f ? 36.0f : tweak.thump.particles",
        ):
            self.assertIn(needle, kj_cooked, f"Missing expected patch in {kj_rel}")
        self.assertEqual(build_port.normalize_source_text(kj_rel, kj_cooked), kj_cooked)

    def test_cutscene_near_z_tracks_mixed_split_and_hw_skin_paths(self) -> None:
        rw_gu = (ROOT / "src/port/rw/rw_gu.cpp").read_text(encoding="utf-8")
        split_idx = rw_gu.index("static bool render_skinned_atomic_mixed_split_batches(")
        mixed_idx = rw_gu.index("static bool render_skinned_atomic_mixed_batches(")
        render_idx = rw_gu.index("void render_skinned_atomic(")
        fallback_idx = rw_gu.index("static void render_skinned_atomic_cpu_fallback(", render_idx)

        split_body = rw_gu[split_idx:mixed_idx]
        mixed_body = rw_gu[mixed_idx:render_idx]
        render_body = rw_gu[render_idx:fallback_idx]

        # Close-up skinned props (e.g. HB00 Duplicatotron OBEY/DON'T OBEY panel)
        # go through mixed/split skin paths and return before cpu_fallback; each path
        # must feed s_csn_cur_min_z so adaptive near_z never climbs to 2.5m and slices them.
        self.assertIn("csn_track_skin_ge_aabb(", split_body)
        self.assertIn("csn_track_world_tris(s_tri_tmp, batch_used)", split_body)
        self.assertIn("csn_track_skin_ge_aabb(", mixed_body)
        self.assertIn("csn_track_world_tris(s_tri_tmp, batch_used)", mixed_body)
        self.assertIn("csn_track_skin_bone_bounds(", render_body)
        # Cutscene skinned models (e.g. B3_open Plankton/Robot Plankton) often have
        # bind-pose spheres far from the animated skeleton; skip bind-sphere culling
        # during active cutscenes and use live bone positions for dynamic-morph culling.
        self.assertIn("psp_csn_allow_skin_bind_sphere_cull(s_csn_active_frame)", render_body)
        self.assertIn("cutscene_skin_bones_outside_cold(", render_body)

    def test_springboard_fix_header_and_zplayer_patch(self) -> None:
        if not SRC_ROOT.is_dir():
            self.skipTest("external/bfbb-zcanann not cloned")
        zp_rel = "src/SB/Game/zEntPlayer.cpp"
        zp_cooked = build_port.normalize_source_text(zp_rel, (SRC_ROOT / zp_rel).read_text(encoding="utf-8"))
        zp_cooked2 = build_port.normalize_source_text(zp_rel, zp_cooked)
        for needle in (
            '#include "psp_springboard_fix.h"',
            "psp_springboard_substeps(update_dt, num_updates)",
            "psp_springboard_step_gravity(&globals.player.Jump_ChangeTimer",
            "psp_springboard_recenter_launch(",
            "if (!sPspSpringboardGravHandled && globals.player.Jump_ChangeTimer)",
        ):
            self.assertEqual(zp_cooked.count(needle), 1, f"Expected single springboard patch for {needle}")
            self.assertEqual(zp_cooked2.count(needle), 1, f"Springboard patch not idempotent for {needle}")

        if not shutil.which("g++"):
            self.skipTest("host g++ unavailable")
        cpp = r"""
#include <cassert>
#include <cmath>
#include "psp_springboard_fix.h"

static void sim_spring09(float fps, float* out_x, float* out_z)
{
    const float v0 = 42.5595f;
    const float dx = -0.688f, dy = 0.515f, dz = 0.512f;
    float px = 69.77f, py = 53.00f, pz = -15.88f;
    float vx = dx * v0, vy = dy * v0, vz = dz * v0;
    float jct = 0.3f, jcg = 5.0f;
    const float frame_dt = 1.0f / fps;

    for (int f = 0; f < (int)(6.0f * fps); ++f)
    {
        int base_nu = (frame_dt > 0.05f) ? 3 : 2;
        int nu = psp_springboard_substeps(frame_dt, base_nu);
        float dt = frame_dt / (float)nu;
        for (int u = 0; u < nu; ++u)
        {
            float ovx = vx, ovy = vy, ovz = vz;
            psp_springboard_step_gravity(&jct, &jcg, &vy, 5.0f, 30.0f, 0.2f, dt);
            float dvx = 0.5f * (vx + ovx) * dt;
            float dvy = 0.5f * (vy + ovy) * dt;
            float dvz = 0.5f * (vz + ovz) * dt;
            if (dvy < 0.0f)
            {
                float dxz = sqrtf(dvx * dvx + dvz * dvz);
                float sxz = (dxz > 1e-5f) ? ((0.63f * 30.0f * dt) / dxz) : 0.0f;
                float sy = (0.63f * 30.0f * dt) / fabsf(dvy);
                if (sxz < 1.0f) { dvx *= sxz; dvz *= sxz; }
                if (sy < 1.0f) { dvy *= sy; }
            }
            float prev_y = py;
            px += dvx; py += dvy; pz += dvz;
            if (vy < 0.0f && prev_y >= 57.35f && py <= 57.35f)
            {
                float frac = (prev_y - 57.35f) / (prev_y - py);
                *out_x = (px - dvx) + frac * dvx;
                *out_z = (pz - dvz) + frac * dvz;
                return;
            }
        }
    }
    assert(false && "SPRING_09 did not reach target y");
}

int main()
{
    // 1. Recentering clamps rim landings to <= 0.15 m and keeps bound.sph.center synced.
    float px = 46.97f, pz = -51.81f, sx = 46.97f, sz = -51.81f;
    assert(psp_springboard_recenter_launch(&px, &pz, &sx, &sz, 48.77f, -52.71f) == 1);
    float r = sqrtf((px - 48.77f) * (px - 48.77f) + (pz + 52.71f) * (pz + 52.71f));
    assert(fabsf(r - 0.15f) < 1e-4f);
    assert(fabsf(sx - px) < 1e-5f && fabsf(sz - pz) < 1e-5f);
    // Must land well inside INV PLATFORM TRIG_05 x[47.27,50.27] z[-54.21,-51.21].
    assert(sx >= 47.27f && sx <= 50.27f && sz >= -54.21f && sz <= -51.21f);

    // Inside 0.15 m or beyond 3.6 m (e.g. patLauncher) must not snap.
    float cx = 48.80f, cz = -52.70f;
    assert(psp_springboard_recenter_launch(&cx, &cz, 0, 0, 48.77f, -52.71f) == 0);
    float fx = 40.0f, fz = -40.0f;
    assert(psp_springboard_recenter_launch(&fx, &fz, 0, 0, 48.77f, -52.71f) == 0);

    // 2. Substepped SPRING_09 lands within 0.25 m of BOSS 04 center at 60/40/30/20/15 FPS.
    const float fps_list[5] = { 60.0f, 40.0f, 30.0f, 20.0f, 15.0f };
    for (int i = 0; i < 5; ++i)
    {
        float lx = 0.0f, lz = 0.0f;
        sim_spring09(fps_list[i], &lx, &lz);
        float err = sqrtf((lx - 25.67f) * (lx - 25.67f) + (lz - 16.93f) * (lz - 16.93f));
        assert(err < 0.25f);
    }
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "t.cpp"
            exe = Path(td) / "t"
            src.write_text(cpp, encoding="utf-8")
            res = subprocess.run(
                [
                    "g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", f"-I{ROOT / 'src/port/include'}",
                    str(src), "-o", str(exe),
                ],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
