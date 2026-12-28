#include "rw_psp_internal.h"
#include "psp_auto_bsp.h"
#include <rpcollis.h>
#include <rpcollbsptree.h>
#include <rtintsec.h>

#include <math.h>
#include <string.h>

namespace
{
inline float vec_dot(const RwV3d& a, const RwV3d& b)
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

inline RwV3d vec_sub(const RwV3d& a, const RwV3d& b)
{
    RwV3d r = { a.x - b.x, a.y - b.y, a.z - b.z };
    return r;
}

inline RwV3d vec_cross(const RwV3d& a, const RwV3d& b)
{
    RwV3d r = {
        a.y * b.z - a.z * b.y,
        a.z * b.x - a.x * b.z,
        a.x * b.y - a.y * b.x
    };
    return r;
}

// Exact closest point on triangle (a, b, c) to point p (Christer Ericson, RTCD 5.1.5).
RwV3d closest_point_on_triangle(const RwV3d& p, const RwV3d& a, const RwV3d& b, const RwV3d& c)
{
    RwV3d ab = vec_sub(b, a);
    RwV3d ac = vec_sub(c, a);
    RwV3d ap = vec_sub(p, a);
    float d1 = vec_dot(ab, ap);
    float d2 = vec_dot(ac, ap);
    if (d1 <= 0.0f && d2 <= 0.0f) return a;

    RwV3d bp = vec_sub(p, b);
    float d3 = vec_dot(ab, bp);
    float d4 = vec_dot(ac, bp);
    if (d3 >= 0.0f && d4 <= d3) return b;

    float vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f)
    {
        float v = d1 / (d1 - d3);
        RwV3d r = { a.x + ab.x * v, a.y + ab.y * v, a.z + ab.z * v };
        return r;
    }

    RwV3d cp = vec_sub(p, c);
    float d5 = vec_dot(ab, cp);
    float d6 = vec_dot(ac, cp);
    if (d6 >= 0.0f && d5 <= d6) return c;

    float vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f)
    {
        float w = d2 / (d2 - d6);
        RwV3d r = { a.x + ac.x * w, a.y + ac.y * w, a.z + ac.z * w };
        return r;
    }

    float va = d3 * d6 - d5 * d4;
    if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f)
    {
        float denom = (d4 - d3) + (d5 - d6);
        float w = (denom > 1e-12f) ? ((d4 - d3) / denom) : 0.0f;
        RwV3d bc = vec_sub(c, b);
        RwV3d r = { b.x + bc.x * w, b.y + bc.y * w, b.z + bc.z * w };
        return r;
    }

    float denom = 1.0f / (va + vb + vc);
    float v = vb * denom;
    float w = vc * denom;
    RwV3d r = {
        a.x + ab.x * v + ac.x * w,
        a.y + ab.y * v + ac.y * w,
        a.z + ab.z * v + ac.z * w
    };
    return r;
}

inline bool axis_test(float a, float b, float fa, float fb,
                      float v0a, float v0b, float v2a, float v2b,
                      float ea, float eb)
{
    float p0 = a * v0a + b * v0b;
    float p2 = a * v2a + b * v2b;
    float mn = (p0 < p2) ? p0 : p2;
    float mx = (p0 > p2) ? p0 : p2;
    float rad = fa * ea + fb * eb;
    return !(mn > rad || mx < -rad);
}

bool segment_intersects_triangle(const RwV3d& start, const RwV3d& delta,
                                 const RwV3d& v0, const RwV3d& v1, const RwV3d& v2,
                                 float* out_t)
{
    RwV3d e1 = vec_sub(v1, v0);
    RwV3d e2 = vec_sub(v2, v0);
    RwV3d pvec = vec_cross(delta, e2);
    float det = vec_dot(e1, pvec);

    if (det < -1e-8f)
    {
        RwV3d tmp = e1;
        e1 = e2;
        e2 = tmp;
        pvec = vec_cross(delta, e2);
        det = vec_dot(e1, pvec);
    }
    if (det <= 1e-8f) return false;

    float lo = -1e-5f * det;
    float hi = det - lo;
    RwV3d tvec = vec_sub(start, v0);
    float u = vec_dot(tvec, pvec);
    if (u < lo || u > hi) return false;

    RwV3d qvec = vec_cross(tvec, e1);
    float v = vec_dot(delta, qvec);
    if (v < lo || (u + v) > hi) return false;

    float t = vec_dot(e2, qvec);
    if (t < lo || t > hi) return false;

    *out_t = t / det;
    return true;
}

