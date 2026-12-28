"""Software occlusion culling (Quad Umbra Frusta): C++98 ASan/UBSan & protected passes."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class OccluderCullTests(unittest.TestCase):
    def test_real_occluder_cull_and_frustum_hook_asan(self):
        if not shutil.which('g++'):
            self.skipTest('Host G++ unavailable; run in WSL')
        src = (ROOT / 'src/port/rw/rw_gu.cpp').read_text(encoding='utf-8')
        occ_scope = src[src.index('void psp_gu_set_occluder_cull('):src.index('void psp_gu_set_room_cull(')]
        order_start = src.index('static const int kFrustumTestOrder')
        sphere = src[order_start:src.index(';', order_start) + 1]
        sphere += src[src.index('static bool room_cull_rejects('):src.index('static unsigned int lamp_glow_depth_offset(')]
        code = r'''
#include "psp_draw_distance.h"
#include "psp_room_cull.h"
#include "psp_occluder_cull.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
struct RwV3d { float x, y, z; };
struct RwPlane { RwV3d normal; float distance; };
struct Frustum { RwPlane plane; int closestX, closestY, closestZ; };
struct RwCamera { float nearPlane, farPlane, fogPlane; Frustum frustumPlanes[6]; };
struct RwSphere { RwV3d center; float radius; };
enum RwFrustumTestResult { rwSPHEREINSIDE, rwSPHEREBOUNDARY, rwSPHEREOUTSIDE };
static bool main_camera = true, cutscene = false;
static void* s_rtt_raster = NULL;
static RwCamera* s_active_cam = NULL;
static float s_active_near_z = 0.35f;
static RwV3d s_cam_pos = { 0, 0, 0 };
static RwV3d s_cam_at = { 0, 0, 1 };
static PspDrawDistance s_draw_distance = {};
static PspRoomCull s_room_cull = { true, false, -1, { 0, 0, 0, 0, 0, 0 } };
static PspOccluderCull s_occluder_cull = { true, 0, {} };
static struct {
    float draw_distance;
    uint32_t distance_sphere_rejects;
    int room_zone;
    uint32_t room_sphere_rejects;
    uint32_t occluder_active;
    uint32_t occluder_sphere_rejects;
    uint32_t env_group_culled_atomics;
} s_cur_stats = {};
static uint32_t s_cull_epoch = 1;
static void bump_cull_epoch() { if (++s_cull_epoch == 0u) s_cull_epoch = 1u; }
static bool gu_is_main_cam_active() { return main_camera; }
static int psp_cutscene_is_active() { return cutscene; }
''' + occ_scope + sphere + r'''
static void make_all_inside_camera(RwCamera* cam)
{
    memset(cam, 0, sizeof(*cam));
    for (int i = 0; i < 6; ++i)
    {
        cam->frustumPlanes[i].plane.normal.z = 1.0f;
        cam->frustumPlanes[i].plane.distance = 1000.0f;
    }
}

int main()
{
    // 1. Unit tests on a single double-sided vertical quad at Z=10, X[-5..5], Y[0..10]
    const PspOccluderQuad wall = { -5.0f, 10.0f, 5.0f, 10.0f, 0.0f, 10.0f };
    PspOccluderCull occ = { true, 0, {} };

    // Front side: camera at (0, 5, 0) looking +Z
    unsigned int n = occ.begin_with_quads(&wall, 1, 0.0f, 5.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.35f, true, true, false, false);
    assert(n == 1);
    // Strictly behind wall inside shadow cone -> occluded
    assert(!occ.sphere_visible(0.0f, 5.0f, 20.0f, 1.0f));
    assert(!occ.sphere_visible(4.0f, 5.0f, 25.0f, 1.0f));
    // In front of wall -> visible
    assert(occ.sphere_visible(0.0f, 5.0f, 5.0f, 1.0f));
    // Touching wall plane -> visible (conservative)
    assert(occ.sphere_visible(0.0f, 5.0f, 10.5f, 1.0f));
    // Protruding past top / bottom / left / right edge -> visible (conservative)
    assert(occ.sphere_visible(0.0f, 15.0f, 20.0f, 1.0f));
    assert(occ.sphere_visible(0.0f, -5.0f, 20.0f, 1.0f));
    assert(occ.sphere_visible(10.0f, 5.0f, 20.0f, 1.0f));
    assert(occ.sphere_visible(-10.0f, 5.0f, 20.0f, 1.0f));
    // Zero / negative / NaN radius -> visible (conservative)
    assert(occ.sphere_visible(0.0f, 5.0f, 20.0f, 0.0f));
    assert(occ.sphere_visible(0.0f, 5.0f, 20.0f, -1.0f));
    assert(occ.sphere_visible(0.0f, 5.0f, 20.0f, 0.0f / 0.0f));

    // Back side (double-sided): camera at (0, 5, 20) looking -Z
    n = occ.begin_with_quads(&wall, 1, 0.0f, 5.0f, 20.0f, 0.0f, 0.0f, -1.0f, 0.35f, true, true, false, false);
    assert(n == 1);
    assert(!occ.sphere_visible(0.0f, 5.0f, 0.0f, 1.0f));
    assert(occ.sphere_visible(0.0f, 5.0f, 15.0f, 1.0f));

    // Quad behind camera -> rejected (0 active)
    n = occ.begin_with_quads(&wall, 1, 0.0f, 5.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.35f, true, true, false, false);
    assert(n == 0);
    // Edge-on camera on wall plane Z=10 -> rejected (0 active)
    n = occ.begin_with_quads(&wall, 1, -10.0f, 5.0f, 10.0f, 1.0f, 0.0f, 0.0f, 0.35f, true, true, false, false);
    assert(n == 0);

    // 2. Top-K cap (PSP_OCCLUDER_MAX_ACTIVE == 6) keeps highest-score quads sorted descending
    PspOccluderQuad many[12];
    for (int i = 0; i < 12; ++i)
    {
        float z = 10.0f + (float)i * 4.0f;
        many[i].x0 = -5.0f; many[i].z0 = z;
        many[i].x1 =  5.0f; many[i].z1 = z;
        many[i].y0 =  0.0f; many[i].y1 = 10.0f;
    }
    n = occ.begin_with_quads(many, 12, 0.0f, 5.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.35f, true, true, false, false);
    assert(n == PSP_OCCLUDER_MAX_ACTIVE);
    for (unsigned int i = 1; i < n; ++i)
    {
        assert(occ.umbras[i - 1].score >= occ.umbras[i].score);
    }

    // 3. Real rw_gu.cpp hook + HB01 & BB01 lookup tables + protected passes
    RwCamera cam;
    make_all_inside_camera(&cam);
    s_active_cam = &cam;

    // HB01: camera at hub center looking toward Chum Bucket quad (-3.6..2.6, Z=-35.8, Y=4.84..15.8)
    s_cam_pos.x = -0.5f; s_cam_pos.y = 7.0f; s_cam_pos.z = -24.0f;
    s_cam_at.x = 0.0f; s_cam_at.y = 0.0f; s_cam_at.z = -1.0f;
    psp_gu_occluder_cull_begin("HB01", 1);
    assert(s_occluder_cull.active_count > 0 && s_occluder_cull.active_count <= PSP_OCCLUDER_MAX_ACTIVE);
    assert(s_cur_stats.occluder_active == s_occluder_cull.active_count);
    RwSphere behind_chum = { { -0.5f, 9.0f, -50.0f }, 1.0f };
    RwSphere in_front_chum = { { -0.5f, 7.0f, -30.0f }, 1.0f };
    assert(RwCameraFrustumTestSphere(&cam, &behind_chum) == rwSPHEREOUTSIDE);
    assert(s_cur_stats.occluder_sphere_rejects == 1);
    assert(psp_gu_env_group_occluded(&cam, behind_chum, 8));
    assert(s_cur_stats.env_group_culled_atomics == 8);
    RwSphere crossing_wall = behind_chum;
    crossing_wall.radius = 30.0f;
    assert(!psp_gu_env_group_occluded(&cam, crossing_wall, 8));
    assert(RwCameraFrustumTestSphere(&cam, &in_front_chum) == rwSPHEREINSIDE);
    psp_gu_occluder_cull_end();
    assert(s_occluder_cull.active_count == 0);
    // After world_render_end (PostFX / UI): passes again
    assert(RwCameraFrustumTestSphere(&cam, &behind_chum) == rwSPHEREINSIDE);

    // BB01: camera on street looking toward skyscraper quad (-11.33..-6.83, Z=13.27, Y=-0.32..15.6)
    s_cam_pos.x = -9.0f; s_cam_pos.y = 3.0f; s_cam_pos.z = 2.0f;
    s_cam_at.x = 0.0f; s_cam_at.y = 0.0f; s_cam_at.z = 1.0f;
    psp_gu_occluder_cull_begin("BB01", 1);
    assert(s_occluder_cull.active_count > 0);
    RwSphere behind_bldg = { { -9.0f, 5.0f, 25.0f }, 1.0f };
    assert(RwCameraFrustumTestSphere(&cam, &behind_bldg) == rwSPHEREOUTSIDE);
    psp_gu_occluder_cull_end();

    // 4. Protected cases: HB02, GL02, NULL, fly (eligible=0), cutscene, RTT, !main_cam, room_cull active, opt-out
    psp_gu_occluder_cull_begin("HB02", 1); assert(s_occluder_cull.active_count == 0);
    psp_gu_occluder_cull_begin("GL02", 1); assert(s_occluder_cull.active_count == 0);
    psp_gu_occluder_cull_begin(NULL, 1);   assert(s_occluder_cull.active_count == 0);
    psp_gu_occluder_cull_begin("BB01", 0); assert(s_occluder_cull.active_count == 0);
    cutscene = true;  psp_gu_occluder_cull_begin("BB01", 1); assert(s_occluder_cull.active_count == 0); cutscene = false;
    s_rtt_raster = (void*)1; psp_gu_occluder_cull_begin("BB01", 1); assert(s_occluder_cull.active_count == 0); s_rtt_raster = NULL;
    main_camera = false; psp_gu_occluder_cull_begin("BB01", 1); assert(s_occluder_cull.active_count == 0); main_camera = true;
    s_room_cull.active = true; psp_gu_occluder_cull_begin("BB01", 1); assert(s_occluder_cull.active_count == 0); s_room_cull.active = false;
    psp_gu_set_occluder_cull(0); psp_gu_occluder_cull_begin("BB01", 1); assert(s_occluder_cull.active_count == 0);
    psp_gu_set_occluder_cull(1); psp_gu_occluder_cull_begin("BB01", 1); assert(s_occluder_cull.active_count > 0);
    psp_gu_occluder_cull_end();

    // 5. Verify all table entries have valid non-degenerate dimensions
    const char* scenes[6] = { "HB01", "GL01", "BB01", "RB02", "GL03", "JF01" };
    const unsigned int min_cnt[6] = { 21, 9, 20, 4, 8, 8 };
    for (int s = 0; s < 6; ++s)
    {
        unsigned int cnt = 0;
        const PspOccluderQuad* q = psp_occluder_cull_lookup(scenes[s], &cnt);
        assert(q != NULL && cnt >= min_cnt[s]);
        for (unsigned int i = 0; i < cnt; ++i)
        {
            float dx = q[i].x1 - q[i].x0, dz = q[i].z1 - q[i].z0;
            float len = sqrtf(dx * dx + dz * dz);
            float h = q[i].y1 - q[i].y0;
            assert(len >= 3.0f && h >= 2.5f);
        }
    }
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / 'test.cpp').write_text(code, encoding='utf-8')
            p = subprocess.run(
                ['g++', '-std=c++98', '-O2', '-Wall', '-Wextra', '-Werror',
                 '-fsanitize=address,undefined', '-I', str(ROOT / 'src/port/include'),
                 str(d / 'test.cpp'), '-o', str(d / 'test')],
                capture_output=True, text=True,
            )
            self.assertEqual(p.returncode, 0, p.stderr)
            p = subprocess.run([str(d / 'test')], capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr)


if __name__ == '__main__':
    unittest.main()
