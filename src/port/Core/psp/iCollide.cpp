#include "iCollide.h"
#include "iCollideFast.h"
#include "iTime.h"
#include "psp_clump_collide.h"
#include "xClumpColl.h"
#include "xMathInlines.h"
#include "rw_psp_internal.h"

#include <rpcollis.h>
#include <math.h>
#include <string.h>

#define JSPTri(tri) ((xClumpCollBSPTriangle*)(uintptr_t)(tri)->index)

namespace
{
S32 sCollidingJSP = 0;
F32 cbath = 0.0f;
xRay3 cbray;
const xMat3x3* cbmat = NULL;
RpIntersection cbisx_local;
U8 cbnumcs = 0;
U8 cbmaxcs = 0;
U8 FLOOR = 0xFF;
U8 NEXT2 = 0xFF;
U8 OTHER = 0xFF;

PspCollideStats s_coll_stats;

enum Dimension
{
    XDIM = 0,
    YDIM = 1,
    ZDIM = 2
};

static inline S32 psp_edge_cross(F32 ax, F32 ay, F32 bx, F32 by, F32 px, F32 py)
{
    if (ay <= py)
    {
        if (py < by)
        {
            return ((px - ax) * (by - ay)) < ((py - ay) * (bx - ax));
        }
    }
    else if (by <= py)
    {
        return ((px - ax) * (by - ay)) > ((py - ay) * (bx - ax));
    }
    return 0;
}

S32 point_within_triangle(const xVec3* pt, xVec3* const* tri, const xVec3* normal)
{
    F32 absX = fabsf(normal->x);
    F32 absY = fabsf(normal->y);
    F32 absZ = fabsf(normal->z);
    Dimension dim = (absZ > absY) ? ((absZ > absX) ? ZDIM : XDIM)
                                  : ((absY > absX) ? YDIM : XDIM);
    const xVec3* v0 = tri[0];
    const xVec3* v1 = tri[1];
    const xVec3* v2 = tri[2];
    F32 px, py, x0, y0, x1, y1, x2, y2;
    if (dim == XDIM)
    {
        px = pt->z; py = pt->y;
        x0 = v0->z; y0 = v0->y;
        x1 = v1->z; y1 = v1->y;
        x2 = v2->z; y2 = v2->y;
    }
    else if (dim == YDIM)
    {
        px = pt->x; py = pt->z;
        x0 = v0->x; y0 = v0->z;
        x1 = v1->x; y1 = v1->z;
        x2 = v2->x; y2 = v2->z;
    }
    else
    {
        px = pt->x; py = pt->y;
        x0 = v0->x; y0 = v0->y;
        x1 = v1->x; y1 = v1->y;
        x2 = v2->x; y2 = v2->y;
    }
    return psp_edge_cross(x0, y0, x2, y2, px, py) ^
           psp_edge_cross(x1, y1, x0, y0, px, py) ^
           psp_edge_cross(x2, y2, x1, y1, px, py);
}

void find_nearest_point_on_line(xVec3* result, const xVec3* point, const xVec3* start, const xVec3* end)
{
    xVec3 d;
    d.x = end->x - start->x;
    d.y = end->y - start->y;
    d.z = end->z - start->z;

    F32 mu = (point->x - start->x) * d.x + (point->y - start->y) * d.y + (point->z - start->z) * d.z;
    if (mu <= 0.0f)
    {
        *result = *start;
        return;
    }
    F32 len2 = d.x * d.x + d.y * d.y + d.z * d.z;
    if (mu < len2 && len2 > 1e-12f)
    {
        mu /= len2;
        result->x = start->x + d.x * mu;
        result->y = start->y + d.y * mu;
        result->z = start->z + d.z * mu;
    }
    else
    {
        *result = *end;
    }
}

void proper_sphere_isect_tri(const xVec3* center, F32 radius, xVec3* tohit, F32* dist_ptr,
                             RpCollisionTriangle* tri)
{
    F32 dist = *dist_ptr;
    const xVec3* norm = (const xVec3*)&tri->normal;
    const xVec3* pt = (const xVec3*)&tri->point;
    F32 dist2plane = xVec3Dot(norm, center);
    F32 plane_d = xVec3Dot(norm, pt);
    F32 plane_diff = plane_d - dist2plane;
    F32 abs_plane_diff = fabsf(plane_diff);
    if (abs_plane_diff > radius)
    {
        return;
    }

    xVec3 projPoint;
    xVec3SMul(&projPoint, norm, plane_diff);
    xVec3Copy(tohit, &projPoint);
    xVec3AddTo(&projPoint, center);

    if (point_within_triangle(&projPoint, (xVec3* const*)&tri->vertices, norm))
    {
        dist = abs_plane_diff;
    }
    else
    {
        F32 r2 = radius * radius;
        F32 dist2 = (dist < radius) ? (dist * dist) : r2;
        bool found = false;
        static const U32 next_idx[3] = { 1, 2, 0 };
        for (U32 i = 0; i < 3; ++i)
        {
            xVec3 closest;
            xVec3 temp;
            find_nearest_point_on_line(&closest, &projPoint,
                                       (const xVec3*)tri->vertices[i],
                                       (const xVec3*)tri->vertices[next_idx[i]]);
            xVec3Sub(&temp, &closest, center);
            F32 vd2 = xVec3Length2(&temp);
            if (vd2 < dist2 && vd2 < r2)
            {
                dist2 = vd2;
                found = true;
                xVec3Copy(tohit, &temp);
            }
        }
        if (found)
        {
            dist = sqrtf(dist2);
        }
    }
    *dist_ptr = dist;
}

RpCollisionTriangle* sphereHitsEnv3CB(RpIntersection* isx, RpWorldSector* sector,
                                      RpCollisionTriangle* tri, F32 dist, void* data)
{
    xCollis* colls = (xCollis*)data;
    F32 radius = isx->t.sphere.radius;
    const xVec3* center = (const xVec3*)&isx->t.sphere.center;
    xVec3 tohit;
    xVec3 hdng;
    U8 idx = 0;

    dist = FLOAT_MAX;
    proper_sphere_isect_tri(center, radius, &tohit, &dist, tri);
    if (dist <= 0.0f || dist > radius)
    {
        return tri;
    }

    if (SQR(tohit.y) > SQR(tohit.x) + SQR(tohit.z))
    {
        idx = FLOOR;
        if (FLOOR == 0xFF)
        {
            if (cbnumcs >= cbmaxcs) return NULL;
            idx = FLOOR = cbnumcs++;
        }
        else if (tohit.y < 0.0f)
        {
            if (colls[idx].hdng.y > 0.0f || dist < colls[idx].dist ||
                ((colls[0].flags & 0x200) && fabsf(dist - colls[idx].dist) < 0.001f && tri->normal.y > colls[idx].norm.y))
            {
                idx = FLOOR;
            }
            else
            {
                return tri;
            }
        }
        else
        {
            if (colls[idx].hdng.y > 0.0f &&
                (dist < colls[idx].dist ||
                 ((colls[0].flags & 0x200) && fabsf(dist - colls[idx].dist) < 0.001f && tri->normal.y > colls[idx].norm.y)))
            {
                idx = FLOOR;
            }
            else
            {
                return tri;
            }
        }
        xVec3SMul(&hdng, &tohit, 1.0f / dist);
    }
    else
    {
        if (NEXT2 == 0xFF)
        {
            if (OTHER == 0xFF)
            {
                if (cbnumcs >= cbmaxcs) return NULL;
                idx = OTHER = cbnumcs++;
                xVec3SMul(&hdng, &tohit, 1.0f / dist);
            }
            else
            {
                xVec3SMul(&hdng, &tohit, 1.0f / dist);
                F32 dot = xVec3Dot(&hdng, &colls[OTHER].hdng);
                if (fabsf(dot) > 0.70710677f)
                {
                    if (dist < colls[OTHER].dist) idx = OTHER;
                    else return tri;
                }
                else
                {
                    if (cbnumcs >= cbmaxcs)
                    {
                        if (dist < colls[OTHER].dist) idx = OTHER;
                        else return tri;
                    }
                    else
                    {
                        idx = NEXT2 = cbnumcs++;
                        if (dist < colls[OTHER].dist)
                        {
                            idx = OTHER;
                            OTHER = NEXT2;
                            NEXT2 = idx;
                            idx = OTHER;
                        }
                    }
                }
            }
        }
        else
        {
            if (dist > colls[NEXT2].dist) return tri;
            xVec3SMul(&hdng, &tohit, 1.0f / dist);
            F32 odot = xVec3Dot(&hdng, &colls[OTHER].hdng);
            if (dist < colls[OTHER].dist)
            {
                if (fabsf(odot) > 0.70710677f)
                {
                    F32 ndot = xVec3Dot(&hdng, &colls[NEXT2].hdng);
                    if (fabsf(ndot) > 0.70710677f)
                    {
                        U8 keep = (NEXT2 < OTHER) ? NEXT2 : OTHER;
                        U8 drop = (NEXT2 > OTHER) ? NEXT2 : OTHER;
                        OTHER = keep;
                        idx = keep;
                        NEXT2 = 0xFF;
                        cbnumcs--;
                        if (drop != cbnumcs)
                        {
                            colls[drop] = colls[cbnumcs];
                            if (FLOOR == cbnumcs) FLOOR = drop;
                            else if (OTHER == cbnumcs) OTHER = drop;
                        }
                        colls[cbnumcs].flags &= ~0x1;
                        colls[cbnumcs].dist = FLOAT_MAX;
                    }
                    else
                    {
                        idx = OTHER;
                    }
                }
                else
                {
                    idx = NEXT2;
                }
            }
            else
            {
                if (fabsf(odot) > 0.70710677f) return tri;
                idx = NEXT2;
            }
        }
    }

    if (idx >= cbmaxcs) return NULL;

    colls[idx].dist = dist;
    xVec3Copy(&colls[idx].hdng, &hdng);
    if (colls[0].flags & 0x200) xVec3Copy(&colls[idx].norm, (const xVec3*)&tri->normal);
    if (colls[0].flags & 0x400) xVec3Copy(&colls[idx].tohit, &tohit);
    if (colls[0].flags & 0x800)
    {
        F32 scale = dist - radius;
        xVec3Copy(&colls[idx].depen, &hdng);
        xVec3SMulBy(&colls[idx].depen, scale);
    }
    colls[idx].flags |= 1;

    if (sector != NULL) colls[idx].oid = sector->polygons[tri->index].matIndex;
    else if (sCollidingJSP != 0) colls[idx].oid = JSPTri(tri)->matIndex;
    else colls[idx].oid = tri->index;

    colls[idx].tri.index = tri->index;
    if (cbnumcs == cbmaxcs) return NULL;
    return tri;
}

RpCollisionTriangle* sphereHitsEnv4CB(RpIntersection* isx, RpWorldSector* sector,
                                      RpCollisionTriangle* tri, F32 dist, void* data)
{
    xCollis* colls = (xCollis*)data;
    F32 radius = isx->t.sphere.radius;
    xVec3 tohit;

    dist = FLOAT_MAX;
    proper_sphere_isect_tri((const xVec3*)&isx->t.sphere.center, radius, &tohit, &dist, tri);
    if (dist <= 0.0f || dist > radius) return tri;

    xCollis temp;
    temp.flags = (sCollidingJSP != 0 && (JSPTri(tri)->flags & 0x10)) ? 0x20000 : 0;
    temp.optr = NULL;
    U8 idx = xCollideGetCollsIdx(&temp, &tohit, cbmat);

    xCollis* c = &colls[idx & 0xFF];
    F32 ddist = dist - c->dist;
    if (!(ddist < 0.0f || (ddist < 0.001f && c->norm.y > tri->normal.y)))
    {
        return tri;
    }

    c->dist = dist;
    c->tohit = tohit;
    c->norm.x = tri->normal.x;
    c->norm.y = tri->normal.y;
    c->norm.z = tri->normal.z;
    c->tri.index = tri->index;
    c->flags |= 1;

    if (sCollidingJSP != 0 && (JSPTri(tri)->flags & 0x10))
    {
        c->flags |= 0x20000;
    }

    if (sector != NULL) c->oid = sector->polygons[tri->index].matIndex;
    else if (sCollidingJSP != 0) c->oid = JSPTri(tri)->matIndex;
    else c->oid = tri->index;

    return tri;
}

RpCollisionTriangle* sphereHitsModel3CB(RpIntersection*, RpCollisionTriangle* tri, F32 dist, void* data)
{
    return sphereHitsEnv3CB(&cbisx_local, NULL, tri, dist, data);
}

RpCollisionTriangle* rayHitsEnvCB(RpIntersection*, RpWorldSector* sector,
                                  RpCollisionTriangle* tri, F32 dist, void* data)
{
    xCollis* colls = (xCollis*)data;
    dist *= cbray.max_t;
    if (dist >= colls->dist) return tri;

    if (sector != NULL)
    {
        colls->oid = sector->polygons[tri->index].matIndex;
    }
    else if (sCollidingJSP != 0)
    {
        colls->oid = JSPTri(tri)->matIndex;
        if (JSPTri(tri)->flags & 0x10) colls->flags |= 0x20000;
        else colls->flags &= ~0x20000;
    }
    else
    {
        colls->oid = tri->index;
    }

    colls->dist = dist;
    colls->flags |= 1;
    colls->tri.index = tri->index;
    if (colls->flags & 0x200)
    {
        colls->norm = *(const xVec3*)&tri->normal;
    }
    return tri;
}

RpCollisionTriangle* rayHitsEnvBackwardCB(RpIntersection*, RpWorldSector* sector,
                                          RpCollisionTriangle* tri, F32 dist, void* data)
{
    xCollis* colls = (xCollis*)data;
    dist = (1.0f - dist) * cbray.max_t;
    if (dist >= colls->dist) return tri;

    if (sector != NULL) colls->oid = sector->polygons[tri->index].matIndex;
    else if (sCollidingJSP != 0) colls->oid = JSPTri(tri)->matIndex;
    else colls->oid = tri->index;

    colls->dist = dist;
    colls->flags |= 1;
    colls->tri.index = tri->index;
    return tri;
}

RpCollisionTriangle* rayHitsModelCB(RpIntersection* isx, RpCollisionTriangle* tri, F32 dist, void* data)
{
    return rayHitsEnvCB(isx, NULL, tri, dist, data);
}

RpCollisionTriangle* rayHitsModelBackwardCB(RpIntersection* isx, RpCollisionTriangle* tri, F32 dist, void* data)
{
    return rayHitsEnvBackwardCB(isx, NULL, tri, dist, data);
}

void build_ray_isx(const xRay3* r, RpIntersection* isx)
{
    isx->type = rpINTERSECTLINE;
    if (r->flags & 0x400)
    {
        isx->t.line.start.x = r->origin.x + r->dir.x * r->min_t;
        isx->t.line.start.y = r->origin.y + r->dir.y * r->min_t;
        isx->t.line.start.z = r->origin.z + r->dir.z * r->min_t;
    }
    else
    {
        isx->t.line.start.x = r->origin.x;
        isx->t.line.start.y = r->origin.y;
        isx->t.line.start.z = r->origin.z;
    }

    F32 len = 1.0f;
    if (r->flags & 0x800)
    {
        len = (r->flags & 0x400) ? (r->max_t - r->min_t) : r->max_t;
    }
    isx->t.line.end.x = isx->t.line.start.x + r->dir.x * len;
    isx->t.line.end.y = isx->t.line.start.y + r->dir.y * len;
    isx->t.line.end.z = isx->t.line.start.z + r->dir.z * len;
}
struct EnvSphere1Handler
{
    xCollis* coll;
    F32 radius;
    bool operator()(const xClumpCollBSPTriangle*, const PspClumpSphereHit& hit) const
    {
        if (coll->flags == 0)
        {
            coll->flags |= 1;
            return false;
        }
        if (hit.dist <= 0.0f || hit.dist >= radius || hit.dist >= coll->dist)
        {
            return true;
        }
        coll->dist = hit.dist;
        if (coll->flags & 0x200)
        {
            coll->norm.x = hit.normal.x;
            coll->norm.y = hit.normal.y;
            coll->norm.z = hit.normal.z;
        }
        if (coll->flags & 0x400)
        {
            coll->tohit.x = hit.tohit.x;
            coll->tohit.y = hit.tohit.y;
            coll->tohit.z = hit.tohit.z;
        }
        if (coll->flags & 0x800)
        {
            F32 scale = 1.0f - (radius / coll->dist) - 1e-5f;
            coll->depen.x = hit.tohit.x * scale;
            coll->depen.y = hit.tohit.y * scale;
            coll->depen.z = hit.tohit.z * scale;
        }
        if (coll->flags & 0x1000)
        {
            const F32 inv = (hit.dist > 1e-6f) ? (1.0f / hit.dist) : 0.0f;
            coll->hdng.x = hit.tohit.x * inv;
            coll->hdng.y = hit.tohit.y * inv;
            coll->hdng.z = hit.tohit.z * inv;
        }
        coll->flags |= 1;
        return true;
    }
};

struct EnvSphere3Handler
{
    xCollis* colls;
    F32 radius;
    bool operator()(const xClumpCollBSPTriangle* tri, const PspClumpSphereHit& hit) const
    {
        const F32 dist = hit.dist;
        const xVec3 tohit = { hit.tohit.x, hit.tohit.y, hit.tohit.z };
        xVec3 hdng;
        U8 idx = 0;
        if (SQR(tohit.y) > SQR(tohit.x) + SQR(tohit.z))
        {
            idx = FLOOR;
            if (FLOOR == 0xFF)
            {
                if (cbnumcs >= cbmaxcs) return false;
                idx = FLOOR = cbnumcs++;
            }
            else if (tohit.y < 0.0f)
            {
                if (colls[idx].hdng.y > 0.0f || dist < colls[idx].dist ||
                    ((colls[0].flags & 0x200) && fabsf(dist - colls[idx].dist) < 0.001f && hit.normal.y > colls[idx].norm.y))
                {
                    idx = FLOOR;
                }
                else return true;
            }
            else
            {
                if (colls[idx].hdng.y > 0.0f &&
                    (dist < colls[idx].dist ||
                     ((colls[0].flags & 0x200) && fabsf(dist - colls[idx].dist) < 0.001f && hit.normal.y > colls[idx].norm.y)))
                {
                    idx = FLOOR;
                }
                else return true;
            }
            const F32 inv = 1.0f / dist;
            hdng.x = tohit.x * inv; hdng.y = tohit.y * inv; hdng.z = tohit.z * inv;
        }
        else
        {
            if (NEXT2 == 0xFF)
            {
                if (OTHER == 0xFF)
                {
                    if (cbnumcs >= cbmaxcs) return false;
                    idx = OTHER = cbnumcs++;
                    const F32 inv = 1.0f / dist;
                    hdng.x = tohit.x * inv; hdng.y = tohit.y * inv; hdng.z = tohit.z * inv;
                }
                else
                {
                    const F32 inv = 1.0f / dist;
                    hdng.x = tohit.x * inv; hdng.y = tohit.y * inv; hdng.z = tohit.z * inv;
                    F32 dot = xVec3Dot(&hdng, &colls[OTHER].hdng);
                    if (fabsf(dot) > 0.70710677f)
                    {
                        if (dist < colls[OTHER].dist) idx = OTHER;
                        else return true;
                    }
                    else
                    {
                        if (cbnumcs >= cbmaxcs)
                        {
                            if (dist < colls[OTHER].dist) idx = OTHER;
                            else return true;
                        }
                        else
                        {
                            idx = NEXT2 = cbnumcs++;
                            if (dist < colls[OTHER].dist)
                            {
                                idx = OTHER;
                                OTHER = NEXT2;
                                NEXT2 = idx;
                                idx = OTHER;
                            }
                        }
                    }
                }
            }
            else
            {
                if (dist > colls[NEXT2].dist) return true;
                const F32 inv = 1.0f / dist;
                hdng.x = tohit.x * inv; hdng.y = tohit.y * inv; hdng.z = tohit.z * inv;
                F32 odot = xVec3Dot(&hdng, &colls[OTHER].hdng);
                if (dist < colls[OTHER].dist)
                {
                    if (fabsf(odot) > 0.70710677f)
                    {
                        F32 ndot = xVec3Dot(&hdng, &colls[NEXT2].hdng);
                        if (fabsf(ndot) > 0.70710677f)
                        {
                            U8 keep = (NEXT2 < OTHER) ? NEXT2 : OTHER;
                            U8 drop = (NEXT2 > OTHER) ? NEXT2 : OTHER;
                            OTHER = keep;
                            idx = keep;
                            NEXT2 = 0xFF;
                            cbnumcs--;
                            if (drop != cbnumcs)
                            {
                                colls[drop] = colls[cbnumcs];
                                if (FLOOR == cbnumcs) FLOOR = drop;
                                else if (OTHER == cbnumcs) OTHER = drop;
                            }
                            colls[cbnumcs].flags &= ~0x1;
                            colls[cbnumcs].dist = FLOAT_MAX;
                        }
                        else idx = OTHER;
                    }
                    else idx = NEXT2;
                }
                else
                {
                    if (fabsf(odot) > 0.70710677f) return true;
                    idx = NEXT2;
                }
            }
        }
        if (idx >= cbmaxcs) return false;
        colls[idx].dist = dist;
        colls[idx].hdng = hdng;
        if (colls[0].flags & 0x200)
        {
            colls[idx].norm.x = hit.normal.x;
            colls[idx].norm.y = hit.normal.y;
            colls[idx].norm.z = hit.normal.z;
        }
        if (colls[0].flags & 0x400) colls[idx].tohit = tohit;
        if (colls[0].flags & 0x800)
        {
            F32 scale = dist - radius;
            colls[idx].depen.x = hdng.x * scale;
            colls[idx].depen.y = hdng.y * scale;
            colls[idx].depen.z = hdng.z * scale;
        }
        colls[idx].flags |= 1;
        colls[idx].oid = tri->matIndex;
        colls[idx].tri.index = (U32)(uintptr_t)tri;
        if (cbnumcs == cbmaxcs) return false;
        return true;
    }
};

struct EnvSphere4Handler
{
    xCollis* colls;
    const xMat3x3* mat;
    bool operator()(const xClumpCollBSPTriangle* tri, const PspClumpSphereHit& hit) const
    {
        xVec3 tohit = { hit.tohit.x, hit.tohit.y, hit.tohit.z };
        xCollis temp;
        temp.flags = (tri->flags & 0x10) ? 0x20000 : 0;
        temp.optr = NULL;
        U8 idx = xCollideGetCollsIdx(&temp, &tohit, mat);

        xCollis* c = &colls[idx & 0xFF];
        F32 ddist = hit.dist - c->dist;
        if (!(ddist < 0.0f || (ddist < 0.001f && c->norm.y > hit.normal.y)))
        {
            return true;
        }

        c->dist = hit.dist;
        c->tohit = tohit;
        c->norm.x = hit.normal.x;
        c->norm.y = hit.normal.y;
        c->norm.z = hit.normal.z;
        c->tri.index = (U32)(uintptr_t)tri;
        c->flags |= 1;
        if (tri->flags & 0x10) c->flags |= 0x20000;
        c->oid = tri->matIndex;
        return true;
    }
};
} // namespace