// Transform a world-space point into local space of an affine matrix with orthogonal (possibly non-uniform) scale.
RwV3d transform_to_local(const RwMatrix* m, const RwV3d& inv_scale2, const RwV3d& p)
{
    RwV3d d = { p.x - m->pos.x, p.y - m->pos.y, p.z - m->pos.z };
    RwV3d r = {
        (d.x * m->right.x + d.y * m->right.y + d.z * m->right.z) * inv_scale2.x,
        (d.x * m->up.x    + d.y * m->up.y    + d.z * m->up.z)    * inv_scale2.y,
        (d.x * m->at.x    + d.y * m->at.y    + d.z * m->at.z)    * inv_scale2.z
    };
    return r;
}

struct BspStackNode
{
    RwUInt8 type;
    RwUInt16 index;
};

template <typename Fn>
void bsp_traverse_aabb(const RpCollisionData* cd, const float bmin[3], const float bmax[3], Fn fn)
{
    const RpCollBSPTree* tree = cd->tree;
    const RwUInt16* tmap = cd->triangleMap;
    BspStackNode stack[64];
    int sp = 0;
    BspStackNode cur;
    cur.type = tree->branchNodes ? 2 : 1;
    cur.index = 0;

    for (;;)
    {
        if (cur.type == 1)
        {
            const RpCollBSPLeafNode& leaf = tree->leafNodes[cur.index];
            const RwUInt32 first = leaf.firstPolygon;
            const RwUInt32 end = first + leaf.numPolygons;
            for (RwUInt32 k = first; k < end; ++k)
            {
                if (!fn((RwInt32)tmap[k])) return;
            }
            if (sp == 0) return;
            cur = stack[--sp];
        }
        else
        {
            const RpCollBSPBranchNode& br = tree->branchNodes[cur.index];
            const int axis = (int)(br.type >> 2);
            const bool go_left = (bmin[axis] <= br.leftValue);
            const bool go_right = (bmax[axis] >= br.rightValue);
            if (go_left && go_right)
            {
                if (sp < 64)
                {
                    stack[sp].type = br.rightType;
                    stack[sp].index = br.rightNode;
                    ++sp;
                }
                cur.type = br.leftType;
                cur.index = br.leftNode;
            }
            else if (go_left)
            {
                cur.type = br.leftType;
                cur.index = br.leftNode;
            }
            else if (go_right)
            {
                cur.type = br.rightType;
                cur.index = br.rightNode;
            }
            else
            {
                if (sp == 0) return;
                cur = stack[--sp];
            }
        }
    }
}

struct SphereTriTester
{
    const RpGeometry* geom;
    RwV3d* verts;
    RwInt32 numVerts;
    RwSphere* local_sph;
    float inv_r;
    RpIntersection* intersection;
    RpIntersectionCallBackGeometryTriangle callBack;
    void* data;

    bool operator()(RwInt32 ti) const
    {
        if (ti < 0 || ti >= geom->numTriangles) return true;
        const RpTriangle& t = geom->triangles[ti];
        if (t.vertIndex[0] >= numVerts || t.vertIndex[1] >= numVerts || t.vertIndex[2] >= numVerts)
            return true;
        RwV3d* v0 = &verts[t.vertIndex[0]];
        RwV3d* v1 = &verts[t.vertIndex[1]];
        RwV3d* v2 = &verts[t.vertIndex[2]];
        RpCollisionTriangle ctri;
        RwReal dist = 0.0f;
        if (RtIntersectionSphereTriangle(local_sph, v0, v1, v2, &ctri.normal, &dist))
        {
            ctri.point = *v0;
            ctri.index = ti;
            ctri.vertices[0] = v0;
            ctri.vertices[1] = v1;
            ctri.vertices[2] = v2;
            if (!callBack(intersection, &ctri, dist * inv_r, data)) return false;
        }
        return true;
    }
};

