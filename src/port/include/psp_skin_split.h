#ifndef BFBB_PSP_SKIN_SPLIT_H
#define BFBB_PSP_SKIN_SPLIT_H

#include "psp_skin_palette.h"
#include "psp_skin_compact.h"

#include <float.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Spatial sub-batching for oversized PSK1 / HW-skin batches (e.g. JF04
// jf_shower_curtain_bind geom[4] = 1,574 tris in 2 batches, king_jelly_bind
// geom[2] = 1,346 tris in 1 batch).
//
// In the normal fast path (entire model inside guardband), the original coarse
// PspSkinHwBatch draw calls are used unchanged (zero overhead).
// When a huge skinned mesh straddles the PSP GE guardband (mixed_batches path),
// each spatial sub-batch has its own tight bind-pose AABB + exact bone mask:
//   - slices behind the camera are frustum-culled (0 CPU, 0 GE),
//   - slices inside the guardband run on HW GE sharing the exact same vertex
//     payload (no vertex duplication, only reordered 16-bit indices),
//   - only the 1-2 slices touching a guardband edge run CPU skin + CPU clip.

enum
{
    PSP_SKIN_SPLIT_MIN_TRIS    = 256u,
    PSP_SKIN_SPLIT_TARGET_TRIS = 180u,
    PSP_SKIN_SPLIT_MAX_BATCHES = 64u,
    PSP_SKIN_SPLIT_MAX_DEPTH   = 3u
};

struct PspSkinSplitBatch
{
    uint16_t parent_batch;
    uint16_t pad0;
    uint32_t index_start;
    uint32_t index_count;
    uint32_t pad1;
    uint64_t bone_mask;
    float cx, cy, cz;
    float ex, ey, ez;
};

typedef void* (*PspSkinSplitAllocFn)(size_t bytes);
typedef void  (*PspSkinSplitFreeFn)(void* ptr);

static inline bool psp_skin_needs_spatial_split(const PspSkinHwBatch* batches, unsigned batch_count)
{
    if (!batches || batch_count == 0u || batch_count >= PSP_SKIN_SPLIT_MAX_BATCHES) return false;
    for (unsigned i = 0u; i < batch_count; ++i)
    {
        if (batches[i].count > PSP_SKIN_SPLIT_MIN_TRIS * 3u && batches[i].bone_count > 0u)
        {
            return true;
        }
    }
    return false;
}

static inline void psp_skin_split_read_pos(const uint8_t* vbase, unsigned stride, unsigned w_bytes,
                                           uint16_t vi, float& ox, float& oy, float& oz)
{
    // BfVertex tail layout: u(0), v(4), color(8), x(12), y(16), z(20)
    const float* xyz = (const float*)(vbase + (size_t)vi * stride + w_bytes + 12u);
    ox = xyz[0];
    oy = xyz[1];
    oz = xyz[2];
}

static inline uint64_t psp_skin_split_vert_mask(const uint8_t* vbase, unsigned stride,
                                                const PspSkinHwBatch& batch, bool use_w8,
                                                uint16_t vi)
{
    const uint8_t* vp = vbase + (size_t)vi * stride;
    const unsigned nb = batch.bone_count > 8u ? 8u : (unsigned)batch.bone_count;
    uint64_t mask = 0ULL;
    if (nb == 1u)
    {
        if (batch.bones[0] < 64u) mask = (uint64_t)1u << batch.bones[0];
        return mask;
    }
    if (use_w8)
    {
        for (unsigned b = 0u; b < nb; ++b)
        {
            if (vp[b] != 0u && batch.bones[b] < 64u)
                mask |= (uint64_t)1u << batch.bones[b];
        }
    }
    else
    {
        const float* wf = (const float*)vp;
        for (unsigned b = 0u; b < nb; ++b)
        {
            if (wf[b] > 0.0f && batch.bones[b] < 64u)
                mask |= (uint64_t)1u << batch.bones[b];
        }
    }
    if (mask == 0ULL && nb > 0u && batch.bones[0] < 64u)
        mask = (uint64_t)1u << batch.bones[0];
    return mask;
}

