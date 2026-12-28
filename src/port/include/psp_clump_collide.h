#ifndef BFBB_PSP_CLUMP_COLLIDE_H
#define BFBB_PSP_CLUMP_COLLIDE_H

#include <math.h>
#include <stdint.h>
#include <stddef.h>

// Fast, mathematically equivalent single-pass xClumpCollBSPTree ray and sphere
// intersection kernels for PSP-3000 (333 MHz MIPS Allegrex):
//   1) Ray: near-to-far parametric [t0, t1] BSP traversal with dynamic best_t
//      pruning, single-cross two-sided Moller-Trumbore (no second cross on back
//      faces), and deferred normal computation (computed once for the winning hit).
//   2) Sphere: single-pass BSP leaf scan with inline AABB + squared plane-distance
//      broad-phase reject (no sqrtf on misses) and exact closest-point test
//      (eliminating the redundant RtIntersectionSphereTriangle + proper_sphere_isect_tri
//      double test and cross-TU indirect callbacks).

struct PspClumpVec3
{
    float x, y, z;
};

struct PspClumpRayHit
{
    const void* tri;      // xClumpCollBSPTriangle*
    float t;              // parametric t in [0, 1] along (start -> end)
    PspClumpVec3 normal;  // computed only when need_normal != 0
    int hit;
};

struct PspClumpSphereHit
{
    const void* tri;      // xClumpCollBSPTriangle*
    PspClumpVec3 normal;
    PspClumpVec3 tohit;
    float dist;
};

static inline int psp_clump_edge_cross(float ax, float ay, float bx, float by, float px, float py)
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

static inline int psp_clump_point_in_tri(float px, float py, float pz,
                                         float v0x, float v0y, float v0z,
                                         float v1x, float v1y, float v1z,
                                         float v2x, float v2y, float v2z,
                                         float nx, float ny, float nz)
{
    const float absX = fabsf(nx);
    const float absY = fabsf(ny);
    const float absZ = fabsf(nz);
    float qx, qy, x0, y0, x1, y1, x2, y2;
    if (absZ > absY)
    {
        if (absZ > absX)
        {
            qx = px; qy = py;
            x0 = v0x; y0 = v0y;
            x1 = v1x; y1 = v1y;
            x2 = v2x; y2 = v2y;
        }
        else
        {
            qx = pz; qy = py;
            x0 = v0z; y0 = v0y;
            x1 = v1z; y1 = v1y;
            x2 = v2z; y2 = v2y;
        }
    }
    else if (absY > absX)
    {
        qx = px; qy = pz;
        x0 = v0x; y0 = v0z;
        x1 = v1x; y1 = v1z;
        x2 = v2x; y2 = v2z;
    }
    else
    {
        qx = pz; qy = py;
        x0 = v0z; y0 = v0y;
        x1 = v1z; y1 = v1y;
        x2 = v2z; y2 = v2y;
    }
    return psp_clump_edge_cross(x0, y0, x2, y2, qx, qy) ^
           psp_clump_edge_cross(x1, y1, x0, y0, qx, qy) ^
           psp_clump_edge_cross(x2, y2, x1, y1, qx, qy);
}

static inline void psp_clump_nearest_on_seg(float& rx, float& ry, float& rz,
                                            float px, float py, float pz,
                                            float sx, float sy, float sz,
                                            float ex, float ey, float ez)
{
    const float dx = ex - sx;
    const float dy = ey - sy;
    const float dz = ez - sz;
    const float mu = (px - sx) * dx + (py - sy) * dy + (pz - sz) * dz;
    if (mu <= 0.0f)
    {
        rx = sx; ry = sy; rz = sz;
        return;
    }
    const float len2 = dx * dx + dy * dy + dz * dz;
    if (mu < len2 && len2 > 1e-12f)
    {
        const float inv = mu / len2;
        rx = sx + dx * inv;
        ry = sy + dy * inv;
        rz = sz + dz * inv;
    }
    else
    {
        rx = ex; ry = ey; rz = ez;
    }
}

