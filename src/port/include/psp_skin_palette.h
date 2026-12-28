#ifndef BFBB_PSP_SKIN_PALETTE_H
#define BFBB_PSP_SKIN_PALETTE_H

#include <stdint.h>

typedef struct PspSkinHwBatch
{
    uint32_t first, count, material;
    uint32_t vertex_offset, index_offset, vertex_count;
    uint8_t bone_count, bones[8];
} PspSkinHwBatch;

/* Preserve the previous GE slot where it fits in this compact palette. The
 * remaining bones fill vacant slots; weights are packed only after this step. */
static inline void psp_skin_stabilize_palette(uint8_t bones[8], unsigned count,
                                              const uint8_t previous[8], unsigned previous_count)
{
    uint8_t ordered[8];
    unsigned used = 0;
    for (unsigned slot = 0; slot < count; ++slot)
    {
        ordered[slot] = 255;
        if (slot >= previous_count) continue;
        for (unsigned i = 0; i < count; ++i)
            if (bones[i] == previous[slot])
            {
                ordered[slot] = bones[i];
                used |= 1u << i;
                break;
            }
    }
    for (unsigned slot = 0; slot < count; ++slot)
    {
        if (ordered[slot] != 255) continue;
        for (unsigned i = 0; i < count; ++i)
            if (!(used & (1u << i)))
            {
                ordered[slot] = bones[i];
                used |= 1u << i;
                break;
            }
    }
    for (unsigned slot = 0; slot < count; ++slot) bones[slot] = ordered[slot];
}

/* Discard negligible export noise (<0.2%) so 99.95%-rigid vertices do not
 * bloat bone palettes or force 2000-vertex models onto the CPU skin fallback. */
#define PSP_SKIN_MIN_WEIGHT 0.002f

static inline uint64_t psp_skin_vertex_mask(unsigned bones, uint32_t indices, const float weights[4])
{
    uint64_t mask = 0;
    float sum = 0.0f;
    for (unsigned k = 0; k < 4; ++k)
    {
        if (weights[k] <= PSP_SKIN_MIN_WEIGHT) continue;
        unsigned b = (indices >> (k * 8)) & 255u;
        mask |= (uint64_t)1 << (b < bones ? b : 0);
        sum += weights[k];
    }
    return sum < 0.001f ? mask | 1u : mask;
}

static inline unsigned psp_skin_mask_palette(uint8_t palette[8], uint64_t mask)
{
    unsigned count = 0;
    for (unsigned b = 0; b < 64; ++b)
    {
        if (!(mask & ((uint64_t)1 << b))) continue;
        if (count == 8) return 0;
        palette[count++] = (uint8_t)b;
    }
    return count;
}

/* Consecutive triangles stay in their original order. NULL output counts the
 * exact allocation first. A triangle requiring >8 bones keeps the CPU fallback. */
static inline unsigned psp_skin_plan_batches(PspSkinHwBatch* output, unsigned capacity,
                                             const uint16_t* indices, unsigned first,
                                             unsigned count, const uint64_t* masks,
                                             unsigned material)
{
    if (!count || count % 3) return 0;
    unsigned batches = 0, begin = 0;
    uint64_t active = 0;
    uint8_t palette[8];
    for (unsigned i = 0; i <= count; i += 3)
    {
        uint64_t triangle = i < count ? masks[indices[first+i]] |
            masks[indices[first+i+1]] | masks[indices[first+i+2]] : 0;
        if (i < count && !psp_skin_mask_palette(palette, triangle)) return 0;
        if (i == count || (active && !psp_skin_mask_palette(palette, active | triangle)))
        {
            if (output)
            {
                if (batches >= capacity) return 0;
                PspSkinHwBatch* batch = output + batches;
                batch->first = first + begin;
                batch->count = i - begin;
                batch->material = material;
                batch->bone_count = (uint8_t)psp_skin_mask_palette(batch->bones, active);
            }
            ++batches;
            begin = i;
            active = 0;
        }
        active |= triangle;
    }
    return batches;
}