static inline void psp_skin_split_finalize_slice(PspSkinSplitBatch& out,
                                                 uint16_t parent_batch,
                                                 const PspSkinHwBatch& batch,
                                                 const uint8_t* vbase, unsigned stride,
                                                 unsigned w_bytes, bool use_w8,
                                                 const uint16_t* idx,
                                                 uint32_t start, uint32_t count)
{
    out.parent_batch = parent_batch;
    out.pad0 = 0u;
    out.index_start = start;
    out.index_count = count;
    out.pad1 = 0u;

    float minx = FLT_MAX, miny = FLT_MAX, minz = FLT_MAX;
    float maxx = -FLT_MAX, maxy = -FLT_MAX, maxz = -FLT_MAX;
    uint64_t bmask = 0ULL;
    bool any = false;

    for (uint32_t k = start; k < start + count; ++k)
    {
        const uint16_t vi = idx[k];
        if (vi >= batch.vertex_count) continue;
        float px, py, pz;
        psp_skin_split_read_pos(vbase, stride, w_bytes, vi, px, py, pz);
        if (px < minx) minx = px;
        if (px > maxx) maxx = px;
        if (py < miny) miny = py;
        if (py > maxy) maxy = py;
        if (pz < minz) minz = pz;
        if (pz > maxz) maxz = pz;
        bmask |= psp_skin_split_vert_mask(vbase, stride, batch, use_w8, vi);
        any = true;
    }

    if (!any)
    {
        out.bone_mask = 0ULL;
        out.cx = out.cy = out.cz = 0.0f;
        out.ex = -1.0f;
        out.ey = out.ez = 0.0f;
        return;
    }

    out.bone_mask = bmask;
    out.cx = 0.5f * (minx + maxx);
    out.cy = 0.5f * (miny + maxy);
    out.cz = 0.5f * (minz + maxz);
    out.ex = 0.5f * (maxx - minx);
    out.ey = 0.5f * (maxy - miny);
    out.ez = 0.5f * (maxz - minz);
}