extern "C" void psp_collide_reset_stats(void)
{
    memset(&s_coll_stats, 0, sizeof(s_coll_stats));
}

extern "C" void psp_collide_get_stats(PspCollideStats* out)
{
    if (out) *out = s_coll_stats;
}

void iCollideInit(xScene*)
{
    psp_collide_reset_stats();
}

void iCollideFastInit(xScene*)
{
}

RpCollisionTriangle* sphereHitsEnvCB(RpIntersection* isx, RpWorldSector*,
                                     RpCollisionTriangle* tri, F32 dist, void* data)
{
    xCollis* coll = (xCollis*)data;
    F32 radius = isx->t.sphere.radius;
    xVec3 tohit;

    if (coll->flags == 0)
    {
        coll->flags |= 1;
        return NULL;
    }

    dist = FLOAT_MAX;
    proper_sphere_isect_tri((const xVec3*)&isx->t.sphere.center, radius, &tohit, &dist, tri);
    if (dist <= 0.0f || dist >= radius || dist >= coll->dist)
    {
        return tri;
    }

    coll->dist = dist;
    if (coll->flags & 0x200) xVec3Copy(&coll->norm, (const xVec3*)&tri->normal);
    if (coll->flags & 0x400) xVec3Copy(&coll->tohit, &tohit);
    if (coll->flags & 0x800)
    {
        F32 scale = 1.0f - (radius / coll->dist) - 1e-5f;
        xVec3Copy(&coll->depen, &tohit);
        xVec3SMulBy(&coll->depen, scale);
    }
    if (coll->flags & 0x1000) xVec3Normalize(&coll->hdng, &tohit);
    coll->flags |= 1;
    return tri;
}

