#ifndef BFBB_PSP_SKIN_BOUNDS_H
#define BFBB_PSP_SKIN_BOUNDS_H

#include "psp_skin_palette.h"
#include "psp_vfpu.h"
#include <float.h>
#include <math.h>
#include <stdint.h>

// Exact conservative bind-pose per-bone AABBs for skinned geometry.
// Because linear blend skinning p = sum(w_k * (M_k * v)) with w_k >= 0 and
// sum(w_k) == 1 is a convex combination of each influencing bone's rigidly
// transformed vertex position, the union of M_b * AABB(bone b) over all used
// bones is a mathematically exact conservative bound of the deformed mesh.
// Pure scalar MIPS FPU (zero VFPU instructions).

struct PspSkinBoneBox
{
    float cx, cy, cz;
    float ex, ey, ez; // negative ex marks an unused bone
};

template <typename Vec3T>
inline void psp_skin_compute_bone_bounds(PspSkinBoneBox* out_bounds,
                                         uint32_t num_bones,
                                         uint32_t num_verts,
                                         const Vec3T* verts,
                                         const uint32_t* bone_indices,
                                         const float* bone_weights)
{
    if (!out_bounds || num_bones == 0) return;
    if (num_bones > 64u) num_bones = 64u;

    float minx[64], miny[64], minz[64];
    float maxx[64], maxy[64], maxz[64];
    uint8_t used[64];
    for (uint32_t b = 0; b < num_bones; ++b)
    {
        minx[b] = miny[b] = minz[b] = FLT_MAX;
        maxx[b] = maxy[b] = maxz[b] = -FLT_MAX;
        used[b] = 0;
    }

    if (verts && bone_indices && bone_weights)
    {
        for (uint32_t v = 0; v < num_verts; ++v)
        {
            const float px = verts[v].x;
            const float py = verts[v].y;
            const float pz = verts[v].z;
            const uint32_t idx = bone_indices[v];
            const float* w = bone_weights + (size_t)v * 4u;
            bool any = false;
            for (uint32_t k = 0; k < 4u; ++k)
            {
                if (w[k] <= PSP_SKIN_MIN_WEIGHT) continue;
                uint32_t b = (idx >> (k * 8u)) & 0xFFu;
                if (b >= num_bones) b = 0u;
                if (px < minx[b]) minx[b] = px;
                if (py < miny[b]) miny[b] = py;
                if (pz < minz[b]) minz[b] = pz;
                if (px > maxx[b]) maxx[b] = px;
                if (py > maxy[b]) maxy[b] = py;
                if (pz > maxz[b]) maxz[b] = pz;
                used[b] = 1;
                any = true;
            }
            if (!any)
            {
                if (px < minx[0]) minx[0] = px;
                if (py < miny[0]) miny[0] = py;
                if (pz < minz[0]) minz[0] = pz;
                if (px > maxx[0]) maxx[0] = px;
                if (py > maxy[0]) maxy[0] = py;
                if (pz > maxz[0]) maxz[0] = pz;
                used[0] = 1;
            }
        }
    }

    for (uint32_t b = 0; b < num_bones; ++b)
    {
        if (used[b])
        {
            out_bounds[b].cx = 0.5f * (minx[b] + maxx[b]);
            out_bounds[b].cy = 0.5f * (miny[b] + maxy[b]);
            out_bounds[b].cz = 0.5f * (minz[b] + maxz[b]);
            out_bounds[b].ex = 0.5f * (maxx[b] - minx[b]);
            out_bounds[b].ey = 0.5f * (maxy[b] - miny[b]);
            out_bounds[b].ez = 0.5f * (maxz[b] - minz[b]);
        }
        else
        {
            out_bounds[b].cx = out_bounds[b].cy = out_bounds[b].cz = 0.0f;
            out_bounds[b].ex = -1.0f;
            out_bounds[b].ey = out_bounds[b].ez = 0.0f;
        }
    }
}