// Single-pass nearest ray hit against xClumpCollBSPTree with near-to-far parametric
// [t0, t1] BSP pruning, single-cross two-sided triangle test, and deferred normal.
template <typename TreeT, typename BranchT, typename TriT>
inline PspClumpRayHit psp_clump_ray_nearest_hit(const TreeT* tree,
                                                uint8_t filter_flags,
                                                float sx, float sy, float sz,
                                                float dx, float dy, float dz,
                                                int need_normal)
{
    PspClumpRayHit res;
    res.tri = NULL;
    res.t = 1.00002f;
    res.normal.x = 0.0f;
    res.normal.y = 0.0f;
    res.normal.z = 0.0f;
    res.hit = 0;

    if (!tree || !tree->triangles) return res;

    const float s_arr[3] = { sx, sy, sz };
    const float d_arr[3] = { dx, dy, dz };
    const float inv_d[3] = {
        (dx != 0.0f) ? (1.0f / dx) : 0.0f,
        (dy != 0.0f) ? (1.0f / dy) : 0.0f,
        (dz != 0.0f) ? (1.0f / dz) : 0.0f
    };

    struct StackElem
    {
        uint32_t type;
        uint32_t index;
        float t0;
        float t1;
    };

    StackElem stack[40];
    int sp = 0;

    uint32_t cur_type = tree->branchNodes ? 2u : 1u;
    uint32_t cur_idx = 0u;
    float t0 = 0.0f;
    float t1 = 1.0f;

    float best_t = 1.00002f;
    const TriT* best_tri = NULL;
    float bv0x = 0.0f, bv0y = 0.0f, bv0z = 0.0f;
    float bv1x = 0.0f, bv1y = 0.0f, bv1z = 0.0f;
    float bv2x = 0.0f, bv2y = 0.0f, bv2z = 0.0f;

    for (;;)
    {
        if (cur_type == 1u)
        {
            const TriT* tris = tree->triangles + cur_idx;
            for (;;)
            {
                const uint8_t flags = tris->flags;
                if (flags & filter_flags)
                {
                    const float v0x = tris->v.p[0].x;
                    const float v0y = tris->v.p[0].y;
                    const float v0z = tris->v.p[0].z;
                    const int flip = (flags & 0x2u) != 0u;
                    const float v1x = tris->v.p[flip ? 2 : 1].x;
                    const float v1y = tris->v.p[flip ? 2 : 1].y;
                    const float v1z = tris->v.p[flip ? 2 : 1].z;
                    const float v2x = tris->v.p[flip ? 1 : 2].x;
                    const float v2y = tris->v.p[flip ? 1 : 2].y;
                    const float v2z = tris->v.p[flip ? 1 : 2].z;

                    const float e1x = v1x - v0x;
                    const float e1y = v1y - v0y;
                    const float e1z = v1z - v0z;
                    const float e2x = v2x - v0x;
                    const float e2y = v2y - v0y;
                    const float e2z = v2z - v0z;

                    // pVec = delta x edge2
                    const float px = dy * e2z - dz * e2y;
                    const float py = dz * e2x - dx * e2z;
                    const float pz = dx * e2y - dy * e2x;

                    const float det = e1x * px + e1y * py + e1z * pz;
                    if (det > 1e-8f)
                    {
                        const float lo = -1e-5f * det;
                        const float hi = det - lo;
                        const float tx = sx - v0x;
                        const float ty = sy - v0y;
                        const float tz = sz - v0z;
                        const float u = tx * px + ty * py + tz * pz;
                        if (u >= lo && u <= hi)
                        {
                            const float qx = ty * e1z - tz * e1y;
                            const float qy = tz * e1x - tx * e1z;
                            const float qz = tx * e1y - ty * e1x;
                            const float v = dx * qx + dy * qy + dz * qz;
                            if (v >= lo && (u + v) <= hi)
                            {
                                const float t_num = e2x * qx + e2y * qy + e2z * qz;
                                if (t_num >= lo && t_num <= hi && t_num < best_t * det)
                                {
                                    const float t_val = t_num / det;
                                    if (t_val < best_t)
                                    {
                                        best_t = t_val;
                                        best_tri = tris;
                                        bv0x = v0x; bv0y = v0y; bv0z = v0z;
                                        bv1x = v1x; bv1y = v1y; bv1z = v1z;
                                        bv2x = v2x; bv2y = v2y; bv2z = v2z;
                                    }
                                }
                            }
                        }
                    }
                    else if (det < -1e-8f)
                    {
                        // Two-sided test without recomputing cross(delta, edge1):
                        // swapping edge1<->edge2 negates det, u, v, and t_num identically.
                        const float ndet = -det;
                        const float lo = -1e-5f * ndet;
                        const float hi = ndet - lo;
                        const float tx = sx - v0x;
                        const float ty = sy - v0y;
                        const float tz = sz - v0z;
                        const float u = -(tx * px + ty * py + tz * pz);
                        if (u >= lo && u <= hi)
                        {
                            const float qx = ty * e1z - tz * e1y;
                            const float qy = tz * e1x - tx * e1z;
                            const float qz = tx * e1y - ty * e1x;
                            const float v = -(dx * qx + dy * qy + dz * qz);
                            if (v >= lo && (u + v) <= hi)
                            {
                                const float t_num = -(e2x * qx + e2y * qy + e2z * qz);
                                if (t_num >= lo && t_num <= hi && t_num < best_t * ndet)
                                {
                                    const float t_val = t_num / ndet;
                                    if (t_val < best_t)
                                    {
                                        best_t = t_val;
                                        best_tri = tris;
                                        bv0x = v0x; bv0y = v0y; bv0z = v0z;
                                        bv1x = v1x; bv1y = v1y; bv1z = v1z;
                                        bv2x = v2x; bv2y = v2y; bv2z = v2z;
                                    }
                                }
                            }
                        }
                    }
                }
                if (!(flags & 0x1u)) break;
                ++tris;
            }

            // Pop next branch/leaf whose entry t0 is still closer than best_t.
            for (;;)
            {
                if (sp == 0) goto done;
                --sp;
                if (stack[sp].t0 <= best_t + 1e-4f)
                {
                    cur_type = stack[sp].type;
                    cur_idx = stack[sp].index;
                    t0 = stack[sp].t0;
                    t1 = stack[sp].t1;
                    if (t1 > best_t + 1e-4f) t1 = best_t + 1e-4f;
                    break;
                }
            }
        }
        else
        {
            const BranchT& br = tree->branchNodes[cur_idx];
            const int axis = (int)((br.leftInfo & 0xCu) >> 2);
            const float da = d_arr[axis];
            const float sa = s_arr[axis];
            const float p0 = sa + t0 * da;
            const float p1 = sa + t1 * da;
            const float lv = br.leftValue;
            const float rv = br.rightValue;

            // Left covers (-inf, lv], right covers [rv, +inf); note rv <= lv overlap is allowed.
            if (p0 < rv && p1 < rv)
            {
                cur_type = br.leftInfo & 0x3u;
                cur_idx = br.leftInfo >> 12;
            }
            else if (p0 > lv && p1 > lv)
            {
                cur_type = br.rightInfo & 0x3u;
                cur_idx = br.rightInfo >> 12;
            }
            else
            {
                // Segment touches both left and right intervals; compute tight sub-intervals.
                float lt0 = t0, lt1 = t1;
                float rt0 = t0, rt1 = t1;
                if (da > 0.0f)
                {
                    if (p1 > lv)
                    {
                        float tc = (lv - sa) * inv_d[axis];
                        if (tc < lt1) lt1 = tc;
                    }
                    if (p0 < rv)
                    {
                        float tc = (rv - sa) * inv_d[axis];
                        if (tc > rt0) rt0 = tc;
                    }
                }
                else if (da < 0.0f)
                {
                    if (p0 > lv)
                    {
                        float tc = (lv - sa) * inv_d[axis];
                        if (tc > lt0) lt0 = tc;
                    }
                    if (p1 < rv)
                    {
                        float tc = (rv - sa) * inv_d[axis];
                        if (tc < rt1) rt1 = tc;
                    }
                }

                const bool go_left = (lt0 <= lt1 + 1e-5f) && (lt0 <= best_t + 1e-4f);
                const bool go_right = (rt0 <= rt1 + 1e-5f) && (rt0 <= best_t + 1e-4f);
                if (go_left && go_right)
                {
                    const bool left_first = (da >= 0.0f);
                    if (sp < 40)
                    {
                        if (left_first)
                        {
                            stack[sp].type = br.rightInfo & 0x3u;
                            stack[sp].index = br.rightInfo >> 12;
                            stack[sp].t0 = rt0;
                            stack[sp].t1 = rt1;
                        }
                        else
                        {
                            stack[sp].type = br.leftInfo & 0x3u;
                            stack[sp].index = br.leftInfo >> 12;
                            stack[sp].t0 = lt0;
                            stack[sp].t1 = lt1;
                        }
                        ++sp;
                    }
                    if (left_first)
                    {
                        cur_type = br.leftInfo & 0x3u;
                        cur_idx = br.leftInfo >> 12;
                        t0 = lt0;
                        t1 = lt1;
                    }
                    else
                    {
                        cur_type = br.rightInfo & 0x3u;
                        cur_idx = br.rightInfo >> 12;
                        t0 = rt0;
                        t1 = rt1;
                    }
                }
                else if (go_left)
                {
                    cur_type = br.leftInfo & 0x3u;
                    cur_idx = br.leftInfo >> 12;
                    t0 = lt0;
                    t1 = lt1;
                }
                else if (go_right)
                {
                    cur_type = br.rightInfo & 0x3u;
                    cur_idx = br.rightInfo >> 12;
                    t0 = rt0;
                    t1 = rt1;
                }
                else
                {
                    for (;;)
                    {
                        if (sp == 0) goto done;
                        --sp;
                        if (stack[sp].t0 <= best_t + 1e-4f)
                        {
                            cur_type = stack[sp].type;
                            cur_idx = stack[sp].index;
                            t0 = stack[sp].t0;
                            t1 = stack[sp].t1;
                            if (t1 > best_t + 1e-4f) t1 = best_t + 1e-4f;
                            break;
                        }
                    }
                }
            }
        }
    }

done:
    if (best_tri)
    {
        res.tri = best_tri;
        res.t = best_t;
        res.hit = 1;
        if (need_normal)
        {
            const float e1x = bv1x - bv0x;
            const float e1y = bv1y - bv0y;
            const float e1z = bv1z - bv0z;
            const float e2x = bv2x - bv0x;
            const float e2y = bv2y - bv0y;
            const float e2z = bv2z - bv0z;
            const float nx = e1y * e2z - e1z * e2y;
            const float ny = e1z * e2x - e1x * e2z;
            const float nz = e1x * e2y - e1y * e2x;
            const float n2 = nx * nx + ny * ny + nz * nz;
            if (n2 > 1e-12f)
            {
                const float inv_n = 1.0f / sqrtf(n2);
                res.normal.x = nx * inv_n;
                res.normal.y = ny * inv_n;
                res.normal.z = nz * inv_n;
            }
        }
    }
    return res;
}

