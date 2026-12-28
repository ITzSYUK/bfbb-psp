"""Host ASan/UBSan equivalence tests for Phase 1.2 iCollide.cpp & rw_collision.cpp."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

STUB_HEADERS = {
    "rwplcore.h": """#pragma once
#include <stdint.h>
typedef int32_t RwInt32;
typedef uint32_t RwUInt32;
typedef int16_t RwInt16;
typedef uint16_t RwUInt16;
typedef int8_t RwInt8;
typedef uint8_t RwUInt8;
typedef float RwReal;
typedef int32_t RwBool;
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
struct RwV3d { RwReal x, y, z; };
struct RwSphere { RwV3d center; RwReal radius; };
struct RwBBox { RwV3d sup; RwV3d inf; };
struct RwLine { RwV3d start; RwV3d end; };
struct RwMatrix { RwV3d right; RwUInt32 flags; RwV3d up; RwUInt32 pad1; RwV3d at; RwUInt32 pad2; RwV3d pos; RwUInt32 pad3; };
struct RwRGBA { RwUInt8 red, green, blue, alpha; };
struct RwObject { RwUInt8 type; RwUInt8 subType; RwUInt8 flags; RwUInt8 privateFlags; void* parent; };
struct RwObjectHasFrame { RwObject object; };
struct RwFrame { RwObject object; RwMatrix modelling; RwMatrix ltm; };
struct RwRaster { int dummy; };
struct RwTexture { RwRaster* raster; };
struct RwCamera { int dummy; };
enum RwFrustumTestResult { rwSPHEREINSIDE, rwSPHEREBOUNDARY, rwSPHEREOUTSIDE };
struct RxPipeline { int dummy; };
struct RwIm2DVertex { int dummy; };
typedef uint16_t RwImVertexIndex;
typedef int RwRenderState;
typedef int RwPrimitiveType;
struct RwMatrixWeights { RwReal w0, w1, w2, w3; };
#ifdef __cplusplus
extern "C" {
#endif
static inline RwMatrix* RwFrameGetLTM(RwFrame* frame) { return &frame->ltm; }
#ifdef __cplusplus
}
#endif
""",
    "rwcore.h": "#pragma once\n#include <rwplcore.h>\n",
    "rpworld.h": """#pragma once
#include <rwplcore.h>
struct RpTriangle { RwUInt16 vertIndex[3]; RwUInt16 matIndex; };
struct RpMorphTarget { RwSphere boundingSphere; RwV3d* verts; RwV3d* normals; };
struct RpGeometry {
    RwObject object;
    RwInt32 numTriangles;
    RwInt32 numVertices;
    RpTriangle* triangles;
    RpMorphTarget* morphTarget;
};
struct RpAtomic {
    RwObjectHasFrame object;
    RpGeometry* geometry;
    RwSphere boundingSphere;
};
struct RpMaterial { RwTexture* texture; RwRGBA color; };
struct RpClump { int dummy; };
struct RpWorld { int dummy; };
struct RpWorldSector { int dummy; };
""",
    "rpskin.h": "#pragma once\n#include <rpworld.h>\n",
    "rphanim.h": "#pragma once\n#include <rpworld.h>\nstruct RpHAnimHierarchy { int dummy; };\n",
    "rpmatfx.h": "#pragma once\n#include <rpworld.h>\ntypedef int RpMatFXMaterialFlags;\n",
    "rpcollbsptree.h": """#pragma once
#include <rwplcore.h>
struct RpCollBSPBranchNode {
    RwUInt16 type;
    RwUInt8 leftType;
    RwUInt8 rightType;
    RwUInt16 leftNode;
    RwUInt16 rightNode;
    RwReal leftValue;
    RwReal rightValue;
};
struct RpCollBSPLeafNode {
    RwUInt16 numPolygons;
    RwUInt16 firstPolygon;
};
struct RpCollBSPTree {
    RwUInt32 numLeafNodes;
    RpCollBSPBranchNode* branchNodes;
    RpCollBSPLeafNode* leafNodes;
    RwBBox bbox;
};
""",
    "rpcollis.h": """#pragma once