static inline bool psp_skin_split_build(const PspSkinHwBatch* batches, unsigned batch_count,
                                        const uint8_t* hw_vertices, bool use_w8,
                                        PspSkinSplitAllocFn alloc_fn, PspSkinSplitFreeFn free_fn,
                                        PspSkinSplitBatch** out_batches, uint32_t* out_batch_count,
                                        uint16_t** out_indices, uint32_t* out_total_indices)
{
    if (!batches || !hw_vertices || !alloc_fn || !free_fn ||
        !out_batches || !out_batch_count || !out_indices || !out_total_indices)
        return false;
    if (!psp_skin_needs_spatial_split(batches, batch_count))
        return false;

    uint32_t total_indices = 0u;
    for (unsigned bi = 0u; bi < batch_count; ++bi)
    {
        total_indices += batches[bi].count;
    }
    if (total_indices < 3u) return false;

    uint16_t* indices = (uint16_t*)alloc_fn((size_t)total_indices * sizeof(uint16_t));
    if (!indices) return false;

    PspSkinSplitBatch tmp_batches[PSP_SKIN_SPLIT_MAX_BATCHES];
    uint32_t nout = 0u;
    uint32_t cur_idx = 0u;

    struct SplitTask
    {
        uint32_t tri_first;
        uint32_t tri_count;
        uint8_t  depth;
    };

    for (unsigned bi = 0u; bi < batch_count; ++bi)
    {
        const PspSkinHwBatch& batch = batches[bi];
        if (batch.count < 3u || batch.bone_count == 0u) continue;
        const uint32_t tri_total = batch.count / 3u;
        const uint32_t idx_base = cur_idx;
        memcpy(indices + idx_base, hw_vertices + batch.index_offset, (size_t)batch.count * sizeof(uint16_t));
        cur_idx += batch.count;

        const unsigned nb = batch.bone_count > 8u ? 8u : (unsigned)batch.bone_count;
        const unsigned w_bytes = use_w8 ? psp_skin_w8_tail_off(nb) : (nb * 4u);
        const unsigned stride = 24u + w_bytes;
        const uint8_t* vbase = hw_vertices + batch.vertex_offset;

        // Reserve at least 1 slot for every remaining parent batch.
        const uint32_t remaining_parents = (batch_count - 1u) - bi;
        const uint32_t max_for_all = (PSP_SKIN_SPLIT_MAX_BATCHES > remaining_parents)
            ? (PSP_SKIN_SPLIT_MAX_BATCHES - remaining_parents) : nout + 1u;

        if (tri_total <= PSP_SKIN_SPLIT_MIN_TRIS || nout + 2u > max_for_all)
        {
            if (nout >= PSP_SKIN_SPLIT_MAX_BATCHES) { free_fn(indices); return false; }
            psp_skin_split_finalize_slice(tmp_batches[nout++], (uint16_t)bi, batch,
                                          vbase, stride, w_bytes, use_w8,
                                          indices, idx_base, batch.count);
            continue;
        }

        SplitTask stack[16];
        int sp = 0;
        stack[sp].tri_first = 0u;
        stack[sp].tri_count = tri_total;
        stack[sp].depth = 0u;
        ++sp;

        while (sp > 0)
        {
            const SplitTask t = stack[--sp];
            const bool can_split =
                (t.tri_count > PSP_SKIN_SPLIT_TARGET_TRIS) &&
                (t.depth < (uint8_t)PSP_SKIN_SPLIT_MAX_DEPTH) &&
                (sp + 2 <= 16) &&
                (nout + (uint32_t)sp + 2u <= max_for_all);

            if (!can_split)
            {
                if (nout >= PSP_SKIN_SPLIT_MAX_BATCHES) { free_fn(indices); return false; }
                psp_skin_split_finalize_slice(tmp_batches[nout++], (uint16_t)bi, batch,
                                              vbase, stride, w_bytes, use_w8,
                                              indices, idx_base + t.tri_first * 3u, t.tri_count * 3u);
                continue;
            }

            float cmin[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
            float cmax[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
            for (uint32_t ti = t.tri_first; ti < t.tri_first + t.tri_count; ++ti)
            {
                const uint32_t o = idx_base + ti * 3u;
                const uint16_t i0 = indices[o], i1 = indices[o + 1u], i2 = indices[o + 2u];
                if (i0 >= batch.vertex_count || i1 >= batch.vertex_count || i2 >= batch.vertex_count) continue;
                float x0, y0, z0, x1, y1, z1, x2, y2, z2;
                psp_skin_split_read_pos(vbase, stride, w_bytes, i0, x0, y0, z0);
                psp_skin_split_read_pos(vbase, stride, w_bytes, i1, x1, y1, z1);
                psp_skin_split_read_pos(vbase, stride, w_bytes, i2, x2, y2, z2);
                const float cx = (x0 + x1 + x2) * (1.0f / 3.0f);
                const float cy = (y0 + y1 + y2) * (1.0f / 3.0f);
                const float cz = (z0 + z1 + z2) * (1.0f / 3.0f);
                if (cx < cmin[0]) cmin[0] = cx;
                if (cx > cmax[0]) cmax[0] = cx;
                if (cy < cmin[1]) cmin[1] = cy;
                if (cy > cmax[1]) cmax[1] = cy;
                if (cz < cmin[2]) cmin[2] = cz;
                if (cz > cmax[2]) cmax[2] = cz;
            }

            const float ex = cmax[0] - cmin[0];
            const float ey = cmax[1] - cmin[1];
            const float ez = cmax[2] - cmin[2];
            int axis = 0;
            if (ey > ex && ey >= ez) axis = 1;
            else if (ez > ex && ez > ey) axis = 2;

            const float mid = 0.5f * (cmin[axis] + cmax[axis]);
            uint32_t lo = t.tri_first;
            uint32_t hi = t.tri_first + t.tri_count;
            while (lo < hi)
            {
                const uint32_t o = idx_base + lo * 3u;
                const uint16_t i0 = indices[o], i1 = indices[o + 1u], i2 = indices[o + 2u];
                float c = mid;
                if (i0 < batch.vertex_count && i1 < batch.vertex_count && i2 < batch.vertex_count)
                {
                    float x0, y0, z0, x1, y1, z1, x2, y2, z2;
                    psp_skin_split_read_pos(vbase, stride, w_bytes, i0, x0, y0, z0);
                    psp_skin_split_read_pos(vbase, stride, w_bytes, i1, x1, y1, z1);
                    psp_skin_split_read_pos(vbase, stride, w_bytes, i2, x2, y2, z2);
                    if (axis == 0) c = (x0 + x1 + x2) * (1.0f / 3.0f);
                    else if (axis == 1) c = (y0 + y1 + y2) * (1.0f / 3.0f);
                    else c = (z0 + z1 + z2) * (1.0f / 3.0f);
                }
                if (c <= mid)
                {
                    ++lo;
                }
                else
                {
                    --hi;
                    const uint32_t oh = idx_base + hi * 3u;
                    for (uint32_t q = 0u; q < 3u; ++q)
                    {
                        const uint16_t tmp = indices[o + q];
                        indices[o + q] = indices[oh + q];
                        indices[oh + q] = tmp;
                    }
                }
            }

            uint32_t left_cnt = lo - t.tri_first;
            if (left_cnt == 0u || left_cnt == t.tri_count)
            {
                left_cnt = t.tri_count >> 1;
            }

            stack[sp].tri_first = t.tri_first + left_cnt;
            stack[sp].tri_count = t.tri_count - left_cnt;
            stack[sp].depth = (uint8_t)(t.depth + 1u);
            ++sp;

            stack[sp].tri_first = t.tri_first;
            stack[sp].tri_count = left_cnt;
            stack[sp].depth = (uint8_t)(t.depth + 1u);
            ++sp;
        }
    }

    if (nout == 0u)
    {
        free_fn(indices);
        return false;
    }

    PspSkinSplitBatch* out_b = (PspSkinSplitBatch*)alloc_fn((size_t)nout * sizeof(PspSkinSplitBatch));
    if (!out_b)
    {
        free_fn(indices);
        return false;
    }
    memcpy(out_b, tmp_batches, (size_t)nout * sizeof(PspSkinSplitBatch));
    *out_batches = out_b;
    *out_batch_count = nout;
    *out_indices = indices;
    *out_total_indices = cur_idx;
    return true;
}

// Conservative animated local AABB for a spatial sub-batch: union of the slice's
// tight bind-pose AABB transformed by every bone referenced in slice.bone_mask.
template <typename PspMatT>
static inline bool psp_skin_split_animated_aabb(const PspSkinSplitBatch& sb,
                                                const PspMatT* bone_mats,
                                                uint32_t num_bones,
                                                float& out_cx, float& out_cy, float& out_cz,
                                                float& out_ex, float& out_ey, float& out_ez)
{
    if (!bone_mats || num_bones == 0u || sb.ex < 0.0f || sb.bone_mask == 0ULL) return false;
    if (num_bones > 64u) num_bones = 64u;

    float uminx = FLT_MAX, uminy = FLT_MAX, uminz = FLT_MAX;
    float umaxx = -FLT_MAX, umaxy = -FLT_MAX, umaxz = -FLT_MAX;
    bool any = false;

    for (uint32_t b = 0u; b < num_bones; ++b)
    {
        if (!(sb.bone_mask & ((uint64_t)1u << b))) continue;
        const PspMatT& m = bone_mats[b];
        const float tcx = m.x.x * sb.cx + m.y.x * sb.cy + m.z.x * sb.cz + m.w.x;
        const float tcy = m.x.y * sb.cx + m.y.y * sb.cy + m.z.y * sb.cz + m.w.y;
        const float tcz = m.x.z * sb.cx + m.y.z * sb.cy + m.z.z * sb.cz + m.w.z;

        const float tex = fabsf(m.x.x) * sb.ex + fabsf(m.y.x) * sb.ey + fabsf(m.z.x) * sb.ez;
        const float tey = fabsf(m.x.y) * sb.ex + fabsf(m.y.y) * sb.ey + fabsf(m.z.y) * sb.ez;
        const float tez = fabsf(m.x.z) * sb.ex + fabsf(m.y.z) * sb.ey + fabsf(m.z.z) * sb.ez;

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
    out_ex = 0.5f * (umaxx - uminx) + 0.002f;
    out_ey = 0.5f * (umaxy - uminy) + 0.002f;
    out_ez = 0.5f * (umaxz - uminz) + 0.002f;
    return true;
}

#endif // BFBB_PSP_SKIN_SPLIT_H