U32 iSphereHitsEnv(const xSphere* b, const xEnv* env, xCollis* coll)
{
    if (!b || !env || !env->geom || !coll)
    {
        if (coll) coll->flags &= ~1;
        return 0;
    }

    RpIntersection isx;
    isx.type = rpINTERSECTSPHERE;
    memcpy(&isx.t.sphere, b, sizeof(xSphere));

    coll->flags &= ~1;
    coll->dist = FLOAT_MAX;
    s_coll_stats.env_sphere_queries++;

    if (env->geom->jsp != NULL && env->geom->jsp->colltree != NULL)
    {
        EnvSphere1Handler handler = { coll, b->r };
        psp_clump_sphere_for_all_hits<xClumpCollBSPTree, xClumpCollBSPBranchNode, xClumpCollBSPTriangle>(
            env->geom->jsp->colltree, xClumpColl_FilterFlags,
            b->center.x, b->center.y, b->center.z, b->r, handler);
    }
    else
    {
        if (env->geom->world) RpCollisionWorldForAllIntersections(env->geom->world, &isx, sphereHitsEnvCB, coll);
        if (env->geom->collision) RpCollisionWorldForAllIntersections(env->geom->collision, &isx, sphereHitsEnvCB, coll);
    }

    if (coll->flags & 1) s_coll_stats.env_sphere_hits++;
    return coll->flags & 1;
}