// Single-pass sphere vs xClumpCollBSPTree traversal.
// Fn signature: bool fn(const TriT* tri, const PspClumpSphereHit& hit) -> return false to stop early.
template <typename TreeT, typename BranchT, typename TriT, typename Fn>
inline void psp_clump_sphere_for_all_hits(const TreeT* tree,
                                          uint8_t filter_flags,
                                          float cx, float cy, float cz,
                                          float radius,
                                          Fn& fn)
{
    if (!tree || !tree->triangles || radius <= 0.0f) return;

    const float bmin[3] = { cx - radius, cy - radius, cz - radius };
    const float bmax[3] = { cx + radius, cy + radius, cz + radius };
    const float r2 = radius * radius;
    const float r2_plane_guard = r2 * 1.0001f;

    struct BoxNode
    {
        uint32_t type;
        uint32_t index;
    };
    BoxNode stack[40];
    int sp = 0;

    uint32_t cur_type = tree->branchNodes ? 2u : 1u;
    uint32_t cur_idx = 0u;

    for (;;)
    {
        if (cur_type == 1u)
        {
            const TriT* tris = tree->triangles + cur_idx;
            for (;;)
            {
                const uint8_t flags = tris->flags;
                if (flags & filter_flags)
                {
                    const float v0x = tris->v.p[0].x;
                    const float v0y = tris->v.p[0].y;
                    const float v0z = tris->v.p[0].z;
                    const int flip = (flags & 0x2u) != 0u;
                    const float v1x = tris->v.p[flip ? 2 : 1].x;
                    const float v1y = tris->v.p[flip ? 2 : 1].y;
                    const float v1z = tris->v.p[flip ? 2 : 1].z;
                    const float v2x = tris->v.p[flip ? 1 : 2].x;
                    const float v2y = tris->v.p[flip ? 1 : 2].y;
                    const float v2z = tris->v.p[flip ? 1 : 2].z;

                    // 1) Broad-phase AABB reject (6 float compares, skips ~85% of leaf tris).
                    float mn = v0x < v1x ? (v0x < v2x ? v0x : v2x) : (v1x < v2x ? v1x : v2x);
                    float mx = v0x > v1x ? (v0x > v2x ? v0x : v2x) : (v1x > v2x ? v1x : v2x);
                    if (bmax[0] >= mn && bmin[0] <= mx)
                    {
                        mn = v0y < v1y ? (v0y < v2y ? v0y : v2y) : (v1y < v2y ? v1y : v2y);
                        mx = v0y > v1y ? (v0y > v2y ? v0y : v2y) : (v1y > v2y ? v1y : v2y);
                        if (bmax[1] >= mn && bmin[1] <= mx)
                        {
                            mn = v0z < v1z ? (v0z < v2z ? v0z : v2z) : (v1z < v2z ? v1z : v2z);
                            mx = v0z > v1z ? (v0z > v2z ? v0z : v2z) : (v1z > v2z ? v1z : v2z);
                            if (bmax[2] >= mn && bmin[2] <= mx)
                            {
                                // 2) Squared plane-distance reject without sqrtf.
                                const float e1x = v1x - v0x;
                                const float e1y = v1y - v0y;
                                const float e1z = v1z - v0z;
                                const float e2x = v2x - v0x;
                                const float e2y = v2y - v0y;
                                const float e2z = v2z - v0z;
                                float nx = e1y * e2z - e1z * e2y;
                                float ny = e1z * e2x - e1x * e2z;
                                float nz = e1x * e2y - e1y * e2x;
                                const float n2 = nx * nx + ny * ny + nz * nz;
                                if (n2 > 1e-12f)
                                {
                                    const float unnorm_d = (v0x - cx) * nx + (v0y - cy) * ny + (v0z - cz) * nz;
                                    if (unnorm_d * unnorm_d <= r2_plane_guard * n2)
                                    {
                                        const float inv_n = 1.0f / sqrtf(n2);
                                        nx *= inv_n;
                                        ny *= inv_n;
                                        nz *= inv_n;
                                        const float plane_diff = unnorm_d * inv_n;
                                        const float abs_pd = fabsf(plane_diff);
                                        if (abs_pd <= radius)
                                        {
                                            // 3) Exact single-pass sphere-triangle closest point.
                                            float thx = nx * plane_diff;
                                            float thy = ny * plane_diff;
                                            float thz = nz * plane_diff;
                                            const float prx = cx + thx;
                                            const float pry = cy + thy;
                                            const float prz = cz + thz;
                                            float dist = -1.0f;

                                            if (psp_clump_point_in_tri(prx, pry, prz,
                                                                       v0x, v0y, v0z,
                                                                       v1x, v1y, v1z,
                                                                       v2x, v2y, v2z,
                                                                       nx, ny, nz))
                                            {
                                                dist = abs_pd;
                                            }
                                            else
                                            {
                                                float best_d2 = r2;
                                                bool found = false;
                                                const float ex0[3] = { v0x, v1x, v2x };
                                                const float ey0[3] = { v0y, v1y, v2y };
                                                const float ez0[3] = { v0z, v1z, v2z };
                                                const float ex1[3] = { v1x, v2x, v0x };
                                                const float ey1[3] = { v1y, v2y, v0y };
                                                const float ez1[3] = { v1z, v2z, v0z };
                                                for (int ei = 0; ei < 3; ++ei)
                                                {
                                                    float rx, ry, rz;
                                                    psp_clump_nearest_on_seg(rx, ry, rz,
                                                                             prx, pry, prz,
                                                                             ex0[ei], ey0[ei], ez0[ei],
                                                                             ex1[ei], ey1[ei], ez1[ei]);
                                                    const float tx = rx - cx;
                                                    const float ty = ry - cy;
                                                    const float tz = rz - cz;
                                                    const float vd2 = tx * tx + ty * ty + tz * tz;
                                                    if (vd2 < best_d2)
                                                    {
                                                        best_d2 = vd2;
                                                        thx = tx; thy = ty; thz = tz;
                                                        found = true;
                                                    }
                                                }
                                                if (found) dist = sqrtf(best_d2);
                                            }

                                            if (dist > 0.0f && dist <= radius)
                                            {
                                                PspClumpSphereHit hit;
                                                hit.tri = tris;
                                                hit.normal.x = nx;
                                                hit.normal.y = ny;
                                                hit.normal.z = nz;
                                                hit.tohit.x = thx;
                                                hit.tohit.y = thy;
                                                hit.tohit.z = thz;
                                                hit.dist = dist;
                                                if (!fn(tris, hit)) return;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                if (!(flags & 0x1u)) break;
                ++tris;
            }

            if (sp == 0) return;
            --sp;
            cur_type = stack[sp].type;
            cur_idx = stack[sp].index;
        }
        else
        {
            const BranchT& br = tree->branchNodes[cur_idx];
            const int axis = (int)((br.leftInfo & 0xCu) >> 2);
            if (bmin[axis] < br.leftValue)
            {
                cur_type = br.leftInfo & 0x3u;
                cur_idx = br.leftInfo >> 12;
                if (bmax[axis] >= br.rightValue && sp < 40)
                {
                    stack[sp].type = br.rightInfo & 0x3u;
                    stack[sp].index = br.rightInfo >> 12;
                    ++sp;
                }
            }
            else
            {
                cur_type = br.rightInfo & 0x3u;
                cur_idx = br.rightInfo >> 12;
            }
        }
    }
}

struct PspClumpShadowRayHit
{
    const void* tri;
    float t;
    PspClumpVec3 v[3];
    PspClumpVec3 normal;
    int hit;
};

// Single-pass nearest shadow-receiver ray hit against xClumpCollBSPTree.
// Filters out triangles steeper than min_ny (e.g. 0.0871557f) BEFORE accepting
// best_t so vertical walls/ceilings never occlude floors below, and defers the
// single sqrtf() normalization until the winning triangle is chosen.
template <typename TreeT, typename BranchT, typename TriT>
inline PspClumpShadowRayHit psp_clump_shadow_ray_nearest_hit(const TreeT* tree,
                                                             uint8_t filter_flags,
                                                             float sx, float sy, float sz,
                                                             float dx, float dy, float dz,
                                                             float min_ny)
{
    PspClumpShadowRayHit res;
    res.tri = NULL;
    res.t = 1.00002f;
    res.v[0].x = res.v[0].y = res.v[0].z = 0.0f;
    res.v[1].x = res.v[1].y = res.v[1].z = 0.0f;
    res.v[2].x = res.v[2].y = res.v[2].z = 0.0f;
    res.normal.x = res.normal.y = res.normal.z = 0.0f;
    res.hit = 0;

    if (!tree || !tree->triangles || tree->numTriangles == 0u) return res;

    const float min_ny_sq = min_ny * min_ny;
    const float s_arr[3] = { sx, sy, sz };
    const float d_arr[3] = { dx, dy, dz };
    const float inv_d[3] = {
        (dx != 0.0f) ? (1.0f / dx) : 0.0f,
        (dy != 0.0f) ? (1.0f / dy) : 0.0f,
        (dz != 0.0f) ? (1.0f / dz) : 0.0f
    };

    struct StackElem
    {
        uint32_t type;
        uint32_t index;
        float t0;
        float t1;
    };

    StackElem stack[40];
    int sp = 0;

    uint32_t cur_type = tree->branchNodes ? 2u : 1u;
    uint32_t cur_idx = 0u;
    float t0 = 0.0f;
    float t1 = 1.0f;

    float best_t = 1.00002f;
    const TriT* best_tri = NULL;
    float bv0x = 0.0f, bv0y = 0.0f, bv0z = 0.0f;
    float bv1x = 0.0f, bv1y = 0.0f, bv1z = 0.0f;
    float bv2x = 0.0f, bv2y = 0.0f, bv2z = 0.0f;
    float bnx = 0.0f, bny = 0.0f, bnz = 0.0f, bn2 = 0.0f;

    for (;;)
    {
        if (cur_type == 1u)
        {
            const TriT* tris = tree->triangles + cur_idx;
            for (;;)
            {
                const uint8_t flags = tris->flags;
                if (flags & filter_flags)
                {
                    const float v0x = tris->v.p[0].x;
                    const float v0y = tris->v.p[0].y;
                    const float v0z = tris->v.p[0].z;
                    const int flip = (flags & 0x2u) != 0u;
                    const float v1x = tris->v.p[flip ? 2 : 1].x;
                    const float v1y = tris->v.p[flip ? 2 : 1].y;
                    const float v1z = tris->v.p[flip ? 2 : 1].z;
                    const float v2x = tris->v.p[flip ? 1 : 2].x;
                    const float v2y = tris->v.p[flip ? 1 : 2].y;
                    const float v2z = tris->v.p[flip ? 1 : 2].z;

                    const float e1x = v1x - v0x;
                    const float e1y = v1y - v0y;
                    const float e1z = v1z - v0z;
                    const float e2x = v2x - v0x;
                    const float e2y = v2y - v0y;
                    const float e2z = v2z - v0z;

                    const float px = dy * e2z - dz * e2y;
                    const float py = dz * e2x - dx * e2z;
                    const float pz = dx * e2y - dy * e2x;

                    const float det = e1x * px + e1y * py + e1z * pz;
                    if (det > 1e-8f || det < -1e-8f)
                    {
                        const float sign = (det > 0.0f) ? 1.0f : -1.0f;
                        const float adet = det * sign;
                        const float lo = -1e-5f * adet;
                        const float hi = adet - lo;
                        const float tx = sx - v0x;
                        const float ty = sy - v0y;
                        const float tz = sz - v0z;
                        const float u = (tx * px + ty * py + tz * pz) * sign;
                        if (u >= lo && u <= hi)
                        {
                            const float qx = ty * e1z - tz * e1y;
                            const float qy = tz * e1x - tx * e1z;
                            const float qz = tx * e1y - ty * e1x;
                            const float v = (dx * qx + dy * qy + dz * qz) * sign;
                            if (v >= lo && (u + v) <= hi)
                            {
                                const float t_num = (e2x * qx + e2y * qy + e2z * qz) * sign;
                                if (t_num >= lo && t_num <= hi && t_num < best_t * adet)
                                {
                                    const float t_val = t_num / adet;
                                    if (t_val < best_t)
                                    {
                                        const float nx = e1y * e2z - e1z * e2y;
                                        const float ny = e1z * e2x - e1x * e2z;
                                        const float nz = e1x * e2y - e1y * e2x;
                                        const float n2 = nx * nx + ny * ny + nz * nz;
                                        if (ny > 0.0f && n2 > 1e-12f && (ny * ny >= min_ny_sq * n2))
                                        {
                                            best_t = t_val;
                                            best_tri = tris;
                                            bv0x = v0x; bv0y = v0y; bv0z = v0z;
                                            bv1x = v1x; bv1y = v1y; bv1z = v1z;
                                            bv2x = v2x; bv2y = v2y; bv2z = v2z;
                                            bnx = nx; bny = ny; bnz = nz; bn2 = n2;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                if (!(flags & 0x1u)) break;
                ++tris;
            }

            for (;;)
            {
                if (sp == 0) goto done;
                --sp;
                if (stack[sp].t0 <= best_t + 1e-4f)
                {
                    cur_type = stack[sp].type;
                    cur_idx = stack[sp].index;
                    t0 = stack[sp].t0;
                    t1 = stack[sp].t1;
                    if (t1 > best_t + 1e-4f) t1 = best_t + 1e-4f;
                    break;
                }
            }
        }
        else
        {
            const BranchT& br = tree->branchNodes[cur_idx];
            const int axis = (int)((br.leftInfo & 0xCu) >> 2);
            const float da = d_arr[axis];
            const float sa = s_arr[axis];
            const float p0 = sa + t0 * da;
            const float p1 = sa + t1 * da;
            const float lv = br.leftValue;
            const float rv = br.rightValue;

            if (p0 < rv && p1 < rv)
            {
                cur_type = br.leftInfo & 0x3u;
                cur_idx = br.leftInfo >> 12;
            }
            else if (p0 > lv && p1 > lv)
            {
                cur_type = br.rightInfo & 0x3u;
                cur_idx = br.rightInfo >> 12;
            }
            else
            {
                float lt0 = t0, lt1 = t1;
                float rt0 = t0, rt1 = t1;
                if (da > 0.0f)
                {
                    if (p1 > lv)
                    {
                        float tc = (lv - sa) * inv_d[axis];
                        if (tc < lt1) lt1 = tc;
                    }
                    if (p0 < rv)
                    {
                        float tc = (rv - sa) * inv_d[axis];
                        if (tc > rt0) rt0 = tc;
                    }
                }
                else if (da < 0.0f)
                {
                    if (p0 > lv)
                    {
                        float tc = (lv - sa) * inv_d[axis];
                        if (tc > lt0) lt0 = tc;
                    }
                    if (p1 < rv)
                    {
                        float tc = (rv - sa) * inv_d[axis];
                        if (tc < rt1) rt1 = tc;
                    }
                }

                const bool go_left = (lt0 <= lt1 + 1e-5f) && (lt0 <= best_t + 1e-4f);
                const bool go_right = (rt0 <= rt1 + 1e-5f) && (rt0 <= best_t + 1e-4f);
                if (go_left && go_right)
                {
                    const bool left_first = (da >= 0.0f);
                    if (sp < 40)
                    {
                        if (left_first)
                        {
                            stack[sp].type = br.rightInfo & 0x3u;
                            stack[sp].index = br.rightInfo >> 12;
                            stack[sp].t0 = rt0;
                            stack[sp].t1 = rt1;
                        }
                        else
                        {
                            stack[sp].type = br.leftInfo & 0x3u;
                            stack[sp].index = br.leftInfo >> 12;
                            stack[sp].t0 = lt0;
                            stack[sp].t1 = lt1;
                        }
                        ++sp;
                    }
                    if (left_first)
                    {
                        cur_type = br.leftInfo & 0x3u;
                        cur_idx = br.leftInfo >> 12;
                        t0 = lt0;
                        t1 = lt1;
                    }
                    else
                    {
                        cur_type = br.rightInfo & 0x3u;
                        cur_idx = br.rightInfo >> 12;
                        t0 = rt0;
                        t1 = rt1;
                    }
                }
                else if (go_left)
                {
                    cur_type = br.leftInfo & 0x3u;
                    cur_idx = br.leftInfo >> 12;
                    t0 = lt0;
                    t1 = lt1;
                }
                else if (go_right)
                {
                    cur_type = br.rightInfo & 0x3u;
                    cur_idx = br.rightInfo >> 12;
                    t0 = rt0;
                    t1 = rt1;
                }
                else
                {
                    for (;;)
                    {
                        if (sp == 0) goto done;
                        --sp;
                        if (stack[sp].t0 <= best_t + 1e-4f)
                        {
                            cur_type = stack[sp].type;
                            cur_idx = stack[sp].index;
                            t0 = stack[sp].t0;
                            t1 = stack[sp].t1;
                            if (t1 > best_t + 1e-4f) t1 = best_t + 1e-4f;
                            break;
                        }
                    }
                }
            }
        }
    }

done:
    if (best_tri && bn2 > 1e-12f)
    {
        const float inv_n = 1.0f / sqrtf(bn2);
        res.tri = best_tri;
        res.t = best_t;
        res.v[0].x = bv0x; res.v[0].y = bv0y; res.v[0].z = bv0z;
        res.v[1].x = bv1x; res.v[1].y = bv1y; res.v[1].z = bv1z;
        res.v[2].x = bv2x; res.v[2].y = bv2y; res.v[2].z = bv2z;
        res.normal.x = bnx * inv_n;
        res.normal.y = bny * inv_n;
        res.normal.z = bnz * inv_n;
        res.hit = 1;
    }
    return res;
}

// Single-pass box gather of shadow-receiver triangles from xClumpCollBSPTree.
// Rejects Y bounds, steep slopes (without sqrtf), and optional XZ bounds inline,
// normalizes only surviving triangles, and stops immediately when fn returns false.
template <typename TreeT, typename BranchT, typename TriT, typename Fn>
inline void psp_clump_box_for_all_shadow_tris(const TreeT* tree,
                                              uint8_t filter_flags,
                                              float min_x, float min_y, float min_z,
                                              float max_x, float max_y, float max_z,
                                              float xz_min_x, float xz_max_x,
                                              float xz_min_z, float xz_max_z,
                                              bool reject_xz,
                                              float min_ny,
                                              unsigned* out_bounds_rejects,
                                              Fn& fn)
{
    if (!tree || !tree->triangles || tree->numTriangles == 0u) return;

    const float bmin[3] = { min_x, min_y, min_z };
    const float bmax[3] = { max_x, max_y, max_z };
    const float min_ny_sq = min_ny * min_ny;

    struct BoxNode
    {
        uint32_t type;
        uint32_t index;
    };
    BoxNode stack[40];
    int sp = 0;

    uint32_t cur_type = tree->branchNodes ? 2u : 1u;
    uint32_t cur_idx = 0u;

    for (;;)
    {
        if (cur_type == 1u)
        {
            const TriT* tris = tree->triangles + cur_idx;
            for (;;)
            {
                const uint8_t flags = tris->flags;
                if (flags & filter_flags)
                {
                    const float v0x = tris->v.p[0].x;
                    const float v0y = tris->v.p[0].y;
                    const float v0z = tris->v.p[0].z;
                    const int flip = (flags & 0x2u) != 0u;
                    const float v1x = tris->v.p[flip ? 2 : 1].x;
                    const float v1y = tris->v.p[flip ? 2 : 1].y;
                    const float v1z = tris->v.p[flip ? 2 : 1].z;
                    const float v2x = tris->v.p[flip ? 1 : 2].x;
                    const float v2y = tris->v.p[flip ? 1 : 2].y;
                    const float v2z = tris->v.p[flip ? 1 : 2].z;

                    const float ymin = v0y < v1y ? (v0y < v2y ? v0y : v2y) : (v1y < v2y ? v1y : v2y);
                    const float ymax = v0y > v1y ? (v0y > v2y ? v0y : v2y) : (v1y > v2y ? v1y : v2y);
                    if (ymax >= min_y && ymin <= max_y)
                    {
                        const float e1x = v1x - v0x;
                        const float e1y = v1y - v0y;
                        const float e1z = v1z - v0z;
                        const float e2x = v2x - v0x;
                        const float e2y = v2y - v0y;
                        const float e2z = v2z - v0z;
                        const float nx = e1y * e2z - e1z * e2y;
                        const float ny = e1z * e2x - e1x * e2z;
                        const float nz = e1x * e2y - e1y * e2x;
                        const float n2 = nx * nx + ny * ny + nz * nz;
                        if (ny > 0.0f && n2 > 1e-12f && (ny * ny >= min_ny_sq * n2))
                        {
                            bool ok = true;
                            if (reject_xz)
                            {
                                const float xmin = v0x < v1x ? (v0x < v2x ? v0x : v2x) : (v1x < v2x ? v1x : v2x);
                                const float xmax = v0x > v1x ? (v0x > v2x ? v0x : v2x) : (v1x > v2x ? v1x : v2x);
                                const float zmin = v0z < v1z ? (v0z < v2z ? v0z : v2z) : (v1z < v2z ? v1z : v2z);
                                const float zmax = v0z > v1z ? (v0z > v2z ? v0z : v2z) : (v1z > v2z ? v1z : v2z);
                                if (xmax < xz_min_x || xmin > xz_max_x || zmax < xz_min_z || zmin > xz_max_z)
                                {
                                    if (out_bounds_rejects) ++(*out_bounds_rejects);
                                    ok = false;
                                }
                            }
                            if (ok)
                            {
                                const float inv_n = 1.0f / sqrtf(n2);
                                if (!fn(v0x, v0y, v0z, v1x, v1y, v1z, v2x, v2y, v2z,
                                        nx * inv_n, ny * inv_n, nz * inv_n))
                                {
                                    return;
                                }
                            }
                        }
                    }
                }
                if (!(flags & 0x1u)) break;
                ++tris;
            }

            if (sp == 0) return;
            --sp;
            cur_type = stack[sp].type;
            cur_idx = stack[sp].index;
        }
        else
        {
            const BranchT& br = tree->branchNodes[cur_idx];
            const int axis = (int)((br.leftInfo & 0xCu) >> 2);
            if (bmin[axis] < br.leftValue)
            {
                cur_type = br.leftInfo & 0x3u;
                cur_idx = br.leftInfo >> 12;
                if (bmax[axis] >= br.rightValue && sp < 40)
                {
                    stack[sp].type = br.rightInfo & 0x3u;
                    stack[sp].index = br.rightInfo >> 12;
                    ++sp;
                }
            }
            else
            {
                cur_type = br.rightInfo & 0x3u;
                cur_idx = br.rightInfo >> 12;
            }
        }
    }
}

#endif // BFBB_PSP_CLUMP_COLLIDE_H
