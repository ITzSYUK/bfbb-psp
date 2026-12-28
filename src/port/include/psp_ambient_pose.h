#pragma once

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "psp_baked_skin.h"

// Quantized-phase baked rigid pose cache for pure decorative swaying SIMP props
// (e.g. seaWLong / seaWLong_hub: 25 in SM01, 141 in HB01, 78 in HB07, 40 in JF01).
//
// Why:
// - Without caching, every swaying seaweed instance runs iAnimEvalSKB + iModelAnimMatrices
//   in zEntSimpleObj_MgrUpdateRender AND build_bones_local_batch + 5x bone matrix GE emits +
//   GU_WEIGHTS(5) vertex transforms every frame in xModelBucket_RenderAlphaLayer.
// - With lazy quantized-phase baking (K=48 phases over the loop duration, ~83 ms/pose on a 4s
//   gentle sway -> smooth 12 Hz loop with zero pops), each visible prop renders as a single
//   unskinned GU_TEXTURE_16BIT | GU_COLOR_5551 | GU_VERTEX_32BITF | GU_INDEX_16BIT draw.
// - Strictly limited to pure decorative props with NO links, NO collision (chkby==0, penby==0),
//   NO movement/driver/animtable, single atomic, PSK1 v4, 1 batch, <=128 verts, <=8 bones.
// - All buffers are lazily allocated via caller callbacks and freed on scene unload (0 leaks).

enum
{
    PSP_AMB_MAX_ARCHETYPES = 8u,
    PSP_AMB_MAX_PHASES     = 48u,
    PSP_AMB_MAX_VERTS      = 128u,
    PSP_AMB_MAX_BONES      = 8u,
    PSP_AMB_PENDING_SLOTS  = 512u
};

// Matches GU_TEXTURE_16BIT | GU_COLOR_5551 | GU_VERTEX_32BITF (20 bytes/vert, PSP GE align rules):
//   uv: 2x uint16 @ 0..3 (align 2)
//   col5551: 1x uint16 @ 4..5 (align 2)
//   pad to align 4 -> @ 6..7 (2 bytes)
//   xyz: 3x float @ 8..19 (align 4)
struct PspAmbientPoseVert20
{
    uint16_t u;
    uint16_t v;
    uint16_t col5551;
    uint16_t pad;
    float x;
    float y;
    float z;
};

typedef char psp_amb_vert20_size_ok[(sizeof(PspAmbientPoseVert20) == 20u) ? 1 : -1];

static inline int psp_ambient_pose_phase_idx(float anim_time, float duration)
{
    if (!(duration > 0.05f)) return 0;
    float norm = anim_time / duration;
    if (!(norm >= 0.0f)) norm = 0.0f;
    int idx = (int)(norm * (float)PSP_AMB_MAX_PHASES);
    if (idx < 0) idx = 0;
    else if (idx >= (int)PSP_AMB_MAX_PHASES) idx = (int)PSP_AMB_MAX_PHASES - 1;
    return idx;
}

static inline float psp_ambient_pose_phase_time(int phase_idx, float duration,
                                                uint32_t num_phases = PSP_AMB_MAX_PHASES)
{
    if (num_phases <= 1u) return 0.0f;
    if (phase_idx < 0) phase_idx = 0;
    else if (phase_idx >= (int)num_phases) phase_idx = (int)num_phases - 1;
    return ((float)phase_idx + 0.5f) * (duration / (float)num_phases);
}