S32 iSphereHitsEnv3(const xSphere* b, const xEnv* env, xCollis* colls, U8 ncolls, F32 sth)
{
    if (!b || !env || !env->geom || !colls || ncolls == 0) return 0;

    RpIntersection isx;
    isx.type = rpINTERSECTSPHERE;
    memcpy(&isx.t.sphere, b, sizeof(xSphere));

    for (U8 idx = 0; idx < ncolls; ++idx)
    {
        colls[idx].flags &= ~1;
        colls[idx].dist = FLOAT_MAX;
    }

    cbath = sth;
    cbnumcs = 0;
    cbmaxcs = ncolls;
    OTHER = 0xFF;
    NEXT2 = 0xFF;
    FLOOR = 0xFF;
    s_coll_stats.env_sphere_queries++;

    if (env->geom->jsp != NULL && env->geom->jsp->colltree != NULL)
    {
        EnvSphere3Handler handler = { colls, b->r };
        psp_clump_sphere_for_all_hits<xClumpCollBSPTree, xClumpCollBSPBranchNode, xClumpCollBSPTriangle>(
            env->geom->jsp->colltree, xClumpColl_FilterFlags,
            b->center.x, b->center.y, b->center.z, b->r, handler);
    }
    else
    {
        if (env->geom->world) RpCollisionWorldForAllIntersections(env->geom->world, &isx, sphereHitsEnv3CB, colls);
        if (env->geom->collision) RpCollisionWorldForAllIntersections(env->geom->collision, &isx, sphereHitsEnv3CB, colls);
    }

    if (cbnumcs > 0) s_coll_stats.env_sphere_hits++;
    return cbnumcs;
}

