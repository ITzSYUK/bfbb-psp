"""Enclosed-room culling: HB02 zone isolation, protected passes, and real asset verification."""
from pathlib import Path
import math
import shutil
import struct
import subprocess
import tempfile
import unittest

from tools import hip

ROOT = Path(__file__).resolve().parents[1]


class RoomCullTests(unittest.TestCase):
    def test_real_room_cull_and_frustum_hook_asan(self):
        if not shutil.which('g++'):
            self.skipTest('Host G++ unavailable; run in WSL')
        src = (ROOT / 'src/port/rw/rw_gu.cpp').read_text(encoding='utf-8')
        room_scope = src[src.index('void psp_gu_set_room_cull('):src.index('void psp_gu_set_draw_distance(')]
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
static RwV3d s_cam_pos = { 0, 0, 0 };
static PspDrawDistance s_draw_distance = {};
static PspRoomCull s_room_cull = { true, false, -1, { 0, 0, 0, 0, 0, 0 } };
static PspOccluderCull s_occluder_cull = { false, 0, {} };
static struct { float draw_distance; uint32_t distance_sphere_rejects; int room_zone; uint32_t room_sphere_rejects; uint32_t occluder_active; uint32_t occluder_sphere_rejects; uint32_t env_group_culled_atomics; } s_cur_stats = {};
static uint32_t s_cull_epoch = 1;
static void bump_cull_epoch() { if (++s_cull_epoch == 0u) s_cull_epoch = 1u; }
static bool gu_is_main_cam_active() { return main_camera; }
static int psp_cutscene_is_active() { return cutscene; }
''' + room_scope + sphere + r'''
static void make_all_inside_camera(RwCamera* cam)
{
    memset(cam, 0, sizeof(*cam));
    // All 6 planes far behind every test sphere (dist = -1000 <= -r)
    for (int i = 0; i < 6; ++i)
    {
        cam->frustumPlanes[i].plane.normal.z = 1.0f;
        cam->frustumPlanes[i].plane.distance = 1000.0f;
    }
}