// Pure scalar CPU skinning of one PSK1 v4 batch (1..8 bones, 8-bit weights sum=128,
// signed int16 positions scaled by 16.0f / 32768.0f = 1/2048).
// bone_mats[b] is column-major ScePspFMatrix4 (16 floats): hier[b] * inv_bind[b].
static inline void psp_ambient_pose_bake_q16_batch(
    PspAmbientPoseVert20* out_verts,
    const uint8_t* vbase,
    const PspSkinHwBatch& batch,
    const float* bone_mats,
    uint32_t num_bones)
{
    const uint32_t nb = (uint32_t)batch.bone_count;
    const uint32_t stride = psp_skin_q16_stride(nb);
    const uint32_t uv_off = psp_skin_q16_uv_off(nb);
    const uint32_t col_off = psp_skin_q16_col_off(nb);
    const uint32_t pos_off = psp_skin_q16_pos_off(nb);
    const float inv_w = 1.0f / 128.0f;
    const float pos_unpack = 16.0f / 32768.0f;

    const uint32_t vcnt = batch.vertex_count;
    for (uint32_t vi = 0u; vi < vcnt; ++vi)
    {
        const uint8_t* vp = vbase + batch.vertex_offset + vi * stride;
        const uint16_t* uvp = (const uint16_t*)(vp + uv_off);
        const uint16_t* cp = (const uint16_t*)(vp + col_off);
        const int16_t* pp = (const int16_t*)(vp + pos_off);

        const float lx = (float)pp[0] * pos_unpack;
        const float ly = (float)pp[1] * pos_unpack;
        const float lz = (float)pp[2] * pos_unpack;

        float ox = 0.0f;
        float oy = 0.0f;
        float oz = 0.0f;
        for (uint32_t k = 0u; k < nb; ++k)
        {
            const uint8_t wb = vp[k];
            if (wb == 0u) continue;
            const uint32_t bi = (uint32_t)batch.bones[k];
            if (bi >= num_bones) continue;
            const float w = (float)wb * inv_w;
            const float* m = bone_mats + bi * 16u;
            ox += w * (m[0] * lx + m[4] * ly + m[8]  * lz + m[12]);
            oy += w * (m[1] * lx + m[5] * ly + m[9]  * lz + m[13]);
            oz += w * (m[2] * lx + m[6] * ly + m[10] * lz + m[14]);
        }

        PspAmbientPoseVert20& dst = out_verts[vi];
        dst.u = uvp[0];
        dst.v = uvp[1];
        dst.col5551 = cp[0];
        dst.pad = 0u;
        dst.x = ox;
        dst.y = oy;
        dst.z = oz;
    }
}

struct PspAmbientArchSlot
{
    const void* atomic;
    const void* anim;
    float duration;
    uint32_t vert_count;
    uint32_t idx_count;
    uint32_t num_bones;
    uint8_t is_strip;
    uint8_t material;
    uint8_t valid;
    uint8_t num_phases;
    uint8_t eval_flags; // 0 = zEntSimpleObj (flags=0), 2 = xAnimPlayEval (flags=2, zero root)
    uint8_t pad[3];
    const uint16_t* indices;
    uint64_t baked_mask;
    PspAmbientPoseVert20* pool; // vert_count * num_phases
};

struct PspAmbientPendingEntry
{
    const void* minst;
    const void* atomic;
    uint32_t frame;
    uint8_t arch_idx;
    uint8_t phase_idx;
    uint16_t pad;
};

struct PspAmbientPoseCache
{
    PspAmbientArchSlot arch[PSP_AMB_MAX_ARCHETYPES];
    PspAmbientPendingEntry pending[PSP_AMB_PENDING_SLOTS];
    uint32_t arch_count;
    uint32_t draws;
    uint32_t bakes;

    void init_zero()
    {
        memset(this, 0, sizeof(*this));
    }

    static uint32_t hash_ptr(const void* p)
    {
        uintptr_t v = (uintptr_t)p;
        v ^= v >> 4;
        v *= 2654435761u;
        return (uint32_t)(v >> 23) & (PSP_AMB_PENDING_SLOTS - 1u);
    }