/* RpSkin may list an entire character hierarchy even for a small eye/hand mesh.
 * GE needs slots for bones actually referenced by this geometry, at most eight. */
static inline unsigned psp_skin_build_palette(uint8_t palette[8], unsigned bones,
                                              unsigned vertices, const uint32_t* indices,
                                              const float* weights)
{
    if (!bones || bones > 64 || !vertices || !indices || !weights) return 0;
    uint8_t used[64] = {0};
    for (unsigned v = 0; v < vertices; ++v)
    {
        float sum = 0.0f;
        for (unsigned k = 0; k < 4; ++k)
        {
            float w = weights[v * 4 + k];
            if (w <= PSP_SKIN_MIN_WEIGHT) continue;
            unsigned b = (indices[v] >> (k * 8)) & 255u;
            used[b < bones ? b : 0] = 1;
            sum += w;
        }
        if (sum < 0.001f) used[0] = 1;
    }
    unsigned count = 0;
    for (unsigned b = 0; b < bones; ++b)
    {
        if (!used[b]) continue;
        if (count == 8) return 0;
        palette[count++] = (uint8_t)b;
    }
    return count;
}

static inline void psp_skin_palette_weights(float* output, unsigned count,
                                            const uint8_t palette[8], unsigned bones,
                                            uint32_t indices, const float weights[4])
{
    for (unsigned slot = 0; slot < count; ++slot) output[slot] = 0.0f;
    float sum = 0.0f;
    float dropped = 0.0f;
    for (unsigned k = 0; k < 4; ++k)
    {
        if (weights[k] <= PSP_SKIN_MIN_WEIGHT)
        {
            if (weights[k] > 0.0f) dropped += weights[k];
            continue;
        }
        unsigned b = (indices >> (k * 8)) & 255u;
        if (b >= bones) b = 0;
        for (unsigned slot = 0; slot < count; ++slot)
            if (palette[slot] == b) { output[slot] += weights[k]; break; }
        sum += weights[k];
    }
    /* A stabilized palette can place bone zero in any slot. */
    if (sum < 0.001f)
    {
        for (unsigned slot = 0; slot < count; ++slot)
            if (palette[slot] == 0) { output[slot] = 1.0f; break; }
    }
    else if (dropped > 0.0f)
    {
        const float scale = (sum + dropped) / sum;
        for (unsigned slot = 0; slot < count; ++slot) output[slot] *= scale;
    }
}

static inline unsigned psp_skin_popcount64(uint64_t x)
{
    unsigned c = 0;
    while (x) { x &= (x - 1ULL); ++c; }
    return c;
}

/* Reorder triangles inside one opaque material into <=8-bone palette clusters
 * so build_skin_hw_batches emits 3x-5x fewer GE draw calls and bone uploads.
 * Preserves per-triangle vertex winding and exact triangle multiset.
 * Returns 1 if reordered into dst, 0 if unchanged (caller keeps src). */