struct LineTriTester
{
    const RpGeometry* geom;
    RwV3d* verts;
    RwInt32 numVerts;
    RwV3d start;
    RwV3d delta;
    RpIntersection* intersection;
    RpIntersectionCallBackGeometryTriangle callBack;
    void* data;

    bool operator()(RwInt32 ti) const
    {
        if (ti < 0 || ti >= geom->numTriangles) return true;
        const RpTriangle& t = geom->triangles[ti];
        if (t.vertIndex[0] >= numVerts || t.vertIndex[1] >= numVerts || t.vertIndex[2] >= numVerts)
            return true;
        RwV3d* v0 = &verts[t.vertIndex[0]];
        RwV3d* v1 = &verts[t.vertIndex[1]];
        RwV3d* v2 = &verts[t.vertIndex[2]];
        float hit_t = 0.0f;
        if (segment_intersects_triangle(start, delta, *v0, *v1, *v2, &hit_t))
        {
            RpCollisionTriangle ctri;
            ctri.point = *v0;
            ctri.index = ti;
            ctri.vertices[0] = v0;
            ctri.vertices[1] = v1;
            ctri.vertices[2] = v2;
            RwV3d e1 = vec_sub(*v1, *v0);
            RwV3d e2 = vec_sub(*v2, *v0);
            ctri.normal = vec_cross(e1, e2);
            float n2 = vec_dot(ctri.normal, ctri.normal);
            if (n2 > 1e-12f)
            {
                float inv_n = 1.0f / sqrtf(n2);
                ctri.normal.x *= inv_n;
                ctri.normal.y *= inv_n;
                ctri.normal.z *= inv_n;
            }
            if (!callBack(intersection, &ctri, hit_t, data)) return false;
        }
        return true;
    }
};

struct BoxTriTester
{
    const RpGeometry* geom;
    RwV3d* verts;
    RwInt32 numVerts;
    RwBBox* box;
    RpIntersection* intersection;
    RpIntersectionCallBackGeometryTriangle callBack;
    void* data;

    bool operator()(RwInt32 ti) const
    {
        if (ti < 0 || ti >= geom->numTriangles) return true;
        const RpTriangle& t = geom->triangles[ti];
        if (t.vertIndex[0] >= numVerts || t.vertIndex[1] >= numVerts || t.vertIndex[2] >= numVerts)
            return true;
        RwV3d* v0 = &verts[t.vertIndex[0]];
        RwV3d* v1 = &verts[t.vertIndex[1]];
        RwV3d* v2 = &verts[t.vertIndex[2]];
        if (RtIntersectionBBoxTriangle(box, v0, v1, v2))
        {
            RpCollisionTriangle ctri;
            ctri.point = *v0;
            ctri.index = ti;
            ctri.vertices[0] = v0;
            ctri.vertices[1] = v1;
            ctri.vertices[2] = v2;
            RwV3d e1 = vec_sub(*v1, *v0);
            RwV3d e2 = vec_sub(*v2, *v0);
            ctri.normal = vec_cross(e1, e2);
            float n2 = vec_dot(ctri.normal, ctri.normal);
            if (n2 > 1e-12f)
            {
                float inv_n = 1.0f / sqrtf(n2);
                ctri.normal.x *= inv_n;
                ctri.normal.y *= inv_n;
                ctri.normal.z *= inv_n;
            }
            if (!callBack(intersection, &ctri, 0.0f, data)) return false;
        }
        return true;
    }
};
#if defined(__PSP__) || defined(__mips__)
static PspAutoBspScratch s_auto_bsp_scratch;
static uint32_t s_anim_coll_epoch = 1u;

static void* auto_bsp_alloc(size_t bytes)
{
    return RwMalloc(bytes);
}

static void auto_bsp_free(void* ptr)
{
    RwFree(ptr);
}
#endif

} // namespace