template <typename PspMatT>
inline bool psp_skin_animated_local_aabb(const PspSkinBoneBox* bone_bounds,
                                         const PspMatT* bone_mats,
                                         uint32_t num_bones,
                                         uint64_t used_mask,
                                         float& out_cx, float& out_cy, float& out_cz,
                                         float& out_ex, float& out_ey, float& out_ez)
{
    if (!bone_bounds || !bone_mats || num_bones == 0) return false;
    if (num_bones > 64u) num_bones = 64u;

    float uminx = FLT_MAX, uminy = FLT_MAX, uminz = FLT_MAX;
    float umaxx = -FLT_MAX, umaxy = -FLT_MAX, umaxz = -FLT_MAX;
    bool any = false;

    for (uint32_t b = 0; b < num_bones; ++b)
    {
        if (!(used_mask & ((uint64_t)1u << b))) continue;
        const PspSkinBoneBox& bb = bone_bounds[b];
        if (bb.ex < 0.0f) continue;

        const PspMatT& m = bone_mats[b];
        const float tcx = m.x.x * bb.cx + m.y.x * bb.cy + m.z.x * bb.cz + m.w.x;
        const float tcy = m.x.y * bb.cx + m.y.y * bb.cy + m.z.y * bb.cz + m.w.y;
        const float tcz = m.x.z * bb.cx + m.y.z * bb.cy + m.z.z * bb.cz + m.w.z;

        const float tex = fabsf(m.x.x) * bb.ex + fabsf(m.y.x) * bb.ey + fabsf(m.z.x) * bb.ez;
        const float tey = fabsf(m.x.y) * bb.ex + fabsf(m.y.y) * bb.ey + fabsf(m.z.y) * bb.ez;
        const float tez = fabsf(m.x.z) * bb.ex + fabsf(m.y.z) * bb.ey + fabsf(m.z.z) * bb.ez;

        if (tcx - tex < uminx) uminx = tcx - tex;
        if (tcy - tey < uminy) uminy = tcy - tey;
        if (tcz - tez < uminz) uminz = tcz - tez;
        if (tcx + tex > umaxx) umaxx = tcx + tex;
        if (tcy + tey > umaxy) umaxy = tcy + tey;
        if (tcz + tez > umaxz) umaxz = tcz + tez;
        any = true;
    }

    if (!any) return false;
    out_cx = 0.5f * (uminx + umaxx);
    out_cy = 0.5f * (uminy + umaxy);
    out_cz = 0.5f * (uminz + umaxz);
    // Tiny safety margin (2mm) for float rounding against near/guard planes.
    out_ex = 0.5f * (umaxx - uminx) + 0.002f;
    out_ey = 0.5f * (umaxy - uminy) + 0.002f;
    out_ez = 0.5f * (umaxz - uminz) + 0.002f;
    return true;
}

template <typename FastPlaneT>
inline bool psp_skin_aabb_inside_guard(const FastPlaneT* guard_pl,
                                       float cx, float cy, float cz,
                                       float ex, float ey, float ez)
{
    // Test near (0) and 4 side guardband planes (2..5); skip far (1) as PSP GE clips far Z.
    static const int kPlanes[5] = { 0, 2, 3, 4, 5 };
    for (int i = 0; i < 5; ++i)
    {
        const FastPlaneT& p = guard_pl[kPlanes[i]];
        const float c = p.x * cx + p.y * cy + p.z * cz + p.d;
        const float r = p.ax * ex + p.ay * ey + p.az * ez;
        if (c - r < 0.0f) return false;
    }
    return true;
}

template <typename FastPlaneT>
inline bool psp_skin_aabb_inside_guard_simd4(const PspSimdPlane4& guard_s4,
                                             const FastPlaneT* guard_pl,
                                             float cx, float cy, float cz,
                                             float ex, float ey, float ez)
{
    if (!psp_vfpu_aabb_inside4(guard_s4, cx, cy, cz, ex, ey, ez))
        return false;
    const FastPlaneT& p5 = guard_pl[5];
    const float c5 = p5.x * cx + p5.y * cy + p5.z * cz + p5.d;
    const float r5 = p5.ax * ex + p5.ay * ey + p5.az * ez;
    return (c5 - r5) >= 0.0f;
}

inline uint64_t psp_skin_batch_bone_mask(const uint8_t* bones, unsigned bone_count)
{
    uint64_t mask = 0u;
    if (!bones) return 0u;
    if (bone_count > 8u) bone_count = 8u;
    for (unsigned i = 0u; i < bone_count; ++i)
    {
        if (bones[i] < 64u) mask |= ((uint64_t)1u << bones[i]);
    }
    return mask;
}

template <typename FastPlaneT>
inline bool psp_skin_aabb_outside_frustum(const FastPlaneT* clip_pl,
                                          float cx, float cy, float cz,
                                          float ex, float ey, float ez)
{
    for (int i = 0; i < 6; ++i)
    {
        const FastPlaneT& p = clip_pl[i];
        const float c = p.x * cx + p.y * cy + p.z * cz + p.d;
        const float r = p.ax * ex + p.ay * ey + p.az * ez;
        if (c + r < 0.0f) return true;
    }
    return false;
}

template <typename FastPlaneT>
inline unsigned psp_skin_aabb_guard_mask(const FastPlaneT* guard_pl,
                                         float cx, float cy, float cz,
                                         float ex, float ey, float ez)
{
    // Test near (0) and 4 side guardband planes (2..5); skip far (1) as PSP GE clips far Z.
    static const int kPlanes[5] = { 0, 2, 3, 4, 5 };
    unsigned mask = 0u;
    for (int i = 0; i < 5; ++i)
    {
        const int pi = kPlanes[i];
        const FastPlaneT& p = guard_pl[pi];
        const float c = p.x * cx + p.y * cy + p.z * cz + p.d;
        const float r = p.ax * ex + p.ay * ey + p.az * ez;
        if (c - r < 0.0f) mask |= (1u << pi);
    }
    return mask;
}

#endif // BFBB_PSP_SKIN_BOUNDS_H