static inline int psp_skin_cluster_material(const uint16_t* src, unsigned count,
                                            const uint64_t* vmasks, unsigned num_verts,
                                            uint16_t* dst, uint8_t* tri_group,
                                            uint64_t* io_prev_mask)
{
    enum { kMaxUniq = 256 };
    if (!src || !dst || !vmasks || !tri_group || count < 9 || (count % 3u) != 0u) return 0;
    const unsigned ntris = count / 3u;
    uint64_t uniq_masks[kMaxUniq];
    unsigned uniq_counts[kMaxUniq];
    unsigned uniq_n = 0;

    for (unsigned t = 0; t < ntris; ++t)
    {
        const unsigned v0 = src[t * 3u + 0u];
        const unsigned v1 = src[t * 3u + 1u];
        const unsigned v2 = src[t * 3u + 2u];
        if (v0 >= num_verts || v1 >= num_verts || v2 >= num_verts) return 0;
        const uint64_t tm = vmasks[v0] | vmasks[v1] | vmasks[v2];
        if (psp_skin_popcount64(tm) > 8u) return 0;
        unsigned gi = uniq_n;
        for (unsigned u = 0; u < uniq_n; ++u)
        {
            if (uniq_masks[u] == tm) { gi = u; break; }
        }
        if (gi == uniq_n)
        {
            if (uniq_n >= kMaxUniq) return 0;
            uniq_masks[uniq_n] = tm;
            uniq_counts[uniq_n] = 0;
            ++uniq_n;
        }
        ++uniq_counts[gi];
        tri_group[t] = (uint8_t)gi;
    }
    if (uniq_n <= 1u) return 0;

    uint8_t used[kMaxUniq];
    unsigned order[kMaxUniq];
    unsigned order_n = 0;
    for (unsigned u = 0; u < uniq_n; ++u) used[u] = 0;

    uint64_t prev_mask = io_prev_mask ? *io_prev_mask : 0ULL;
    while (order_n < uniq_n)
    {
        /* Pick unused mask with highest overlap with prev_mask (tie-break: tri count). */
        int seed = -1;
        unsigned best_ov = 0;
        unsigned best_cnt = 0;
        for (unsigned u = 0; u < uniq_n; ++u)
        {
            if (used[u]) continue;
            const unsigned ov = prev_mask ? psp_skin_popcount64(uniq_masks[u] & prev_mask) : 0u;
            const unsigned cnt = uniq_counts[u];
            if (seed < 0 || ov > best_ov || (ov == best_ov && cnt > best_cnt))
            {
                seed = (int)u;
                best_ov = ov;
                best_cnt = cnt;
            }
        }
        if (seed < 0) break;
        uint64_t active = uniq_masks[seed];
        used[seed] = 1;
        order[order_n++] = (unsigned)seed;

        for (;;)
        {
            /* Absorb all subsets of active (0 new bones). */
            for (unsigned u = 0; u < uniq_n; ++u)
            {
                if (!used[u] && (uniq_masks[u] & ~active) == 0ULL)
                {
                    used[u] = 1;
                    order[order_n++] = u;
                }
            }
            const unsigned cur_cnt = psp_skin_popcount64(active);
            if (cur_cnt >= 8u || order_n >= uniq_n) break;
            /* Pick unused mask adding fewest new bones within <=8 limit. */
            int best = -1;
            unsigned best_add = 9u;
            unsigned best_c = 0u;
            for (unsigned u = 0; u < uniq_n; ++u)
            {
                if (used[u]) continue;
                const unsigned add = psp_skin_popcount64(uniq_masks[u] & ~active);
                if (cur_cnt + add <= 8u)
                {
                    if (add < best_add || (add == best_add && uniq_counts[u] > best_c))
                    {
                        best = (int)u;
                        best_add = add;
                        best_c = uniq_counts[u];
                    }
                }
            }
            if (best < 0) break;
            active |= uniq_masks[best];
            used[best] = 1;
            order[order_n++] = (unsigned)best;
        }
        prev_mask = active;
    }
    if (io_prev_mask) *io_prev_mask = prev_mask;

    /* Counting-sort triangles into dst according to clustered group order. */
    unsigned group_pos[kMaxUniq];
    unsigned out_cursor = 0;
    for (unsigned k = 0; k < order_n; ++k)
    {
        const unsigned u = order[k];
        group_pos[u] = out_cursor;
        out_cursor += uniq_counts[u] * 3u;
    }
    for (unsigned t = 0; t < ntris; ++t)
    {
        const unsigned g = tri_group[t];
        const unsigned pos = group_pos[g];
        dst[pos + 0u] = src[t * 3u + 0u];
        dst[pos + 1u] = src[t * 3u + 1u];
        dst[pos + 2u] = src[t * 3u + 2u];
        group_pos[g] = pos + 3u;
    }
    return 1;
}

#endif