    int find_or_register(const void* atomic, const void* anim, float duration,
                         uint32_t vert_count, uint32_t idx_count, uint32_t num_bones,
                         uint8_t is_strip, uint8_t material, const uint16_t* indices,
                         void* (*alloc_fn)(size_t), uint8_t max_phases = (uint8_t)PSP_AMB_MAX_PHASES,
                         uint8_t eval_flags = 0u)
    {
        if (max_phases == 0u || max_phases > PSP_AMB_MAX_PHASES)
            max_phases = (uint8_t)PSP_AMB_MAX_PHASES;
        for (uint32_t i = 0u; i < arch_count; ++i)
        {
            if (arch[i].valid && arch[i].atomic == atomic && arch[i].anim == anim &&
                arch[i].eval_flags == eval_flags && arch[i].num_phases >= max_phases)
                return (int)i;
        }
        if (arch_count >= PSP_AMB_MAX_ARCHETYPES || !alloc_fn) return -1;
        if (vert_count == 0u || vert_count > PSP_AMB_MAX_VERTS ||
            num_bones == 0u || num_bones > PSP_AMB_MAX_BONES ||
            !(duration > 0.05f) || !indices || idx_count < 3u)
            return -1;
        const size_t bytes = (size_t)vert_count * (size_t)max_phases * sizeof(PspAmbientPoseVert20);
        PspAmbientPoseVert20* pool = (PspAmbientPoseVert20*)alloc_fn(bytes);
        if (!pool) return -1;
        const uint32_t idx = arch_count++;
        PspAmbientArchSlot& s = arch[idx];
        s.atomic = atomic;
        s.anim = anim;
        s.duration = duration;
        s.vert_count = vert_count;
        s.idx_count = idx_count;
        s.num_bones = num_bones;
        s.is_strip = is_strip;
        s.material = material;
        s.valid = 1u;
        s.num_phases = max_phases;
        s.eval_flags = eval_flags;
        s.pad[0] = s.pad[1] = s.pad[2] = 0u;
        s.indices = indices;
        s.baked_mask = 0ULL;
        s.pool = pool;
        return (int)idx;
    }

    void bind_pending(const void* minst, const void* atomic, uint32_t frame,
                      int arch_idx, int phase_idx)
    {
        if (!minst || arch_idx < 0 || arch_idx >= (int)PSP_AMB_MAX_ARCHETYPES ||
            phase_idx < 0 || phase_idx >= (int)PSP_AMB_MAX_PHASES)
            return;
        const uint32_t base = hash_ptr(minst);
        uint32_t dst_slot = base;
        for (uint32_t k = 0u; k < 4u; ++k)
        {
            const uint32_t h = (base + k) & (PSP_AMB_PENDING_SLOTS - 1u);
            if (pending[h].frame != frame || pending[h].minst == minst)
            {
                dst_slot = h;
                break;
            }
        }
        PspAmbientPendingEntry& e = pending[dst_slot];
        e.minst = minst;
        e.atomic = atomic;
        e.frame = frame;
        e.arch_idx = (uint8_t)arch_idx;
        e.phase_idx = (uint8_t)phase_idx;
        e.pad = 0u;
    }

    const PspAmbientPendingEntry* lookup_pending(const void* minst, const void* atomic,
                                                 uint32_t frame) const
    {
        if (!minst || arch_count == 0u) return NULL;
        const uint32_t base = hash_ptr(minst);
        for (uint32_t k = 0u; k < 4u; ++k)
        {
            const uint32_t h = (base + k) & (PSP_AMB_PENDING_SLOTS - 1u);
            const PspAmbientPendingEntry& e = pending[h];
            if (e.minst == minst && e.atomic == atomic && e.frame == frame &&
                e.arch_idx < arch_count && arch[e.arch_idx].valid &&
                e.phase_idx < arch[e.arch_idx].num_phases)
                return &e;
        }
        return NULL;
    }

    void clear_pending()
    {
        memset(pending, 0, sizeof(pending));
    }

    void release_all(void (*free_fn)(void*))
    {
        for (uint32_t i = 0u; i < arch_count; ++i)
        {
            if (arch[i].pool && free_fn)
                free_fn(arch[i].pool);
            arch[i].pool = NULL;
            arch[i].valid = 0u;
            arch[i].baked_mask = 0ULL;
        }
        arch_count = 0u;
        memset(pending, 0, sizeof(pending));
    }
};