S32 iSphereHitsEnv4(const xSphere* b, const xEnv* env, const xMat3x3* mat, xCollis* colls)
{
    if (!b || !env || !env->geom || !colls) return 0;

    RpIntersection isx;
    isx.type = rpINTERSECTSPHERE;
    memcpy(&isx.t.sphere, b, sizeof(xSphere));

    cbmat = mat;
    s_coll_stats.env_sphere_queries++;

    xCollis* c = colls;
    xCollis* cend = colls + 6;

    if (env->geom->jsp != NULL && env->geom->jsp->colltree != NULL)
    {
        EnvSphere4Handler handler = { colls, mat };
        psp_clump_sphere_for_all_hits<xClumpCollBSPTree, xClumpCollBSPBranchNode, xClumpCollBSPTriangle>(
            env->geom->jsp->colltree, xClumpColl_FilterFlags,
            b->center.x, b->center.y, b->center.z, b->r, handler);
    }
    else if (env->geom->world)
    {
        RpCollisionWorldForAllIntersections(env->geom->world, &isx, sphereHitsEnv4CB, colls);
    }

    for (c = colls; c < cend; ++c)
    {
        if (c->flags & 1) c->oid += 0x10000;
    }

    if (env->geom->collision != NULL)
    {
        RpCollisionWorldForAllIntersections(env->geom->collision, &isx, sphereHitsEnv4CB, colls);
        for (c = colls; c < cend; ++c)
        {
            if (c->flags & 1)
            {
                if (c->oid < 0x10000) c->oid += 0x10000;
                else c->oid -= 0x10000;
            }
        }
    }

    S32 numcs = 0;
    for (c = colls; c < cend; ++c)
    {
        if ((c->flags & 1) == 0) continue;
        numcs++;
        F32 s = (c->dist > 1e-6f) ? (1.0f / c->dist) : 0.0f;
        c->hdng.x = c->tohit.x * s;
        c->hdng.y = c->tohit.y * s;
        c->hdng.z = c->tohit.z * s;

        F32 dep = (c->dist - b->r < 0.0f) ? (c->dist - b->r) : 0.0f;
        c->depen.x = c->hdng.x * dep;
        c->depen.y = c->hdng.y * dep;
        c->depen.z = c->hdng.z * dep;

        if (xVec3Dot(&c->hdng, &c->norm) > 0.0f)
        {
            c->norm.x = -c->norm.x;
            c->norm.y = -c->norm.y;
            c->norm.z = -c->norm.z;
        }
    }

    if (numcs > 0) s_coll_stats.env_sphere_hits++;
    return numcs;
}