extern "C" {

void psp_rw_bump_anim_coll_epoch(void)
{
#if defined(__PSP__) || defined(__mips__)
    ++s_anim_coll_epoch;
#endif
}

void psp_rw_ensure_coll_bsp(RpGeometry* geom)
{
#if defined(__PSP__) || defined(__mips__)
    if (!geom) return;
    PspGeometryWrap* gw = (PspGeometryWrap*)geom;
    if (gw->coll_auto_state == 2u) return;
    if (gw->coll_data && gw->coll_auto_state == 0u) return; // stream-loaded 0x011D BSP
    if (!geom->triangles || !geom->morphTarget || !geom->morphTarget[0].verts)
    {
        gw->coll_auto_state = 2u;
        return;
    }
    const RwV3d* verts = geom->morphTarget[0].verts;
    if (gw->coll_auto_state == 0u)
    {
        if (geom->numTriangles < PSP_AUTO_BSP_MIN_TRIS || geom->numTriangles > 65535)
        {
            gw->coll_auto_state = 2u;
            return;
        }
        RpCollisionData* cd = psp_auto_bsp_build(
            geom->triangles, geom->numTriangles, verts, geom->numVertices,
            &s_auto_bsp_scratch, auto_bsp_alloc, auto_bsp_free);
        if (!cd)
        {
            gw->coll_auto_state = 2u;
            return;
        }
        cd->numTriangles = geom->numTriangles;
        gw->coll_data = cd;
        gw->coll_auto_state = 1u;
        gw->coll_auto_verts = verts;
        gw->coll_auto_epoch = s_anim_coll_epoch;
        return;
    }
    // Auto-built BSP already exists: refit only if vertex pointer changed or animated verts updated.
    const bool is_rest = (gw->coll_rest_verts != NULL && verts == gw->coll_rest_verts);
    if (verts == gw->coll_auto_verts && (is_rest || gw->coll_auto_epoch == s_anim_coll_epoch))
    {
        return;
    }
    psp_auto_bsp_refit(gw->coll_data, geom->triangles, geom->numTriangles,
                       verts, geom->numVertices, &s_auto_bsp_scratch);
    gw->coll_auto_verts = verts;
    gw->coll_auto_epoch = s_anim_coll_epoch;
#else
    (void)geom;
#endif
}

RwBool RtIntersectionSphereTriangle(RwSphere* sphere, RwV3d* v0, RwV3d* v1, RwV3d* v2,
                                    RwV3d* normal, RwReal* distance)
{
    if (!sphere || !v0 || !v1 || !v2) return FALSE;
    const float r = sphere->radius;
    if (r <= 0.0f) return FALSE;

    // Broad-phase AABB reject
    const RwV3d& c = sphere->center;
    float minx = v0->x < v1->x ? (v0->x < v2->x ? v0->x : v2->x) : (v1->x < v2->x ? v1->x : v2->x);
    float maxx = v0->x > v1->x ? (v0->x > v2->x ? v0->x : v2->x) : (v1->x > v2->x ? v1->x : v2->x);
    if (c.x + r < minx || c.x - r > maxx) return FALSE;

    float miny = v0->y < v1->y ? (v0->y < v2->y ? v0->y : v2->y) : (v1->y < v2->y ? v1->y : v2->y);
    float maxy = v0->y > v1->y ? (v0->y > v2->y ? v0->y : v2->y) : (v1->y > v2->y ? v1->y : v2->y);
    if (c.y + r < miny || c.y - r > maxy) return FALSE;

    float minz = v0->z < v1->z ? (v0->z < v2->z ? v0->z : v2->z) : (v1->z < v2->z ? v1->z : v2->z);
    float maxz = v0->z > v1->z ? (v0->z > v2->z ? v0->z : v2->z) : (v1->z > v2->z ? v1->z : v2->z);
    if (c.z + r < minz || c.z - r > maxz) return FALSE;

    // Triangle plane normal
    RwV3d e1 = vec_sub(*v1, *v0);
    RwV3d e2 = vec_sub(*v2, *v0);
    RwV3d n = vec_cross(e1, e2);
    float n2 = vec_dot(n, n);
    if (n2 <= 1e-12f) return FALSE;

    RwV3d v0c = vec_sub(*v0, c);
    float unnorm_d = vec_dot(v0c, n);
    if (unnorm_d * unnorm_d > (r * r) * n2 * 1.0001f) return FALSE;

    float inv_n = 1.0f / sqrtf(n2);
    n.x *= inv_n;
    n.y *= inv_n;
    n.z *= inv_n;

    float dist_to_plane = unnorm_d * inv_n;
    if (dist_to_plane < -r || dist_to_plane > r) return FALSE;

    // Exact closest point test against sphere radius
    RwV3d closest = closest_point_on_triangle(c, *v0, *v1, *v2);
    RwV3d diff = vec_sub(closest, c);
    float d2 = vec_dot(diff, diff);
    if (d2 > r * r) return FALSE;

    if (normal) *normal = n;
    if (distance) *distance = -dist_to_plane;
    return TRUE;
}

RwBool RtIntersectionBBoxTriangle(RwBBox* box, RwV3d* v0, RwV3d* v1, RwV3d* v2)
{
    if (!box || !v0 || !v1 || !v2) return FALSE;

    RwV3d center = {
        0.5f * (box->inf.x + box->sup.x),
        0.5f * (box->inf.y + box->sup.y),
        0.5f * (box->inf.z + box->sup.z)
    };
    RwV3d ext = {
        0.5f * (box->sup.x - box->inf.x),
        0.5f * (box->sup.y - box->inf.y),
        0.5f * (box->sup.z - box->inf.z)
    };

    RwV3d a = vec_sub(*v0, center);
    RwV3d b = vec_sub(*v1, center);
    RwV3d c = vec_sub(*v2, center);

    // 1. Test 3 AABB face normals
    float mn, mx;
    mn = a.x < b.x ? (a.x < c.x ? a.x : c.x) : (b.x < c.x ? b.x : c.x);
    mx = a.x > b.x ? (a.x > c.x ? a.x : c.x) : (b.x > c.x ? b.x : c.x);
    if (mn > ext.x || mx < -ext.x) return FALSE;

    mn = a.y < b.y ? (a.y < c.y ? a.y : c.y) : (b.y < c.y ? b.y : c.y);
    mx = a.y > b.y ? (a.y > c.y ? a.y : c.y) : (b.y > c.y ? b.y : c.y);
    if (mn > ext.y || mx < -ext.y) return FALSE;

    mn = a.z < b.z ? (a.z < c.z ? a.z : c.z) : (b.z < c.z ? b.z : c.z);
    mx = a.z > b.z ? (a.z > c.z ? a.z : c.z) : (b.z > c.z ? b.z : c.z);
    if (mn > ext.z || mx < -ext.z) return FALSE;

    // 2. Test triangle plane against AABB
    RwV3d e0 = vec_sub(b, a);
    RwV3d e1 = vec_sub(c, b);
    RwV3d e2 = vec_sub(a, c);
    RwV3d normal = vec_cross(e0, vec_sub(c, a));
    float d = vec_dot(normal, a);
    float r = fabsf(normal.x) * ext.x + fabsf(normal.y) * ext.y + fabsf(normal.z) * ext.z;
    if (fabsf(d) > r) return FALSE;

    // 3. Test 9 cross-product axes (Akenine-Moller SAT)
    float fex = fabsf(e0.x), fey = fabsf(e0.y), fez = fabsf(e0.z);
    if (!axis_test(e0.z, -e0.y, fez, fey, a.y, a.z, c.y, c.z, ext.y, ext.z)) return FALSE;
    if (!axis_test(-e0.z, e0.x, fez, fex, a.x, a.z, c.x, c.z, ext.x, ext.z)) return FALSE;
    if (!axis_test(e0.y, -e0.x, fey, fex, b.x, b.y, c.x, c.y, ext.x, ext.y)) return FALSE;

    fex = fabsf(e1.x); fey = fabsf(e1.y); fez = fabsf(e1.z);
    if (!axis_test(e1.z, -e1.y, fez, fey, a.y, a.z, c.y, c.z, ext.y, ext.z)) return FALSE;
    if (!axis_test(-e1.z, e1.x, fez, fex, a.x, a.z, c.x, c.z, ext.x, ext.z)) return FALSE;
    if (!axis_test(e1.y, -e1.x, fey, fex, a.x, a.y, b.x, b.y, ext.x, ext.y)) return FALSE;

    fex = fabsf(e2.x); fey = fabsf(e2.y); fez = fabsf(e2.z);
    if (!axis_test(e2.z, -e2.y, fez, fey, a.y, a.z, b.y, b.z, ext.y, ext.z)) return FALSE;
    if (!axis_test(-e2.z, e2.x, fez, fex, a.x, a.z, b.x, b.z, ext.x, ext.z)) return FALSE;
    if (!axis_test(e2.y, -e2.x, fey, fex, b.x, b.y, c.x, c.y, ext.x, ext.y)) return FALSE;

    return TRUE;
}

RpWorld* RpCollisionWorldForAllIntersections(RpWorld* world, RpIntersection*,
                                             RpIntersectionCallBackWorldTriangle, void*)
{
    return world;
}

RpAtomic* RpAtomicForAllIntersections(RpAtomic* atomic, RpIntersection* intersection,
                                      RpIntersectionCallBackGeometryTriangle callBack, void* data)
{
    if (!atomic || !intersection || !callBack || !atomic->geometry) return atomic;
    RpGeometry* geom = atomic->geometry;
    if (!geom->triangles || geom->numTriangles <= 0 || !geom->morphTarget || !geom->morphTarget[0].verts)
    {
        return atomic;
    }

    RwV3d* verts = geom->morphTarget[0].verts;
    const RwInt32 numVerts = geom->numVertices;
    const RwInt32 numTris = geom->numTriangles;
    const PspGeometryWrap* gw = (const PspGeometryWrap*)geom;
    const bool is_anim_verts = (gw->coll_rest_verts != NULL && verts != gw->coll_rest_verts);

    RwFrame* frame = (RwFrame*)atomic->object.object.parent;
    const RwMatrix* ltm = frame ? RwFrameGetLTM(frame) : NULL;

    RwV3d inv_scale2 = { 1.0f, 1.0f, 1.0f };
    float min_scale = 1.0f;
    if (ltm)
    {
        const float sx2 = ltm->right.x * ltm->right.x + ltm->right.y * ltm->right.y + ltm->right.z * ltm->right.z;
        const float sy2 = ltm->up.x    * ltm->up.x    + ltm->up.y    * ltm->up.y    + ltm->up.z    * ltm->up.z;
        const float sz2 = ltm->at.x    * ltm->at.x    + ltm->at.y    * ltm->at.y    + ltm->at.z    * ltm->at.z;
        float min_s2 = 1.0f;
        bool have_scale = false;
        if (sx2 > 1e-12f) { inv_scale2.x = 1.0f / sx2; min_s2 = sx2; have_scale = true; }
        if (sy2 > 1e-12f) { inv_scale2.y = 1.0f / sy2; if (!have_scale || sy2 < min_s2) { min_s2 = sy2; have_scale = true; } }
        if (sz2 > 1e-12f) { inv_scale2.z = 1.0f / sz2; if (!have_scale || sz2 < min_s2) { min_s2 = sz2; have_scale = true; } }
        min_scale = have_scale ? sqrtf(min_s2) : 1.0f;
    }

    psp_rw_ensure_coll_bsp(geom);
    const RpCollisionData* colldata = RpCollisionGeometryGetData(geom);
    const bool has_bsp = (colldata && colldata->tree && colldata->tree->leafNodes && colldata->triangleMap);

    if (intersection->type == rpINTERSECTSPHERE)
    {
        RwSphere local_sph = intersection->t.sphere;
        if (ltm)
        {
            local_sph.center = transform_to_local(ltm, inv_scale2, intersection->t.sphere.center);
            local_sph.radius = intersection->t.sphere.radius / min_scale;
        }
        if (local_sph.radius <= 0.0f) return atomic;

        // Coarse bounding sphere reject in local space (skip when animated verts override rest pose).
        const RwSphere& bs = geom->morphTarget[0].boundingSphere;
        if (!is_anim_verts && bs.radius > 0.0f)
        {
            RwV3d d = vec_sub(local_sph.center, bs.center);
            float rsum = local_sph.radius + bs.radius;
            if (vec_dot(d, d) > rsum * rsum) return atomic;
        }

        SphereTriTester tester = {
            geom, verts, numVerts, &local_sph, 1.0f / local_sph.radius, intersection, callBack, data
        };
        if (has_bsp)
        {
            const float bmin[3] = {
                local_sph.center.x - local_sph.radius,
                local_sph.center.y - local_sph.radius,
                local_sph.center.z - local_sph.radius
            };
            const float bmax[3] = {
                local_sph.center.x + local_sph.radius,
                local_sph.center.y + local_sph.radius,
                local_sph.center.z + local_sph.radius
            };
            bsp_traverse_aabb(colldata, bmin, bmax, tester);
        }
        else
        {
            for (RwInt32 ti = 0; ti < numTris; ++ti)
            {
                if (!tester(ti)) return atomic;
            }
        }
    }
    else if (intersection->type == rpINTERSECTLINE)
    {
        RwV3d start = intersection->t.line.start;
        RwV3d end = intersection->t.line.end;
        if (ltm)
        {
            start = transform_to_local(ltm, inv_scale2, start);
            end = transform_to_local(ltm, inv_scale2, end);
        }
        RwV3d delta = vec_sub(end, start);

        // Coarse bounding sphere reject for segment in local space (skip when animated verts override rest pose).
        const RwSphere& bs = geom->morphTarget[0].boundingSphere;
        if (!is_anim_verts && bs.radius > 0.0f)
        {
            RwV3d to_c = vec_sub(bs.center, start);
            float d2 = vec_dot(delta, delta);
            float t_proj = (d2 > 1e-12f) ? (vec_dot(to_c, delta) / d2) : 0.0f;
            if (t_proj < 0.0f) t_proj = 0.0f;
            else if (t_proj > 1.0f) t_proj = 1.0f;
            RwV3d closest = {
                start.x + delta.x * t_proj - bs.center.x,
                start.y + delta.y * t_proj - bs.center.y,
                start.z + delta.z * t_proj - bs.center.z
            };
            if (vec_dot(closest, closest) > bs.radius * bs.radius) return atomic;
        }

        LineTriTester tester = {
            geom, verts, numVerts, start, delta, intersection, callBack, data
        };
        if (has_bsp)
        {
            const float bmin[3] = {
                start.x < end.x ? start.x : end.x,
                start.y < end.y ? start.y : end.y,
                start.z < end.z ? start.z : end.z
            };
            const float bmax[3] = {
                start.x > end.x ? start.x : end.x,
                start.y > end.y ? start.y : end.y,
                start.z > end.z ? start.z : end.z
            };
            bsp_traverse_aabb(colldata, bmin, bmax, tester);
        }
        else
        {
            for (RwInt32 ti = 0; ti < numTris; ++ti)
            {
                if (!tester(ti)) return atomic;
            }
        }
    }
    else if (intersection->type == rpINTERSECTBOX)
    {
        RwBBox box = intersection->t.box;
        if (ltm)
        {
            RwV3d corners[2] = { box.inf, box.sup };
            RwV3d bmin = { 1e30f, 1e30f, 1e30f };
            RwV3d bmax = { -1e30f, -1e30f, -1e30f };
            for (int ix = 0; ix < 2; ++ix)
            {
                for (int iy = 0; iy < 2; ++iy)
                {
                    for (int iz = 0; iz < 2; ++iz)
                    {
                        RwV3d p = { corners[ix].x, corners[iy].y, corners[iz].z };
                        RwV3d lp = transform_to_local(ltm, inv_scale2, p);
                        if (lp.x < bmin.x) bmin.x = lp.x;
                        if (lp.y < bmin.y) bmin.y = lp.y;
                        if (lp.z < bmin.z) bmin.z = lp.z;
                        if (lp.x > bmax.x) bmax.x = lp.x;
                        if (lp.y > bmax.y) bmax.y = lp.y;
                        if (lp.z > bmax.z) bmax.z = lp.z;
                    }
                }
            }
            box.inf = bmin;
            box.sup = bmax;
        }

        BoxTriTester tester = {
            geom, verts, numVerts, &box, intersection, callBack, data
        };
        if (has_bsp)
        {
            const float bmin[3] = { box.inf.x, box.inf.y, box.inf.z };
            const float bmax[3] = { box.sup.x, box.sup.y, box.sup.z };
            bsp_traverse_aabb(colldata, bmin, bmax, tester);
        }
        else
        {
            for (RwInt32 ti = 0; ti < numTris; ++ti)
            {
                if (!tester(ti)) return atomic;
            }
        }
    }

    return atomic;
}

} // extern "C"
