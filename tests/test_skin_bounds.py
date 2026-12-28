"""Verify exact per-bone AABB conservative guardband upgrade for PSP GE hwskin."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class SkinBoundsTests(unittest.TestCase):
    def test_bone_bounds_convex_hull_and_guardband_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        code = r'''
#include <assert.h>
#include <math.h>
#include "psp_skin_bounds.h"

struct Vec3 { float x, y, z; };
struct Vec4 { float x, y, z, w; };
struct Mat4 { Vec4 x, y, z, w; };
struct FastPlane { float x, y, z, d, ax, ay, az; };

static FastPlane make_plane(float nx, float ny, float nz, float d) {
    FastPlane p = { nx, ny, nz, d, fabsf(nx), fabsf(ny), fabsf(nz) };
    return p;
}

int main() {
    // 2 bones, 4 vertices: v0,v1 on bone 0; v2 blended 50/50 bone 0+1; v3 on bone 1
    Vec3 verts[4] = {
        { -1.0f, 0.0f, 0.0f },
        {  0.0f, 1.0f, 0.0f },
        {  0.5f, 0.5f, 0.2f },
        {  1.0f, 2.0f, 0.5f }
    };
    uint32_t idx[4] = { 0u, 0u, (0u | (1u << 8)), 1u };
    float weights[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        1.0f, 0.0f, 0.0f, 0.0f,
        0.5f, 0.5f, 0.0f, 0.0f,
        1.0f, 0.0f, 0.0f, 0.0f
    };

    PspSkinBoneBox boxes[3];
    psp_skin_compute_bone_bounds(boxes, 3, 4, verts, idx, weights);
    assert(boxes[0].ex >= 0.0f);
    assert(boxes[1].ex >= 0.0f);
    assert(boxes[2].ex < 0.0f); // unused bone

    // Place model at z = 4.0..6.0 (bone 0 at z=4, bone 1 rotated 90 deg at z=5)
    Mat4 bm[3];
    // Bone 0: translate (0, 0, 4)
    bm[0].x = (Vec4){1,0,0,0}; bm[0].y = (Vec4){0,1,0,0}; bm[0].z = (Vec4){0,0,1,0}; bm[0].w = (Vec4){0,0,4,1};
    // Bone 1: rotZ 90 deg + translate (0, 0, 5)
    bm[1].x = (Vec4){0,1,0,0}; bm[1].y = (Vec4){-1,0,0,0}; bm[1].z = (Vec4){0,0,1,0}; bm[1].w = (Vec4){0,0,5,1};
    bm[2] = bm[0];

    float cx, cy, cz, ex, ey, ez;
    assert(psp_skin_animated_local_aabb(boxes, bm, 3, 0x7ULL, cx, cy, cz, ex, ey, ez));

    // Verify every true skinned vertex lies strictly inside [c-e, c+e]
    for (int v = 0; v < 4; ++v) {
        float sx = 0, sy = 0, sz = 0;
        for (int k = 0; k < 4; ++k) {
            float w = weights[v * 4 + k];
            if (w <= PSP_SKIN_MIN_WEIGHT) continue;
            int b = (idx[v] >> (k * 8)) & 0xFF;
            const Mat4& m = bm[b];
            sx += w * (m.x.x * verts[v].x + m.y.x * verts[v].y + m.z.x * verts[v].z + m.w.x);
            sy += w * (m.x.y * verts[v].x + m.y.y * verts[v].y + m.z.y * verts[v].z + m.w.y);
            sz += w * (m.x.z * verts[v].x + m.y.z * verts[v].y + m.z.z * verts[v].z + m.w.z);
        }
        assert(sx >= cx - ex && sx <= cx + ex);
        assert(sy >= cy - ey && sy <= cy + ey);
        assert(sz >= cz - ez && sz <= cz + ez);
    }

    // Guard planes: near z >= 0.35, far z <= 100, wide sides
    FastPlane guard[6] = {
        make_plane( 0,  0,  1, -0.35f),
        make_plane( 0,  0, -1, 100.0f),
        make_plane( 1,  0,  4,  0.0f),
        make_plane(-1,  0,  4,  0.0f),
        make_plane( 0,  1,  4,  0.0f),
        make_plane( 0, -1,  4,  0.0f)
    };
    assert(psp_skin_aabb_inside_guard(guard, cx, cy, cz, ex, ey, ez));

    // Push bone 0 behind near_z (z = 0.1): MUST reject guardband so CPU clipper runs!
    bm[0].w.z = 0.1f;
    assert(psp_skin_animated_local_aabb(boxes, bm, 3, 0x7ULL, cx, cy, cz, ex, ey, ez));
    assert(!psp_skin_aabb_inside_guard(guard, cx, cy, cz, ex, ey, ez));
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "skin_bounds.cpp"
            exe = Path(tmp) / "skin_bounds"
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