S32 iSphereHitsModel3(const xSphere* b, const xModelInstance* m, xCollis* colls, U8 ncolls, F32 sth)
{
    if (!b || !m || !m->Data || !m->Mat || !colls || ncolls == 0) return 0;

    if (m->Flags & 0x800)
    {
        if ((m->Flags & 0x1800) == 0x800) psp_rw_bump_anim_coll_epoch();
        xModelAnimCollApply(*m);
    }

    for (U8 idx = 0; idx < ncolls; ++idx)
    {
        if (colls[idx].flags & 0x2000) colls[idx].flags |= 0x400;
        colls[idx].flags &= ~1;
        colls[idx].dist = FLOAT_MAX;
    }

    RpIntersection isx;
    isx.type = rpINTERSECTSPHERE;
    memcpy(&isx.t.sphere, b, sizeof(xSphere));

    xMat4x3* mat = (xMat4x3*)m->Mat;
    if (m->Data->object.object.parent)
    {
        RwFrameTransform((RwFrame*)m->Data->object.object.parent, (RwMatrix*)mat, rwCOMBINEREPLACE);
    }

    F32 mscale = xVec3Length(&mat->right);
    if (mscale <= 1e-6f) mscale = 1.0f;
    xMat4x3Tolocal((xVec3*)&cbisx_local.t.sphere.center, mat, &b->center);
    cbisx_local.t.sphere.radius = b->r / mscale;

    cbath = sth;
    cbnumcs = 0;
    cbmaxcs = ncolls;
    OTHER = 0xFF;
    NEXT2 = 0xFF;
    FLOOR = 0xFF;
    s_coll_stats.model_sphere_queries++;

    RpAtomicForAllIntersections(m->Data, &isx, sphereHitsModel3CB, colls);

    if ((colls->flags & 0x1F00) && cbnumcs > 0)
    {
        xMat3x3 mnormal;
        xMat3x3Normalize(&mnormal, mat);
        for (U8 i = 0; i < cbnumcs; ++i)
        {
            if ((colls[i].flags & 1) == 0) continue;
            if (colls[i].flags & 0x2000)
            {
                xCollideCalcTri(colls[i].tri, *m, *(xVec3*)&cbisx_local.t.sphere.center, colls[i].tohit);
            }
            xMat3x3RMulVec(&colls[i].tohit, mat, &colls[i].tohit);
            xMat3x3RMulVec(&colls[i].depen, mat, &colls[i].depen);
            xMat3x3RMulVec(&colls[i].hdng, &mnormal, &colls[i].hdng);
            xMat3x3RMulVec(&colls[i].norm, &mnormal, &colls[i].norm);
            colls[i].dist *= mscale;
        }
    }

    if (m->Flags & 0x800)
    {
        xModelAnimCollRestore(*m);
    }

    if (cbnumcs > 0) s_coll_stats.model_sphere_hits++;
    return cbnumcs;
}