#include <rpworld.h>
#include <rpcollbsptree.h>
enum RpIntersectType {
    rpINTERSECTNONE = 0,
    rpINTERSECTLINE = 1,
    rpINTERSECTPOINT = 2,
    rpINTERSECTSPHERE = 3,
    rpINTERSECTBOX = 4,
    rpINTERSECTATOMIC = 5
};
union RpIntersectData {
    RwLine line;
    RwV3d point;
    RwSphere sphere;
    RwBBox box;
    void* object;
};
struct RpIntersection {
    RpIntersectData t;
    RpIntersectType type;
};
struct RpCollisionTriangle {
    RwV3d normal;
    RwV3d point;
    RwInt32 index;
    RwV3d* vertices[3];
};
struct RpCollisionData {
    RpCollBSPTree* tree;
    RwUInt16* triangleMap;
};
typedef RpCollisionTriangle* (*RpIntersectionCallBackGeometryTriangle)(
    RpIntersection* intersection, RpCollisionTriangle* collTriangle, RwReal distance, void* data);
typedef RpCollisionTriangle* (*RpIntersectionCallBackWorldTriangle)(
    RpIntersection* intersection, RpWorldSector* sector, RpCollisionTriangle* collTriangle, RwReal distance, void* data);
#ifdef __cplusplus
extern "C" {
#endif
extern RwInt32 _rpCollisionGeometryDataOffset;
#define RpCollisionGeometryGetData(g) (*(RpCollisionData**)((RwUInt8*)(g) + _rpCollisionGeometryDataOffset))
RpWorld* RpCollisionWorldForAllIntersections(RpWorld* world, RpIntersection* intersection,
                                             RpIntersectionCallBackWorldTriangle callBack, void* data);
RpAtomic* RpAtomicForAllIntersections(RpAtomic* atomic, RpIntersection* intersection,
                                      RpIntersectionCallBackGeometryTriangle callBack, void* data);
#ifdef __cplusplus
}
#endif
""",
    "rtintsec.h": """#pragma once
