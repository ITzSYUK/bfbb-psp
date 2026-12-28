import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


class ClumpCollideTests(unittest.TestCase):
    def test_ray_and_sphere_match_reference_with_asan(self) -> None:
        src = r'''
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <vector>

#include "psp_clump_collide.h"
#include "psp_skin_bounds.h"

struct TestV3 { float x, y, z; };
struct TestBranch {
    uint32_t leftInfo;
    uint32_t rightInfo;
    float leftValue;
    float rightValue;
};
struct TestTri {
    union { TestV3* p; } v;
    uint8_t flags;
    uint8_t platData;
    uint16_t matIndex;
};
struct TestTree {
    uint32_t numBranchNodes;
    TestBranch* branchNodes;
    uint32_t numTriangles;
    TestTri* triangles;
};

static uint32_t rng_state = 0x12345678u;
static float frand(float lo, float hi) {
    rng_state = rng_state * 1664525u + 1013904223u;
    float t = (float)(rng_state >> 8) * (1.0f / 16777216.0f);
    return lo + (hi - lo) * t;
}

static bool ref_ray_tri(float sx, float sy, float sz, float dx, float dy, float dz,
                        const TestV3& v0, const TestV3& v1, const TestV3& v2, float& out_t) {
    float e1x = v1.x - v0.x, e1y = v1.y - v0.y, e1z = v1.z - v0.z;
    float e2x = v2.x - v0.x, e2y = v2.y - v0.y, e2z = v2.z - v0.z;
    float px = dy * e2z - dz * e2y;
    float py = dz * e2x - dx * e2z;
    float pz = dx * e2y - dy * e2x;
    float det = e1x * px + e1y * py + e1z * pz;
    if (det < -1e-8f) {
        float tx = e1x, ty = e1y, tz = e1z;
        e1x = e2x; e1y = e2y; e1z = e2z;
        e2x = tx; e2y = ty; e2z = tz;
        px = dy * e2z - dz * e2y;
        py = dz * e2x - dx * e2z;
        pz = dx * e2y - dy * e2x;
        det = e1x * px + e1y * py + e1z * pz;
    }
    if (det <= 1e-8f) return false;
    float lo = -1e-5f * det;
    float hi = det - lo;
    float tx = sx - v0.x, ty = sy - v0.y, tz = sz - v0.z;
    float u = tx * px + ty * py + tz * pz;
    if (u < lo || u > hi) return false;
    float qx = ty * e1z - tz * e1y;
    float qy = tz * e1x - tx * e1z;
    float qz = tx * e1y - ty * e1x;
    float v = dx * qx + dy * qy + dz * qz;
    if (v < lo || u + v > hi) return false;
    float d = e2x * qx + e2y * qy + e2z * qz;
    if (d < lo || d > hi) return false;
    out_t = d / det;
    return true;
}

static int ref_sphere_tri(float cx, float cy, float cz, float r,
                          const TestV3& v0, const TestV3& v1, const TestV3& v2,
                          float& out_d, float& out_tx, float& out_ty, float& out_tz) {
    float e1x = v1.x - v0.x, e1y = v1.y - v0.y, e1z = v1.z - v0.z;
    float e2x = v2.x - v0.x, e2y = v2.y - v0.y, e2z = v2.z - v0.z;
    float nx = e1y * e2z - e1z * e2y;
    float ny = e1z * e2x - e1x * e2z;
    float nz = e1x * e2y - e1y * e2x;
    float n2 = nx * nx + ny * ny + nz * nz;
    if (n2 <= 1e-12f) return 0;
    float inv_n = 1.0f / sqrtf(n2);
    nx *= inv_n; ny *= inv_n; nz *= inv_n;
    float plane_diff = (v0.x - cx) * nx + (v0.y - cy) * ny + (v0.z - cz) * nz;
    if (fabsf(plane_diff) > r) return 0;
    float thx = nx * plane_diff, thy = ny * plane_diff, thz = nz * plane_diff;
    float prx = cx + thx, pry = cy + thy, prz = cz + thz;
    float dist = 1e30f;
    if (psp_clump_point_in_tri(prx, pry, prz, v0.x, v0.y, v0.z, v1.x, v1.y, v1.z, v2.x, v2.y, v2.z, nx, ny, nz)) {
        dist = fabsf(plane_diff);
    } else {
        float best2 = r * r;
        bool found = false;
        const TestV3 vs[3] = { v0, v1, v2 };
        for (int i = 0; i < 3; ++i) {
            const TestV3& a = vs[i];
            const TestV3& b = vs[(i + 1) % 3];
            float rx, ry, rz;
            psp_clump_nearest_on_seg(rx, ry, rz, prx, pry, prz, a.x, a.y, a.z, b.x, b.y, b.z);
            float tx = rx - cx, ty = ry - cy, tz = rz - cz;
            float d2 = tx * tx + ty * ty + tz * tz;
            if (d2 < best2) {
                best2 = d2; found = true;
                thx = tx; thy = ty; thz = tz;
            }
        }
        if (found) dist = sqrtf(best2);
    }
    if (dist <= 0.0f || dist > r) return 0;
    out_d = dist; out_tx = thx; out_ty = thy; out_tz = thz;
    return 1;
}

int main() {
    // Build a 4-leaf BSP with overlapping leftValue/rightValue bounds.
    const int kLeaves = 4;
    const int kTrisPerLeaf = 16;
    const int kTotalTris = kLeaves * kTrisPerLeaf;
    std::vector<TestV3> verts(kTotalTris * 3);
    std::vector<TestTri> tris(kTotalTris);

    float leaf_minx[4] = { -20.0f, -2.0f, 0.0f, 10.0f };
    float leaf_maxx[4] = {  -1.0f,  4.0f, 12.0f, 22.0f };
    float leaf_miny[4] = { -10.0f, -10.0f, -10.0f, -10.0f };
    float leaf_maxy[4] = {  10.0f,  10.0f,  10.0f,  10.0f };

    for (int l = 0; l < kLeaves; ++l) {
        for (int t = 0; t < kTrisPerLeaf; ++t) {
            int idx = l * kTrisPerLeaf + t;
            float cx = frand(leaf_minx[l] + 1.0f, leaf_maxx[l] - 1.0f);
            float cy = frand(leaf_miny[l] + 1.0f, leaf_maxy[l] - 1.0f);
            float cz = frand(-10.0f, 10.0f);
            for (int k = 0; k < 3; ++k) {
                verts[idx * 3 + k] = { cx + frand(-1.0f, 1.0f), cy + frand(-1.0f, 1.0f), cz + frand(-1.0f, 1.0f) };
            }
            tris[idx].v.p = &verts[idx * 3];
            uint8_t fl = ((t & 3) == 0) ? 0x04u : 0x04u;
            if (t & 1) fl |= 0x02u;
            if (t + 1 < kTrisPerLeaf) fl |= 0x01u;
            if (t == 5) fl = (fl & ~0x04u); // filtered out
            tris[idx].flags = fl;
            tris[idx].matIndex = (uint16_t)idx;
        }
    }

    // Root splits X at leftValue=4.0, rightValue=0.0 (overlapping!)
    // Child 1 (left) splits X at leftValue=-1.0, rightValue=-2.0 -> leaf 0, leaf 1
    // Child 2 (right) splits X at leftValue=12.0, rightValue=10.0 -> leaf 2, leaf 3
    TestBranch branches[3];
    branches[0].leftInfo  = (2u) | (0u << 2) | (1u << 12);
    branches[0].rightInfo = (2u) | (0u << 2) | (2u << 12);
    branches[0].leftValue = 4.5f;
    branches[0].rightValue = -0.5f;

    branches[1].leftInfo  = (1u) | (0u << 2) | (0u << 12);
    branches[1].rightInfo = (1u) | (0u << 2) | ((uint32_t)kTrisPerLeaf << 12);
    branches[1].leftValue = -0.5f;
    branches[1].rightValue = -2.5f;

    branches[2].leftInfo  = (1u) | (0u << 2) | ((uint32_t)(2 * kTrisPerLeaf) << 12);
    branches[2].rightInfo = (1u) | (0u << 2) | ((uint32_t)(3 * kTrisPerLeaf) << 12);
    branches[2].leftValue = 12.5f;
    branches[2].rightValue = 9.5f;

    TestTree tree = { 3u, branches, (uint32_t)kTotalTris, tris.data() };

    // 1) Test 3000 random rays (half aimed across triangle centroids) against brute-force reference
    int ray_hits = 0;
    for (int i = 0; i < 3000; ++i) {
        float sx, sy, sz, ex, ey, ez;
        if (i & 1) {
            int ti = i % kTotalTris;
            const TestV3& a = tris[ti].v.p[0];
            const TestV3& b = tris[ti].v.p[1];
            const TestV3& c = tris[ti].v.p[2];
            float mx = (a.x + b.x + c.x) / 3.0f;
            float my = (a.y + b.y + c.y) / 3.0f;
            float mz = (a.z + b.z + c.z) / 3.0f;
            float ox = frand(-8.0f, 8.0f), oy = frand(-8.0f, 8.0f), oz = frand(-8.0f, 8.0f);
            sx = mx - ox; sy = my - oy; sz = mz - oz;
            ex = mx + ox; ey = my + oy; ez = mz + oz;
        } else {
            sx = frand(-25.0f, 25.0f); sy = frand(-12.0f, 12.0f); sz = frand(-12.0f, 12.0f);
            ex = frand(-25.0f, 25.0f); ey = frand(-12.0f, 12.0f); ez = frand(-12.0f, 12.0f);
        }
        float dx = ex - sx, dy = ey - sy, dz = ez - sz;

        float ref_best = 1.00002f;
        const TestTri* ref_tri = NULL;
        for (int ti = 0; ti < kTotalTris; ++ti) {
            if (!(tris[ti].flags & 0x04u)) continue;
            const TestV3& v0 = tris[ti].v.p[0];
            const TestV3& v1 = tris[ti].v.p[(tris[ti].flags & 2) ? 2 : 1];
            const TestV3& v2 = tris[ti].v.p[(tris[ti].flags & 2) ? 1 : 2];
            float t;
            if (ref_ray_tri(sx, sy, sz, dx, dy, dz, v0, v1, v2, t) && t < ref_best) {
                ref_best = t;
                ref_tri = &tris[ti];
            }
        }

        PspClumpRayHit fast = psp_clump_ray_nearest_hit<TestTree, TestBranch, TestTri>(
            &tree, 0x04u, sx, sy, sz, dx, dy, dz, 1);

        assert((ref_tri != NULL) == (fast.hit != 0));
        if (ref_tri) {
            ++ray_hits;
            assert(fabsf(fast.t - ref_best) < 1e-4f);
            float nlen = sqrtf(fast.normal.x * fast.normal.x + fast.normal.y * fast.normal.y + fast.normal.z * fast.normal.z);
            assert(fabsf(nlen - 1.0f) < 1e-4f);
        }
    }
    assert(ray_hits > 100);

    // 2) Test 2000 random spheres against brute-force reference
    int sphere_hits = 0;
    for (int i = 0; i < 2000; ++i) {
        float cx = frand(-22.0f, 22.0f), cy = frand(-11.0f, 11.0f), cz = frand(-11.0f, 11.0f);
        float r = frand(0.3f, 3.0f);

        float ref_best = 1e30f;
        int ref_cnt = 0;
        for (int ti = 0; ti < kTotalTris; ++ti) {
            if (!(tris[ti].flags & 0x04u)) continue;
            const TestV3& v0 = tris[ti].v.p[0];
            const TestV3& v1 = tris[ti].v.p[(tris[ti].flags & 2) ? 2 : 1];
            const TestV3& v2 = tris[ti].v.p[(tris[ti].flags & 2) ? 1 : 2];
            float d, tx, ty, tz;
            if (ref_sphere_tri(cx, cy, cz, r, v0, v1, v2, d, tx, ty, tz)) {
                ++ref_cnt;
                if (d < ref_best) ref_best = d;
            }
        }

        struct Collector {
            float best;
            int cnt;
            bool operator()(const TestTri*, const PspClumpSphereHit& h) {
                ++cnt;
                if (h.dist < best) best = h.dist;
                return true;
            }
        } col = { 1e30f, 0 };

        psp_clump_sphere_for_all_hits<TestTree, TestBranch, TestTri>(
            &tree, 0x04u, cx, cy, cz, r, col);

        assert(col.cnt == ref_cnt);
        if (ref_cnt > 0) {
            ++sphere_hits;
            assert(fabsf(col.best - ref_best) < 1e-4f);
        }
    }
    assert(sphere_hits > 100);

    // 3) Test psp_clump_shadow_ray_nearest_hit (with min_ny slope filter) against brute-force reference
    int sray_hits = 0;
    const float kMinShadowNy = 0.0871557f;
    for (int i = 0; i < 2000; ++i) {
        float sx, sy, sz, dx, dy, dz;
        if (i & 1) {
            int ti = i % kTotalTris;
            const TestV3& a = tris[ti].v.p[0];
            const TestV3& b = tris[ti].v.p[1];
            const TestV3& c = tris[ti].v.p[2];
            sx = (a.x + b.x + c.x) / 3.0f;
            sy = (a.y + b.y + c.y) / 3.0f + 5.0f;
            sz = (a.z + b.z + c.z) / 3.0f;
            dx = 0.0f;
            dy = -12.0f;
            dz = 0.0f;
        } else {
            sx = frand(-22.0f, 22.0f);
            sy = frand(2.0f, 12.0f);
            sz = frand(-10.0f, 10.0f);
            dx = frand(-2.0f, 2.0f);
            dy = -frand(8.0f, 22.0f);
            dz = frand(-2.0f, 2.0f);
        }

        float ref_best = 1.00002f;
        const TestTri* ref_tri = NULL;
        for (int ti = 0; ti < kTotalTris; ++ti) {
            if (!(tris[ti].flags & 0x04u)) continue;
            const TestV3& v0 = tris[ti].v.p[0];
            const TestV3& v1 = tris[ti].v.p[(tris[ti].flags & 2) ? 2 : 1];
            const TestV3& v2 = tris[ti].v.p[(tris[ti].flags & 2) ? 1 : 2];
            float t;
            if (!ref_ray_tri(sx, sy, sz, dx, dy, dz, v0, v1, v2, t)) continue;
            float e1x = v1.x - v0.x, e1y = v1.y - v0.y, e1z = v1.z - v0.z;
            float e2x = v2.x - v0.x, e2y = v2.y - v0.y, e2z = v2.z - v0.z;
            float nx = e1y * e2z - e1z * e2y;
            float ny = e1z * e2x - e1x * e2z;
            float nz = e1x * e2y - e1y * e2x;
            float n2 = nx * nx + ny * ny + nz * nz;
            if (n2 <= 1e-12f) continue;
            if ((ny / sqrtf(n2)) < kMinShadowNy) continue;
            if (t < ref_best) {
                ref_best = t;
                ref_tri = &tris[ti];
            }
        }

        PspClumpShadowRayHit sh = psp_clump_shadow_ray_nearest_hit<TestTree, TestBranch, TestTri>(
            &tree, 0x04u, sx, sy, sz, dx, dy, dz, kMinShadowNy);
        assert((ref_tri != NULL) == (sh.hit != 0));
        if (ref_tri) {
            ++sray_hits;
            assert(fabsf(sh.t - ref_best) < 1e-4f);
            assert(sh.normal.y >= kMinShadowNy - 1e-4f);
        }
    }
    assert(sray_hits > 50);

    // 4) Test psp_clump_box_for_all_shadow_tris (Y/slope/XZ filters + early stop)
    int sbox_hits = 0;
    const float kMinBoxNy = 0.42f;
    for (int i = 0; i < 400; ++i) {
        float bx = frand(-18.0f, 18.0f), by = frand(-8.0f, 8.0f), bz = frand(-8.0f, 8.0f);
        float rx = frand(0.5f, 4.0f), ry = frand(0.5f, 3.0f), rz = frand(0.5f, 4.0f);
        int ref_cnt = 0;
        unsigned ref_rej = 0;
        for (int ti = 0; ti < kTotalTris; ++ti) {
            if (!(tris[ti].flags & 0x04u)) continue;
            const TestV3& v0 = tris[ti].v.p[0];
            const TestV3& v1 = tris[ti].v.p[(tris[ti].flags & 2) ? 2 : 1];
            const TestV3& v2 = tris[ti].v.p[(tris[ti].flags & 2) ? 1 : 2];
            float ymin = fminf(v0.y, fminf(v1.y, v2.y));
            float ymax = fmaxf(v0.y, fmaxf(v1.y, v2.y));
            if (ymax < by - ry || ymin > by + ry) continue;
            float e1x = v1.x - v0.x, e1y = v1.y - v0.y, e1z = v1.z - v0.z;
            float e2x = v2.x - v0.x, e2y = v2.y - v0.y, e2z = v2.z - v0.z;
            float nx = e1y * e2z - e1z * e2y;
            float ny = e1z * e2x - e1x * e2z;
            float nz = e1x * e2y - e1y * e2x;
            float n2 = nx * nx + ny * ny + nz * nz;
            if (n2 <= 1e-12f || (ny / sqrtf(n2)) < kMinBoxNy) continue;
            float xmin = fminf(v0.x, fminf(v1.x, v2.x));
            float xmax = fmaxf(v0.x, fmaxf(v1.x, v2.x));
            float zmin = fminf(v0.z, fminf(v1.z, v2.z));
            float zmax = fmaxf(v0.z, fmaxf(v1.z, v2.z));
            if (xmax < bx - rx || xmin > bx + rx || zmax < bz - rz || zmin > bz + rz) {
                ++ref_rej;
                continue;
            }
            ++ref_cnt;
        }
        struct ShadowBoxCol {
            int cnt;
            int limit;
            bool operator()(float, float, float, float, float, float, float, float, float,
                            float nx, float ny, float nz) {
                float len = sqrtf(nx * nx + ny * ny + nz * nz);
                assert(fabsf(len - 1.0f) < 1e-4f && ny >= 0.419f);
                ++cnt;
                return cnt < limit;
            }
        } scol = { 0, 1000 };
        unsigned rej = 0;
        psp_clump_box_for_all_shadow_tris<TestTree, TestBranch, TestTri>(
            &tree, 0x04u, bx - rx, by - ry, bz - rz, bx + rx, by + ry, bz + rz,
            bx - rx, bx + rx, bz - rz, bz + rz, true, kMinBoxNy, &rej, scol);
        assert(scol.cnt == ref_cnt);
        if (ref_cnt > 0) ++sbox_hits;
        if (ref_cnt >= 3) {
            ShadowBoxCol slim = { 0, 2 };
            psp_clump_box_for_all_shadow_tris<TestTree, TestBranch, TestTri>(
                &tree, 0x04u, bx - rx, by - ry, bz - rz, bx + rx, by + ry, bz + rz,
                bx - rx, bx + rx, bz - rz, bz + rz, true, kMinBoxNy, NULL, slim);
            assert(slim.cnt == 2);
        }
    }
    assert(sbox_hits > 20);

    // 5) Test psp_skin_bounds batch helpers
    uint8_t b0[3] = { 0, 2, 5 };
    assert(psp_skin_batch_bone_mask(b0, 3) == ((1ULL << 0) | (1ULL << 2) | (1ULL << 5)));
    struct FastPl { float x, y, z, d, ax, ay, az; };
    FastPl pl[6] = {
        { 0, 0, 1, -1.0f, 0, 0, 1 },   // near: z >= 1
        { 0, 0, -1, 100.0f, 0, 0, 1 }, // far: z <= 100
        { 1, 0, 0, 10.0f, 1, 0, 0 },   // left: x >= -10
        { -1, 0, 0, 10.0f, 1, 0, 0 },  // right: x <= 10
        { 0, 1, 0, 10.0f, 0, 1, 0 },   // bottom: y >= -10
        { 0, -1, 0, 10.0f, 0, 1, 0 },  // top: y <= 10
    };
    assert(!psp_skin_aabb_outside_frustum(pl, 0, 0, 5, 1, 1, 1));
    assert(psp_skin_aabb_outside_frustum(pl, 0, 0, -5, 1, 1, 1));
    assert(psp_skin_aabb_guard_mask(pl, 0, 0, 5, 1, 1, 1) == 0u);
    assert(psp_skin_aabb_guard_mask(pl, 0, 0, 1.5f, 1, 1, 1) == 1u); // straddles near (plane 0)
    assert(psp_skin_aabb_guard_mask(pl, 10.5f, 0, 5, 1, 1, 1) == (1u << 3)); // straddles right (plane 3)

    printf("OK ray_hits=%d sphere_hits=%d\n", ray_hits, sphere_hits);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as td:
            cpp = Path(td) / "test_clump.cpp"
            exe = Path(td) / "test_clump"
            cpp.write_text(src, encoding="utf-8")
            inc = str(ROOT / "src" / "port" / "include")
            compiler = "g++"
            cmd = [
                compiler, "-std=c++11", "-O2", "-Wall", "-Wextra",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                f"-I{inc}", str(cpp), "-o", str(exe), "-lm"
            ]
            if os.name == "nt":
                # Run via WSL where g++ + ASan/UBSan is guaranteed installed.
                wsl_inc = "/mnt/" + inc[0].lower() + inc[2:].replace("\\", "/")
                wsl_cpp = "/mnt/" + str(cpp)[0].lower() + str(cpp)[2:].replace("\\", "/")
                wsl_exe = "/tmp/test_clump_collide_asan"
                subprocess.run(
                    ["wsl", "-d", "Ubuntu", "--", "g++", "-std=c++11", "-O2", "-Wall", "-Wextra",
                     "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                     f"-I{wsl_inc}", wsl_cpp, "-o", wsl_exe, "-lm"],
                    check=True,
                )
                out = subprocess.check_output(["wsl", "-d", "Ubuntu", "--", wsl_exe], text=True)
            else:
                subprocess.run(cmd, check=True)
                out = subprocess.check_output([str(exe)], text=True)
            self.assertIn("OK ray_hits=", out)


if __name__ == "__main__":
    unittest.main()