U32 iRayHitsEnv(const xRay3* r, const xEnv* env, xCollis* coll)
{
    if (!r || !env || !env->geom || !coll)
    {
        if (coll) coll->flags &= ~1;
        return 0;
    }

    RpIntersection isx;
    build_ray_isx(r, &isx);

    coll->flags &= ~1;
    coll->dist = FLOAT_MAX;
    cbray = *r;
    if ((r->flags & 0x800) == 0) cbray.max_t = 1.0f;
    if (r->flags & 0x400) cbray.max_t -= cbray.min_t;
    s_coll_stats.env_ray_queries++;

    if (env->geom->jsp != NULL && env->geom->jsp->colltree != NULL)
    {
        const F32 sx = isx.t.line.start.x;
        const F32 sy = isx.t.line.start.y;
        const F32 sz = isx.t.line.start.z;
        const F32 dx = isx.t.line.end.x - sx;
        const F32 dy = isx.t.line.end.y - sy;
        const F32 dz = isx.t.line.end.z - sz;
        const PspClumpRayHit hit = psp_clump_ray_nearest_hit<xClumpCollBSPTree, xClumpCollBSPBranchNode, xClumpCollBSPTriangle>(
            env->geom->jsp->colltree, xClumpColl_FilterFlags,
            sx, sy, sz, dx, dy, dz, (coll->flags & 0x200) ? 1 : 0);
        if (hit.hit)
        {
            const F32 dist = hit.t * cbray.max_t;
            if (dist < coll->dist)
            {
                const xClumpCollBSPTriangle* tri = (const xClumpCollBSPTriangle*)hit.tri;
                coll->oid = tri->matIndex;
                if (tri->flags & 0x10) coll->flags |= 0x20000;
                else coll->flags &= ~0x20000;
                coll->dist = dist;
                coll->flags |= 1;
                coll->tri.index = (U32)(uintptr_t)tri;
                if (coll->flags & 0x200)
                {
                    coll->norm.x = hit.normal.x;
                    coll->norm.y = hit.normal.y;
                    coll->norm.z = hit.normal.z;
                }
            }
        }
    }
    else
    {
        if (env->geom->world) RpCollisionWorldForAllIntersections(env->geom->world, &isx, rayHitsEnvCB, coll);
        if (env->geom->collision) RpCollisionWorldForAllIntersections(env->geom->collision, &isx, rayHitsEnvCB, coll);
    }

    RwV3d tmp = isx.t.line.start;
    isx.t.line.start = isx.t.line.end;
    isx.t.line.end = tmp;

    if (env->geom->world) RpCollisionWorldForAllIntersections(env->geom->world, &isx, rayHitsEnvBackwardCB, coll);
    if (env->geom->collision) RpCollisionWorldForAllIntersections(env->geom->collision, &isx, rayHitsEnvBackwardCB, coll);

    if (r->flags & 0x400) coll->dist += cbray.min_t;
    if (coll->flags & 1) s_coll_stats.env_ray_hits++;
    return coll->flags & 1;
}

