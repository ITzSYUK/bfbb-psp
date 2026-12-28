"""Regression & C++98 ASan/UBSan tests for JF04 King Jellyfish boss optimizations."""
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


class TestJf04BossOptimizations(unittest.TestCase):
    def test_auto_bsp_and_skin_split_asan(self) -> None:
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")

        code = r'''
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define PSP_AUTO_BSP_NO_RW_HEADERS
typedef uint8_t  RwUInt8;
typedef uint16_t RwUInt16;
typedef uint32_t RwUInt32;
typedef int32_t  RwInt32;
typedef float    RwReal;
struct RwV3d { float x, y, z; };
struct RpTriangle { uint16_t vertIndex[3]; uint16_t matIndex; };
struct RpCollBSPBranchNode {
    uint8_t rightType;
    uint8_t leftType;
    uint16_t type;
    uint16_t rightNode;
    uint16_t leftNode;
    float leftValue;
    float rightValue;
};
struct RpCollBSPLeafNode {
    uint16_t firstPolygon;
    uint16_t numPolygons;
};
struct RpCollBSPTree {
    uint32_t numLeafNodes;
    RpCollBSPBranchNode* branchNodes;
    RpCollBSPLeafNode* leafNodes;
};
struct RpCollisionData {
    uint32_t flags;
    RpCollBSPTree* tree;
    int32_t numTriangles;
    uint16_t* triangleMap;
};

#include "psp_auto_bsp.h"
#include "psp_skin_split.h"
#include "psp_skin_bounds.h"

struct TestVec4 { float x, y, z, w; };
struct TestMat4 { TestVec4 x, y, z, w; };

static void* test_alloc(size_t n) { return malloc(n); }
static void  test_free(void* p)   { free(p); }

static void free_colldata(RpCollisionData* cd) {
    if (!cd) return;
    if (cd->tree) {
        free(cd->tree->branchNodes);
        free(cd->tree->leafNodes);
        free(cd->tree);
    }
    free(cd->triangleMap);
    free(cd);
}

// Mirror rw_collision.cpp bsp_traverse_aabb for verification
static int query_bsp_aabb(const RpCollisionData* cd, const float bmin[3], const float bmax[3],
                          uint8_t* visited_tris, int num_tris)
{
    const RpCollBSPTree* tree = cd->tree;
    const RwUInt16* tmap = cd->triangleMap;
    struct SNode { uint8_t type; uint16_t idx; };
    SNode stack[64];
    int sp = 0;
    SNode cur = { (uint8_t)(tree->branchNodes ? 2 : 1), 0 };
    int tested = 0;
    for (;;) {
        if (cur.type == 1) {
            const RpCollBSPLeafNode& leaf = tree->leafNodes[cur.idx];
            for (uint32_t k = leaf.firstPolygon; k < (uint32_t)leaf.firstPolygon + leaf.numPolygons; ++k) {
                int ti = (int)tmap[k];
                assert(ti >= 0 && ti < num_tris);
                visited_tris[ti] = 1;
                ++tested;
            }
            if (sp == 0) break;
            cur = stack[--sp];
        } else {
            const RpCollBSPBranchNode& br = tree->branchNodes[cur.idx];
            const int axis = (int)(br.type >> 2);
            assert(axis >= 0 && axis <= 2);
            const bool go_l = (bmin[axis] <= br.leftValue);
            const bool go_r = (bmax[axis] >= br.rightValue);
            if (go_l && go_r) {
                assert(sp < 64);
                stack[sp].type = br.rightType;
                stack[sp].idx = br.rightNode;
                ++sp;
                cur.type = br.leftType;
                cur.idx = br.leftNode;
            } else if (go_l) {
                cur.type = br.leftType;
                cur.idx = br.leftNode;
            } else if (go_r) {
                cur.type = br.rightType;
                cur.idx = br.rightNode;
            } else {
                if (sp == 0) break;
                cur = stack[--sp];
            }
        }
    }
    return tested;
}

static bool tri_overlaps_aabb(const RpTriangle& t, const RwV3d* verts, const float bmin[3], const float bmax[3])
{
    float mn[3] = { 1e30f, 1e30f, 1e30f };
    float mx[3] = { -1e30f, -1e30f, -1e30f };
    for (int c = 0; c < 3; ++c) {
        const RwV3d& v = verts[t.vertIndex[c]];
        if (v.x < mn[0]) mn[0] = v.x;
        if (v.x > mx[0]) mx[0] = v.x;
        if (v.y < mn[1]) mn[1] = v.y;
        if (v.y > mx[1]) mx[1] = v.y;
        if (v.z < mn[2]) mn[2] = v.z;
        if (v.z > mx[2]) mx[2] = v.z;
    }
    return !(mx[0] < bmin[0] || mn[0] > bmax[0] ||
             mx[1] < bmin[1] || mn[1] > bmax[1] ||
             mx[2] < bmin[2] || mn[2] > bmax[2]);
}

int main() {
    // =========================================================================
    // 1. Test psp_auto_bsp.h on a 1,600-triangle cylindrical shower curtain mesh
    // =========================================================================
    {
        const int segs = 80;
        const int rings = 10;
        const int num_verts = segs * (rings + 1);
        const int num_tris = segs * rings * 2; // 1600 tris
        RwV3d* verts = (RwV3d*)malloc((size_t)num_verts * sizeof(RwV3d));
        RpTriangle* tris = (RpTriangle*)malloc((size_t)num_tris * sizeof(RpTriangle));
        const float radius = 15.0f;
        for (int r = 0; r <= rings; ++r) {
            float y = (float)r * 1.2f;
            for (int s = 0; s < segs; ++s) {
                float ang = (2.0f * 3.14159265f * (float)s) / (float)segs;
                int vi = r * segs + s;
                verts[vi].x = cosf(ang) * radius;
                verts[vi].y = y;
                verts[vi].z = sinf(ang) * radius;
            }
        }
        int ti = 0;
        for (int r = 0; r < rings; ++r) {
            for (int s = 0; s < segs; ++s) {
                int s1 = (s + 1) % segs;
                uint16_t a = (uint16_t)(r * segs + s);
                uint16_t b = (uint16_t)(r * segs + s1);
                uint16_t c = (uint16_t)((r + 1) * segs + s);
                uint16_t d = (uint16_t)((r + 1) * segs + s1);
                tris[ti].vertIndex[0] = a; tris[ti].vertIndex[1] = b; tris[ti].vertIndex[2] = c; tris[ti].matIndex = 0; ++ti;
                tris[ti].vertIndex[0] = b; tris[ti].vertIndex[1] = d; tris[ti].vertIndex[2] = c; tris[ti].matIndex = 0; ++ti;
            }
        }
        assert(ti == num_tris);

        PspAutoBspScratch* scratch = (PspAutoBspScratch*)malloc(sizeof(PspAutoBspScratch));
        RpCollisionData* cd = psp_auto_bsp_build(tris, num_tris, verts, num_verts, scratch, test_alloc, test_free);
        assert(cd != NULL);
        assert(cd->tree != NULL);
        assert(cd->tree->numLeafNodes >= 32 && cd->tree->numLeafNodes <= PSP_AUTO_BSP_MAX_LEAVES);

        // Verify every triangle appears exactly once in triangleMap
        uint8_t* seen = (uint8_t*)calloc((size_t)num_tris, 1);
        for (uint32_t li = 0; li < cd->tree->numLeafNodes; ++li) {
            const RpCollBSPLeafNode& lf = cd->tree->leafNodes[li];
            for (uint32_t k = lf.firstPolygon; k < (uint32_t)lf.firstPolygon + lf.numPolygons; ++k) {
                uint16_t id = cd->triangleMap[k];
                assert(id < num_tris && seen[id] == 0);
                seen[id] = 1;
            }
        }
        for (int i = 0; i < num_tris; ++i) assert(seen[i] == 1);

        // Verify pre-order branch numbering and valid node types
        const uint32_t nb = cd->tree->numLeafNodes - 1u;
        for (uint32_t bi = 0; bi < nb; ++bi) {
            const RpCollBSPBranchNode& br = cd->tree->branchNodes[bi];
            assert(br.type == 0 || br.type == 4 || br.type == 8);
            assert(br.leftType == 1 || br.leftType == 2);
            assert(br.rightType == 1 || br.rightType == 2);
            if (br.leftType == 2) assert(br.leftNode > bi && br.leftNode < nb);
            if (br.rightType == 2) assert(br.rightNode > bi && br.rightNode < nb);
        }

        // Player standing inside empty center of arena: must prune >95% of triangles!
        uint8_t* vis = (uint8_t*)calloc((size_t)num_tris, 1);
        {
            const float bmin[3] = { -1.0f, 0.5f, -1.0f };
            const float bmax[3] = {  1.0f, 2.5f,  1.0f };
            int tested = query_bsp_aabb(cd, bmin, bmax, vis, num_tris);
            assert(tested < 80); // <5% of 1600 tris!
        }

        // Exhaustive check: 40 queries around the wall + interior must never miss any overlapping tri
        for (int q = 0; q < 40; ++q) {
            float ang = (2.0f * 3.14159265f * (float)q) / 40.0f;
            float r = (q & 1) ? 15.0f : 6.0f;
            float cx = cosf(ang) * r, cy = (float)(q % 10), cz = sinf(ang) * r;
            const float bmin[3] = { cx - 0.8f, cy - 0.8f, cz - 0.8f };
            const float bmax[3] = { cx + 0.8f, cy + 0.8f, cz + 0.8f };
            memset(vis, 0, (size_t)num_tris);
            int tested = query_bsp_aabb(cd, bmin, bmax, vis, num_tris);
            assert(tested < 220);
            for (int i = 0; i < num_tris; ++i) {
                if (tri_overlaps_aabb(tris[i], verts, bmin, bmax)) {
                    assert(vis[i] == 1);
                }
            }
        }

        // Animated deformation + O(N) refit: move/stretch vertices and verify 0 missed triangles!
        for (int i = 0; i < num_verts; ++i) {
            verts[i].x = verts[i].x * 1.35f + 22.0f;
            verts[i].y = verts[i].y * 0.80f - 4.0f;
            verts[i].z = verts[i].z * 1.25f - 17.0f;
        }
        psp_auto_bsp_refit(cd, tris, num_tris, verts, num_verts, scratch);
        for (int q = 0; q < 30; ++q) {
            float ang = (2.0f * 3.14159265f * (float)q) / 30.0f;
            float cx = cosf(ang) * 15.0f * 1.35f + 22.0f;
            float cy = (float)(q % 10) * 0.80f - 4.0f;
            float cz = sinf(ang) * 15.0f * 1.25f - 17.0f;
            const float bmin[3] = { cx - 1.0f, cy - 1.0f, cz - 1.0f };
            const float bmax[3] = { cx + 1.0f, cy + 1.0f, cz + 1.0f };
            memset(vis, 0, (size_t)num_tris);
            int tested = query_bsp_aabb(cd, bmin, bmax, vis, num_tris);
            assert(tested < 260);
            for (int i = 0; i < num_tris; ++i) {
                if (tri_overlaps_aabb(tris[i], verts, bmin, bmax)) {
                    assert(vis[i] == 1);
                }
            }
        }

        free(vis);
        free(seen);
        free_colldata(cd);
        free(scratch);
        free(tris);
        free(verts);
    }

    // =========================================================================
    // 2. Test psp_skin_split.h on a 1,344-tri 1-batch 2-bone ring (W8 format)
    // =========================================================================
    {
        const unsigned nb = 2u;
        const unsigned w_bytes = psp_skin_w8_tail_off(nb); // 4B
        const unsigned stride = 24u + w_bytes;             // 28B
        const unsigned segs = 64u, rings = 10u;            // 1280 tris
        const unsigned vcount = segs * (rings + 1u);
        const unsigned tcount = segs * rings * 2u;
        const unsigned icount = tcount * 3u;
        const size_t vbytes = (size_t)vcount * stride;
        const size_t ibytes = (size_t)icount * sizeof(uint16_t);
        uint8_t* payload = (uint8_t*)calloc(vbytes + ibytes + 16u, 1);

        for (unsigned r = 0; r <= rings; ++r) {
            for (unsigned s = 0; s < segs; ++s) {
                float ang = (2.0f * 3.14159265f * (float)s) / (float)segs;
                unsigned vi = r * segs + s;
                uint8_t* vp = payload + (size_t)vi * stride;
                // Mix weights between bone slot 0 and slot 1
                uint8_t w0 = (uint8_t)((s & 1u) ? 96u : 128u);
                vp[0] = w0;
                vp[1] = (uint8_t)(128u - w0);
                float* xyz = (float*)(vp + w_bytes + 12u);
                xyz[0] = cosf(ang) * 14.0f;
                xyz[1] = (float)r * 1.0f;
                xyz[2] = sinf(ang) * 14.0f;
            }
        }
        uint16_t* ibuf = (uint16_t*)(payload + vbytes);
        unsigned k = 0;
        for (unsigned r = 0; r < rings; ++r) {
            for (unsigned s = 0; s < segs; ++s) {
                unsigned s1 = (s + 1u) % segs;
                uint16_t a = (uint16_t)(r * segs + s);
                uint16_t b = (uint16_t)(r * segs + s1);
                uint16_t c = (uint16_t)((r + 1u) * segs + s);
                uint16_t d = (uint16_t)((r + 1u) * segs + s1);
                ibuf[k++] = a; ibuf[k++] = b; ibuf[k++] = c;
                ibuf[k++] = b; ibuf[k++] = d; ibuf[k++] = c;
            }
        }
        assert(k == icount);

        PspSkinHwBatch parent;
        memset(&parent, 0, sizeof(parent));
        parent.first = 0u;
        parent.count = icount;
        parent.material = 0u;
        parent.vertex_offset = 0u;
        parent.index_offset = (uint32_t)vbytes;
        parent.vertex_count = vcount;
        parent.bone_count = (uint8_t)nb;
        parent.bones[0] = 2u;
        parent.bones[1] = 3u;

        PspSkinSplitBatch* sbatches = NULL;
        uint32_t scount = 0u;
        uint16_t* sindices = NULL;
        uint32_t total_idx = 0u;
        bool ok = psp_skin_split_build(&parent, 1u, payload, true,
                                       test_alloc, test_free,
                                       &sbatches, &scount, &sindices, &total_idx);
        assert(ok);
        assert(scount >= 4u && scount <= 16u);
        assert(total_idx == icount);

        // Verify triangle count preserved & conservative animated AABB encloses all skinned verts
        TestMat4 bmats[8];
        memset(bmats, 0, sizeof(bmats));
        // Bone 2: rotate 30 deg around Y + translate (+2, +1, -3)
        float c30 = cosf(0.5235987f), s30 = sinf(0.5235987f);
        bmats[2].x.x =  c30; bmats[2].x.z = -s30;
        bmats[2].y.y = 1.0f;
        bmats[2].z.x =  s30; bmats[2].z.z =  c30;
        bmats[2].w.x =  2.0f; bmats[2].w.y = 1.0f; bmats[2].w.z = -3.0f; bmats[2].w.w = 1.0f;
        // Bone 3: scale 1.1 + translate (-1, +2, +1)
        bmats[3].x.x = 1.1f; bmats[3].y.y = 1.1f; bmats[3].z.z = 1.1f;
        bmats[3].w.x = -1.0f; bmats[3].w.y = 2.0f; bmats[3].w.z = 1.0f; bmats[3].w.w = 1.0f;

        uint32_t sum_idx = 0u;
        unsigned behind_cam_culled = 0u;
        for (uint32_t si = 0u; si < scount; ++si) {
            const PspSkinSplitBatch& sb = sbatches[si];
            assert(sb.parent_batch == 0u);
            assert(sb.index_count > 0u && (sb.index_count % 3u) == 0u);
            sum_idx += sb.index_count;

            float acx, acy, acz, aex, aey, aez;
            assert(psp_skin_split_animated_aabb(sb, bmats, 8u, acx, acy, acz, aex, aey, aez));
            // Check camera at origin looking +Z: slices wholly at z < -1 must be behind near plane
            if (acz + aez < -0.5f) ++behind_cam_culled;

            for (uint32_t q = 0u; q < sb.index_count; ++q) {
                uint16_t vi = sindices[sb.index_start + q];
                const uint8_t* vp = payload + (size_t)vi * stride;
                const float* xyz = (const float*)(vp + w_bytes + 12u);
                float wf0 = (float)vp[0] * (1.0f / 128.0f);
                float wf1 = (float)vp[1] * (1.0f / 128.0f);
                float sx = wf0 * (bmats[2].x.x*xyz[0] + bmats[2].y.x*xyz[1] + bmats[2].z.x*xyz[2] + bmats[2].w.x)
                         + wf1 * (bmats[3].x.x*xyz[0] + bmats[3].y.x*xyz[1] + bmats[3].z.x*xyz[2] + bmats[3].w.x);
                float sy = wf0 * (bmats[2].x.y*xyz[0] + bmats[2].y.y*xyz[1] + bmats[2].z.y*xyz[2] + bmats[2].w.y)
                         + wf1 * (bmats[3].x.y*xyz[0] + bmats[3].y.y*xyz[1] + bmats[3].z.y*xyz[2] + bmats[3].w.y);
                float sz = wf0 * (bmats[2].x.z*xyz[0] + bmats[2].y.z*xyz[1] + bmats[2].z.z*xyz[2] + bmats[2].w.z)
                         + wf1 * (bmats[3].x.z*xyz[0] + bmats[3].y.z*xyz[1] + bmats[3].z.z*xyz[2] + bmats[3].w.z);
                assert(sx >= acx - aex - 1e-4f && sx <= acx + aex + 1e-4f);
                assert(sy >= acy - aey - 1e-4f && sy <= acy + aey + 1e-4f);
                assert(sz >= acz - aez - 1e-4f && sz <= acz + aez + 1e-4f);
            }
        }
        assert(sum_idx == icount);
        assert(behind_cam_culled >= 2u); // Significant portion behind camera is culled!

        // Small batch (<= 256 tris) must not allocate split buffers
        PspSkinHwBatch small_b = parent;
        small_b.count = 120u * 3u;
        assert(!psp_skin_needs_spatial_split(&small_b, 1u));

        free(sbatches);
        free(sindices);
        free(payload);
    }

    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "jf04_boss_opt.cpp"
            exe = Path(tmp) / "jf04_boss_opt"
            src.write_text(code, encoding="utf-8")
            res = subprocess.run(
                [
                    "g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined",
                    f"-I{ROOT / 'src/port/include'}",
                    str(src), "-o", str(exe),
                ],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)

    def test_engine_patches_xcollide_kingjelly_lightning(self) -> None:
        if not SRC_ROOT.is_dir():
            self.skipTest("external/bfbb-zcanann not cloned")
        # 1. xCollide.cpp auto-BSP + anim_coll epoch
        xc_rel = "src/SB/Core/x/xCollide.cpp"
        xc_cooked = build_port.normalize_source_text(xc_rel, (SRC_ROOT / xc_rel).read_text(encoding="utf-8"))
        for needle in (
            'extern "C" void psp_rw_ensure_coll_bsp(RpGeometry* geom);',
            "psp_rw_ensure_coll_bsp(geom);",
            "psp_rw_bump_anim_coll_epoch();",
        ):
            self.assertIn(needle, xc_cooked)
        self.assertEqual(build_port.normalize_source_text(xc_rel, xc_cooked), xc_cooked)

        # 2. zNPCTypeKingJelly.cpp spawn/zap/ring particle caps
        kj_rel = "src/SB/Game/zNPCTypeKingJelly.cpp"
        kj_cooked = build_port.normalize_source_text(kj_rel, (SRC_ROOT / kj_rel).read_text(encoding="utf-8"))
        for needle in (
            "xpow(tweak.vel_decay, dt * 60.0f)",
            "if (total > 48) total = 48;",
            "psp_spawn_cfg.rate.val[0] > 240.0f",
            "spawn_emitter->group->m_num_of_particles >= 160",
            "zap_emitter->group->m_num_of_particles >= 120",
            "if (total > 8) total = 8;",
        ):
            self.assertIn(needle, kj_cooked, f"Missing expected patch in {kj_rel}")
        self.assertEqual(build_port.normalize_source_text(kj_rel, kj_cooked), kj_cooked)

        # 3. zLightning.cpp adaptive LOD for dense lightning scenes
        zl_rel = "src/SB/Game/zLightning.cpp"
        zl_cooked = build_port.normalize_source_text(zl_rel, (SRC_ROOT / zl_rel).read_text(encoding="utf-8"))
        for needle in (
            "static S32 s_psp_vis_lightning_count = 0;",
            "s_psp_vis_lightning_count >= 10 && pstep < (1.0f / 8.0f)",
            "if (s_psp_vis_lightning_count < 14)",
            "if (s_psp_vis_lightning_count >= 12)",
            "s_psp_vis_lightning_count = psp_vis_cnt;",
        ):
            self.assertIn(needle, zl_cooked, f"Missing expected patch in {zl_rel}")
        self.assertEqual(build_port.normalize_source_text(zl_rel, zl_cooked), zl_cooked)


if __name__ == "__main__":
    unittest.main()