#include <rwplcore.h>
#ifdef __cplusplus
extern "C" {
#endif
RwBool RtIntersectionSphereTriangle(RwSphere* sphere, RwV3d* v0, RwV3d* v1, RwV3d* v2,
                                    RwV3d* normal, RwReal* distance);
RwBool RtIntersectionBBoxTriangle(RwBBox* box, RwV3d* v0, RwV3d* v1, RwV3d* v2);
#ifdef __cplusplus
}
#endif
""",
}


class CollideOptimTests(unittest.TestCase):
    def test_sphere_triangle_and_icollide_equivalence_under_sanitizers(self):
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")

        icollide_src = (ROOT / "src/port/Core/psp/iCollide.cpp").read_text(encoding="utf-8")
        start_marker = "enum Dimension"
        end_marker = "RpCollisionTriangle* sphereHitsEnv3CB("
        s_idx = icollide_src.index(start_marker)
        e_idx = icollide_src.index(end_marker, s_idx)
        icollide_slice = icollide_src[s_idx:e_idx]

        # Stub out external RW hooks used by rw_collision.cpp (unused in RtIntersectionSphereTriangle).
        driver_code = r'''
#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "rw_psp_internal.h"
#include "rpcollis.h"
#include "rtintsec.h"

extern "C" {
RwInt32 _rpCollisionGeometryDataOffset = (RwInt32)offsetof(PspGeometryWrap, coll_data);
}
static inline RwMatrix* test_RwFrameGetLTM_dummy(RwFrame* f) { return f ? &f->ltm : 0; }

#include "rw_collision.cpp"

typedef int32_t S32;
typedef uint32_t U32;
typedef float F32;
#define FLOAT_MAX 1e38f

struct xVec3 { F32 x, y, z; };
static inline F32 xVec3Dot(const xVec3* a, const xVec3* b) { return a->x*b->x + a->y*b->y + a->z*b->z; }
static inline void xVec3Sub(xVec3* o, const xVec3* a, const xVec3* b) { o->x = a->x-b->x; o->y = a->y-b->y; o->z = a->z-b->z; }
static inline void xVec3Copy(xVec3* o, const xVec3* a) { *o = *a; }
static inline void xVec3SMul(xVec3* o, const xVec3* a, F32 s) { o->x = a->x*s; o->y = a->y*s; o->z = a->z*s; }
static inline void xVec3AddTo(xVec3* o, const xVec3* a) { o->x += a->x; o->y += a->y; o->z += a->z; }
static inline F32 xVec3Length2(const xVec3* a) { return a->x*a->x + a->y*a->y + a->z*a->z; }

// Exact live code from src/port/Core/psp/iCollide.cpp:
''' + icollide_slice + r'''

// Reference pre-optimization versions (with division + without early-out):
static S32 ref_point_within_triangle(const xVec3* pt, xVec3* const* tri, const xVec3* normal)
{
    F32 absX = fabsf(normal->x);
    F32 absY = fabsf(normal->y);
    F32 absZ = fabsf(normal->z);
    Dimension dim = (absZ > absY) ? ((absZ > absX) ? ZDIM : XDIM)
                                  : ((absY > absX) ? YDIM : XDIM);
    S32 inside = 0;
    for (S32 i = 0, j = 2; i < 3; j = i++)
    {
        if (dim == XDIM)
        {
            if (((tri[i]->y <= pt->y && pt->y < tri[j]->y) ||
                 (tri[j]->y <= pt->y && pt->y < tri[i]->y)) &&
                (pt->z < tri[i]->z + ((pt->y - tri[i]->y) * (tri[j]->z - tri[i]->z)) /
                                         (tri[j]->y - tri[i]->y)))
                inside = !inside;
        }
        else if (dim == YDIM)
        {
            if (((tri[i]->z <= pt->z && pt->z < tri[j]->z) ||
                 (tri[j]->z <= pt->z && pt->z < tri[i]->z)) &&
                (pt->x < tri[i]->x + ((pt->z - tri[i]->z) * (tri[j]->x - tri[i]->x)) /
                                         (tri[j]->z - tri[i]->z)))
                inside = !inside;
        }
        else
        {
            if (((tri[i]->y <= pt->y && pt->y < tri[j]->y) ||
                 (tri[j]->y <= pt->y && pt->y < tri[i]->y)) &&
                (pt->x < tri[i]->x + ((pt->y - tri[i]->y) * (tri[j]->x - tri[i]->x)) /
                                         (tri[j]->y - tri[i]->y)))
                inside = !inside;
        }
    }
    return inside;
}

static void ref_proper_sphere_isect_tri(const xVec3* center, F32 radius, xVec3* tohit, F32* dist_ptr,
                                        RpCollisionTriangle* tri)
{
    F32 dist = *dist_ptr;
    const xVec3* norm = (const xVec3*)&tri->normal;
    const xVec3* pt = (const xVec3*)&tri->point;
    F32 dist2plane = xVec3Dot(norm, center);
    F32 plane_d = xVec3Dot(norm, pt);

    xVec3 projPoint;
    xVec3SMul(&projPoint, norm, plane_d - dist2plane);
    xVec3Copy(tohit, &projPoint);
    xVec3AddTo(&projPoint, center);

    if (ref_point_within_triangle(&projPoint, (xVec3* const*)&tri->vertices, norm))
    {
        dist = fabsf(plane_d - dist2plane);
    }
    else
    {
        F32 r2 = radius * radius;
        F32 dist2 = (dist < radius) ? (dist * dist) : r2;
        bool found = false;
        for (U32 i = 0; i < 3; ++i)
        {
            xVec3 closest;
            xVec3 temp;
            find_nearest_point_on_line(&closest, &projPoint,
                                       (const xVec3*)tri->vertices[i],
                                       (const xVec3*)tri->vertices[(i + 1) % 3]);
            xVec3Sub(&temp, &closest, center);
            F32 vd2 = xVec3Length2(&temp);
            if (vd2 < dist2 && vd2 < r2)
            {
                dist2 = vd2;
                found = true;
                xVec3Copy(tohit, &temp);
            }
        }
        if (found) dist = sqrtf(dist2);
    }
    *dist_ptr = dist;
}

static RwBool ref_RtIntersectionSphereTriangle(RwSphere* sphere, RwV3d* v0, RwV3d* v1, RwV3d* v2,
                                               RwV3d* normal, RwReal* distance)
{
    const RwV3d c = sphere->center;
    const float r = sphere->radius;
    RwV3d e1 = vec_sub(*v1, *v0);
    RwV3d e2 = vec_sub(*v2, *v0);
    RwV3d n = vec_cross(e1, e2);
    float n2 = vec_dot(n, n);
    if (n2 <= 1e-12f) return FALSE;
    float inv_n = 1.0f / sqrtf(n2);
    n.x *= inv_n; n.y *= inv_n; n.z *= inv_n;
    RwV3d v0c = vec_sub(*v0, c);
    float dist_to_plane = vec_dot(v0c, n);
    if (dist_to_plane < -r || dist_to_plane > r) return FALSE;
    RwV3d cp = closest_point_on_triangle(c, *v0, *v1, *v2);
    RwV3d diff = vec_sub(cp, c);
    float d2 = vec_dot(diff, diff);
    if (d2 > r * r) return FALSE;
    if (normal) *normal = n;
    if (distance) *distance = -dist_to_plane;
    return TRUE;
}

static uint32_t rng_state = 0x12345678u;
static float rng_f(float lo, float hi)
{
    rng_state = rng_state * 1664525u + 1013904223u;
    float t = (float)(rng_state >> 8) / (float)(1u << 24);
    return lo + (hi - lo) * t;
}

int main()
{
    // 1. Fixed edge / degenerate / axis cases for iCollide & RtIntersectionSphereTriangle
    {
        RwV3d v0 = {0, 0, 0}, v1 = {4, 0, 0}, v2 = {0, 4, 0};
        RwSphere sp = {{1.0f, 1.0f, 0.5f}, 1.0f};
        RwV3d n_opt = {0,0,0}, n_ref = {0,0,0};
        RwReal d_opt = -1.0f, d_ref = -1.0f;
        assert(RtIntersectionSphereTriangle(&sp, &v0, &v1, &v2, &n_opt, &d_opt) == TRUE);
        assert(ref_RtIntersectionSphereTriangle(&sp, &v0, &v1, &v2, &n_ref, &d_ref) == TRUE);
        assert(fabsf(d_opt - d_ref) < 1e-6f);

        // Degenerate zero-area triangle
        RwV3d dv0 = {1, 2, 3}, dv1 = {1, 2, 3}, dv2 = {2, 2, 3};
        assert(RtIntersectionSphereTriangle(&sp, &dv0, &dv1, &dv2, &n_opt, &d_opt) == FALSE);
    }

    // 2. 30,000 random spheres and triangles across all orientations & distances
    int hit_rw = 0, hit_ic = 0, near_misses = 0;
    for (int iter = 0; iter < 30000; ++iter)
    {
        RwV3d v[3];
        for (int k = 0; k < 3; ++k)
        {
            v[k].x = rng_f(-10.0f, 10.0f);
            v[k].y = rng_f(-10.0f, 10.0f);
            v[k].z = rng_f(-10.0f, 10.0f);
        }
        RwSphere sp;
        if ((iter & 3) == 0)
        {
            // Focus near triangle centroid to trigger lots of hits & near-edge misses
            sp.center.x = (v[0].x + v[1].x + v[2].x) / 3.0f + rng_f(-2.0f, 2.0f);
            sp.center.y = (v[0].y + v[1].y + v[2].y) / 3.0f + rng_f(-2.0f, 2.0f);
            sp.center.z = (v[0].z + v[1].z + v[2].z) / 3.0f + rng_f(-2.0f, 2.0f);
        }
        else
        {
            sp.center.x = rng_f(-14.0f, 14.0f);
            sp.center.y = rng_f(-14.0f, 14.0f);
            sp.center.z = rng_f(-14.0f, 14.0f);
        }
        sp.radius = rng_f(0.1f, 3.5f);

        RwV3d n_opt = {0,0,0}, n_ref = {0,0,0};
        RwReal d_opt = -1.0f, d_ref = -1.0f;
        RwBool r_opt = RtIntersectionSphereTriangle(&sp, &v[0], &v[1], &v[2], &n_opt, &d_opt);
        RwBool r_ref = ref_RtIntersectionSphereTriangle(&sp, &v[0], &v[1], &v[2], &n_ref, &d_ref);
        assert(r_opt == r_ref);
        if (r_opt)
        {
            hit_rw++;
            assert(fabsf(d_opt - d_ref) < 1e-5f);
            assert(fabsf(n_opt.x - n_ref.x) < 1e-5f);
            assert(fabsf(n_opt.y - n_ref.y) < 1e-5f);
            assert(fabsf(n_opt.z - n_ref.z) < 1e-5f);
        }

        // Now test point_within_triangle and proper_sphere_isect_tri with unit normal
        RwV3d e1 = vec_sub(v[1], v[0]), e2 = vec_sub(v[2], v[0]);
        RwV3d n = vec_cross(e1, e2);
        float n2 = vec_dot(n, n);
        if (n2 <= 1e-8f) continue;
        float inv_n = 1.0f / sqrtf(n2);
        n.x *= inv_n; n.y *= inv_n; n.z *= inv_n;

        RpCollisionTriangle tri;
        tri.normal = n;
        tri.point = v[0];
        tri.index = iter;
        tri.vertices[0] = &v[0];
        tri.vertices[1] = &v[1];
        tri.vertices[2] = &v[2];

        xVec3 p_in;
        float u = rng_f(-0.3f, 1.3f), w = rng_f(-0.3f, 1.3f);
        p_in.x = v[0].x + (v[1].x - v[0].x) * u + (v[2].x - v[0].x) * w;
        p_in.y = v[0].y + (v[1].y - v[0].y) * u + (v[2].y - v[0].y) * w;
        p_in.z = v[0].z + (v[1].z - v[0].z) * u + (v[2].z - v[0].z) * w;
        S32 in_opt = point_within_triangle(&p_in, (xVec3* const*)tri.vertices, (const xVec3*)&tri.normal);
        S32 in_ref = ref_point_within_triangle(&p_in, (xVec3* const*)tri.vertices, (const xVec3*)&tri.normal);
        assert(in_opt == in_ref);

        xVec3 center = { sp.center.x, sp.center.y, sp.center.z };
        xVec3 hit_opt = {0,0,0}, hit_ref = {0,0,0};
        F32 dist_opt = FLOAT_MAX, dist_ref = FLOAT_MAX;
        proper_sphere_isect_tri(&center, sp.radius, &hit_opt, &dist_opt, &tri);
        ref_proper_sphere_isect_tri(&center, sp.radius, &hit_ref, &dist_ref, &tri);

        bool cb_hit_opt = (dist_opt > 0.0f && dist_opt <= sp.radius);
        bool cb_hit_ref = (dist_ref > 0.0f && dist_ref <= sp.radius);
        assert(cb_hit_opt == cb_hit_ref);
        if (cb_hit_opt)
        {
            hit_ic++;
            assert(fabsf(dist_opt - dist_ref) < 1e-5f);
            assert(fabsf(hit_opt.x - hit_ref.x) < 1e-5f);
            assert(fabsf(hit_opt.y - hit_ref.y) < 1e-5f);
            assert(fabsf(hit_opt.z - hit_ref.z) < 1e-5f);
        }
        else
        {
            near_misses++;
        }
    }
    assert(hit_rw > 500 && hit_ic > 500 && near_misses > 1000);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            inc = Path(tmp)
            for name, content in STUB_HEADERS.items():
                (inc / name).write_text(content, encoding="utf-8")
            src = inc / "test_collide_optim.cpp"
            exe = inc / "test_collide_optim"
            src.write_text(driver_code, encoding="utf-8")
            comp = subprocess.run(
                [
                    "g++", "-std=c++98", "-O2", "-Wall", "-Wextra",
                    "-fsanitize=address,undefined",
                    "-I", str(inc),
                    "-I", str(ROOT / "src/port/rw"),
                    "-I", str(ROOT / "src/port/include"),
                    str(src),
                    "-o", str(exe),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, msg=comp.stderr + comp.stdout)
            res = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, msg=res.stderr + res.stdout)


if __name__ == "__main__":
    unittest.main()