U32 iRayHitsModel(const xRay3* r, const xModelInstance* m, xCollis* coll)
{
    if (!r || !m || !m->Data || !m->Mat || !coll)
    {
        if (coll) coll->flags &= ~1;
        return 0;
    }

    if (m->Flags & 0x800)
    {
        if ((m->Flags & 0x1800) == 0x800) psp_rw_bump_anim_coll_epoch();
        xModelAnimCollApply(*m);
    }

    RpIntersection isx;
    build_ray_isx(r, &isx);

    cbray = *r;
    if ((r->flags & 0x800) == 0) cbray.max_t = 1.0f;
    if (r->flags & 0x400) cbray.max_t -= cbray.min_t;

    xMat4x3* mat = (xMat4x3*)m->Mat;
    if (m->Data->object.object.parent)
    {
        RwFrameTransform((RwFrame*)m->Data->object.object.parent, (RwMatrix*)mat, rwCOMBINEREPLACE);
    }

    F32 len = xVec3Length(&mat->right);
    if (len <= 1e-6f) len = 1.0f;
    cbray.max_t /= len;
    coll->flags &= ~1;
    coll->dist = FLOAT_MAX;
    if (coll->flags & 0x2000) coll->flags |= 0x400;
    s_coll_stats.model_ray_queries++;

    // segment_intersects_triangle() already handles both front- and back-facing triangles,
    // so a single forward pass covers all hits without scanning the geometry twice.
    RpAtomicForAllIntersections(m->Data, &isx, rayHitsModelCB, coll);

    if (coll->flags & 1) coll->dist *= len;
    if ((coll->flags & 1) && (r->flags & 0x400)) coll->dist += cbray.min_t;

    if ((coll->flags & 0x2000) && (coll->flags & 1))
    {
        xVec3 center;
        xVec3 heading;
        xMat4x3Tolocal(&center, mat, &r->origin);
        xMat4x3Tolocal(&heading, mat, &coll->tohit);
        xCollideCalcTri(coll->tri, *m, center, heading);
    }

    if (m->Flags & 0x800)
    {
        xModelAnimCollRestore(*m);
    }

    if (coll->flags & 1) s_coll_stats.model_ray_hits++;
    return coll->flags & 1;
}

void iSphereForModel(xSphere* o, const xModelInstance* m)
{
    if (!o) return;
    memset(o, 0, sizeof(*o));
    if (!m || !m->Data || !m->Data->geometry) return;

    RpAtomic* imodel = m->Data;
    RpGeometry* geom = imodel->geometry;
    if (!geom->triangles || !geom->morphTarget || !geom->morphTarget[0].verts || geom->numVertices <= 0)
    {
        o->center.x = imodel->boundingSphere.center.x;
        o->center.y = imodel->boundingSphere.center.y;
        o->center.z = imodel->boundingSphere.center.z;
        o->r = imodel->boundingSphere.radius;
        return;
    }

    RpMorphTarget* mtgt = geom->morphTarget;
    iSphereInitBoundVec(o, (xVec3*)mtgt->verts);
    for (S32 idx = 1; idx < geom->numVertices; ++idx)
    {
        iSphereBoundVec(o, o, (xVec3*)&mtgt->verts[idx]);
    }
}

void iBoxForModelLocal(xBox* o, const xModelInstance* m)
{
    if (!o) return;
    memset(o, 0, sizeof(*o));
    if (!m || !m->Data || !m->Data->geometry) return;

    RpAtomic* imodel = m->Data;
    RpGeometry* geom = imodel->geometry;
    if (!geom->triangles || !geom->morphTarget || !geom->morphTarget[0].verts || geom->numVertices <= 0)
    {
        o->lower.x = imodel->boundingSphere.center.x - imodel->boundingSphere.radius;
        o->lower.y = imodel->boundingSphere.center.y - imodel->boundingSphere.radius;
        o->lower.z = imodel->boundingSphere.center.z - imodel->boundingSphere.radius;
        o->upper.x = imodel->boundingSphere.center.x + imodel->boundingSphere.radius;
        o->upper.y = imodel->boundingSphere.center.y + imodel->boundingSphere.radius;
        o->upper.z = imodel->boundingSphere.center.z + imodel->boundingSphere.radius;
        return;
    }

    RpMorphTarget* mtgt = geom->morphTarget;
    iBoxInitBoundVec(o, (xVec3*)mtgt->verts);
    for (S32 idx = 1; idx < geom->numVertices; ++idx)
    {
        iBoxBoundVec(o, o, (xVec3*)&mtgt->verts[idx]);
    }
}

void iBoxForModel(xBox* o, const xModelInstance* m)
{
    if (!o) return;
    iBoxForModelLocal(o, m);
    if (m && m->Mat)
    {
        xVec3AddTo(&o->upper, (xVec3*)&m->Mat->pos);
        xVec3AddTo(&o->lower, (xVec3*)&m->Mat->pos);
    }
}