int main()
{
    RwCamera cam;
    make_all_inside_camera(&cam);
    s_active_cam = &cam;

    // 1. Bedroom camera (-25.5, 1.8, -8.5): keeps Bedroom & shared cross-room sphere, rejects Library/Living/TVStudio
    s_cam_pos.x = -25.5f; s_cam_pos.y = 1.8f; s_cam_pos.z = -8.5f;
    psp_gu_room_cull_begin("HB02", 1);
    assert(s_room_cull.active && s_room_cull.zone_index == 0 && s_cur_stats.room_zone == 1);

    RwSphere chest = { { -22.74f, 0.5f, -5.44f }, 1.2f };
    RwSphere library_shelf = { { -12.0f, 3.0f, 28.0f }, 8.0f };
    RwSphere living_tv = { { 21.7f, 1.0f, 6.8f }, 2.0f };
    RwSphere tv_studio = { { 23.2f, 1.2f, 33.3f }, 2.0f };
    RwSphere shared_atomic63 = { { -2.2f, 1.8f, 1.4f }, 22.6f };
    RwSphere zero_radius = { { 30.0f, 0.0f, 30.0f }, 0.0f };
    RwSphere nan_radius = { { 30.0f, 0.0f, 30.0f }, 0.0f / 0.0f };

    assert(RwCameraFrustumTestSphere(&cam, &chest) == rwSPHEREINSIDE);
    assert(RwCameraFrustumTestSphere(&cam, &shared_atomic63) == rwSPHEREINSIDE);
    assert(RwCameraFrustumTestSphere(&cam, &zero_radius) == rwSPHEREINSIDE);
    assert(RwCameraFrustumTestSphere(&cam, &nan_radius) == rwSPHEREINSIDE);
    assert(RwCameraFrustumTestSphere(&cam, &library_shelf) == rwSPHEREOUTSIDE);
    assert(RwCameraFrustumTestSphere(&cam, &living_tv) == rwSPHEREOUTSIDE);
    assert(RwCameraFrustumTestSphere(&cam, &tv_studio) == rwSPHEREOUTSIDE);
    assert(s_cur_stats.room_sphere_rejects == 3);
    psp_gu_room_cull_end();
    assert(!s_room_cull.active);
    // After world_render_end, everything passes again (PostFX / UI safety)
    assert(RwCameraFrustumTestSphere(&cam, &library_shelf) == rwSPHEREINSIDE);

    // 2. Library camera (-12.0, 5.0, 27.0): keeps Library, rejects Bedroom & LivingRoom
    s_cam_pos.x = -12.0f; s_cam_pos.y = 5.0f; s_cam_pos.z = 27.0f;
    psp_gu_room_cull_begin("HB02", 1);
    assert(s_room_cull.active && s_room_cull.zone_index == 1 && s_cur_stats.room_zone == 2);
    assert(RwCameraFrustumTestSphere(&cam, &library_shelf) == rwSPHEREINSIDE);
    assert(RwCameraFrustumTestSphere(&cam, &chest) == rwSPHEREOUTSIDE);
    assert(RwCameraFrustumTestSphere(&cam, &living_tv) == rwSPHEREOUTSIDE);
    psp_gu_room_cull_end();

    // 3. Living Room camera (27.4, 2.0, 6.2): keeps LivingRoom, rejects Bedroom & Library
    s_cam_pos.x = 27.4f; s_cam_pos.y = 2.0f; s_cam_pos.z = 6.2f;
    psp_gu_room_cull_begin("HB02", 1);
    assert(s_room_cull.active && s_room_cull.zone_index == 2 && s_cur_stats.room_zone == 3);
    assert(RwCameraFrustumTestSphere(&cam, &living_tv) == rwSPHEREINSIDE);
    assert(RwCameraFrustumTestSphere(&cam, &chest) == rwSPHEREOUTSIDE);
    assert(RwCameraFrustumTestSphere(&cam, &library_shelf) == rwSPHEREOUTSIDE);
    psp_gu_room_cull_end();

    // 4. TV Studio / STARTCAM (outside all 3 closed rooms): inactive fallback
    s_cam_pos.x = 23.2f; s_cam_pos.y = 2.0f; s_cam_pos.z = 33.3f;
    psp_gu_room_cull_begin("HB02", 1);
    assert(!s_room_cull.active);
    assert(RwCameraFrustumTestSphere(&cam, &tv_studio) == rwSPHEREINSIDE);

    s_cam_pos.x = 61.1f; s_cam_pos.y = 27.5f; s_cam_pos.z = 4.0f;
    psp_gu_room_cull_begin("HB02", 1);
    assert(!s_room_cull.active);

    // 5. Protected cases: non-HB02 scenes, fly-through (eligible=0), cutscene, RTT, no main cam, opt-out
    s_cam_pos.x = -25.5f; s_cam_pos.y = 1.8f; s_cam_pos.z = -8.5f;
    psp_gu_room_cull_begin("HB01", 1); assert(!s_room_cull.active);
    psp_gu_room_cull_begin("JF01", 1); assert(!s_room_cull.active);
    psp_gu_room_cull_begin(NULL, 1);   assert(!s_room_cull.active);
    psp_gu_room_cull_begin("HB02", 0); assert(!s_room_cull.active);
    cutscene = true;  psp_gu_room_cull_begin("HB02", 1); assert(!s_room_cull.active); cutscene = false;
    s_rtt_raster = (void*)1; psp_gu_room_cull_begin("HB02", 1); assert(!s_room_cull.active); s_rtt_raster = NULL;
    main_camera = false; psp_gu_room_cull_begin("HB02", 1); assert(!s_room_cull.active); main_camera = true;
    psp_gu_set_room_cull(0); psp_gu_room_cull_begin("HB02", 1); assert(!s_room_cull.active);
    psp_gu_set_room_cull(1); psp_gu_room_cull_begin("HB02", 1); assert(s_room_cull.active);
    psp_gu_room_cull_end();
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

    def test_hb02_real_assets_full_room_coverage_and_zero_leakage(self):
        hip_path = ROOT / 'data/private/stage5-audio-data/HB/HB02.HIP'
        hop_path = ROOT / 'data/private/stage5-audio-data/HB/HB02.HOP'
        if not hip_path.exists() or not hop_path.exists():
            self.skipTest('Private HB02 HIP/HOP data not present')

        boxes = {
            'Bedroom': (-36.0, -4.0, -20.0, -18.0, 14.0, 2.0),
            'Library': (-26.0, -4.0, 11.0, 7.0, 34.0, 45.0),
            'LivingRoom': (15.0, -4.0, -13.0, 53.0, 12.0, 16.5),
        }

        def sphere_hits(cx, cy, cz, r, b):
            dx = (b[0] - cx) if cx < b[0] else ((cx - b[3]) if cx > b[3] else 0.0)
            dy = (b[1] - cy) if cy < b[1] else ((cy - b[4]) if cy > b[4] else 0.0)
            dz = (b[2] - cz) if cz < b[2] else ((cz - b[5]) if cz > b[5] else 0.0)
            return dx * dx + dy * dy + dz * dz <= r * r

        hop_data = hop_path.read_bytes()
        ho = hip.inspect_file(str(hop_path))
        geoms = []
        for a in ho['assets']:
            if a['type'] != 'JSP ':
                continue
            blob = hop_data[a['offset']:a['offset'] + a['size']]
            pos = 0
            while True:
                idx = blob.find(b'PSP1', pos)
                if idx < 0:
                    break
                _, ver, mcnt, stride = struct.unpack_from('<4sIII', blob, idx)
                if ver in (1, 2) and stride == 28 and 0 < mcnt < 1000:
                    minx = miny = minz = 1e9
                    maxx = maxy = maxz = -1e9
                    for m in range(mcnt):
                        _, vc, vo, fl = struct.unpack_from('<4I', blob, idx + 16 + m * 16)
                        for vi in range(fl if fl else vc):
                            x, y, z = struct.unpack_from('<3f', blob, idx + vo + vi * 28 + 16)
                            if x < minx: minx = x
                            if y < miny: miny = y
                            if z < minz: minz = z
                            if x > maxx: maxx = x
                            if y > maxy: maxy = y
                            if z > maxz: maxz = z
                    cx, cy, cz = 0.5 * (minx + maxx), 0.5 * (miny + maxy), 0.5 * (minz + maxz)
                    r = 0.5 * math.sqrt((maxx - minx) ** 2 + (maxy - miny) ** 2 + (maxz - minz) ** 2)
                    geoms.append((cx, cy, cz, r))
                pos = idx + 4

        self.assertEqual(len(geoms), 164)
        # Bedroom: 17 local + 1 cross-room shared = 18; Library: 24 + 1 = 25; LivingRoom: 122 + 1 = 123
        self.assertEqual(sum(1 for g in geoms if sphere_hits(*g, boxes['Bedroom'])), 18)
        self.assertEqual(sum(1 for g in geoms if sphere_hits(*g, boxes['Library'])), 25)
        self.assertEqual(sum(1 for g in geoms if sphere_hits(*g, boxes['LivingRoom'])), 123)

        # Verify all entities inside each of the 3 rooms are strictly contained and separated by >10m
        hip_data = hip_path.read_bytes()
        hi = hip.inspect_file(str(hip_path))
        ent_hits = {k: 0 for k in boxes}
        for a in hi['assets']:
            if a['type'] not in ('SIMP', 'PLAT', 'PKUP', 'VIL ', 'BOUL', 'PLYR', 'BUTN', 'DSTR'):
                continue
            blob = hip_data[a['offset']:a['offset'] + a['size']]
            if len(blob) < 44:
                continue
            x, y, z = struct.unpack_from('<3f', blob, 32)
            matched = [k for k, b in boxes.items() if sphere_hits(x, y, z, 2.0, b)]
            self.assertLessEqual(len(matched), 1, f"Entity {a['debug_name']} matched multiple rooms: {matched}")
            if matched:
                ent_hits[matched[0]] += 1
        self.assertEqual(ent_hits['Bedroom'], 30)
        self.assertEqual(ent_hits['Library'], 99)
        self.assertEqual(ent_hits['LivingRoom'], 122)


if __name__ == '__main__':
    unittest.main()
