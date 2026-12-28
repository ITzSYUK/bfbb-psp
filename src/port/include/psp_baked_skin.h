#ifndef BFBB_PSP_BAKED_SKIN_H
#define BFBB_PSP_BAKED_SKIN_H

#include "psp_skin_bounds.h"
#include "psp_skin_compact.h"
#include "psp_skin_palette.h"
#include <stdint.h>

enum
{
    PSP_BAKED_SKIN_CHUNK           = 0x00505352u, // Custom RW geometry extension ("PSK1")
    PSP_BAKED_SKIN_MAGIC           = 0x314B5350u, // "PSK1" LE
    PSP_BAKED_SKIN_VERSION         = 1u,          // float weights + float UV/XYZ (28..56 B/vert)
    PSP_BAKED_SKIN_VERSION_COMPACT = 2u,          // GU_WEIGHT_8BIT + GU_TEXTURE_16BIT + GU_VERTEX_16BIT (20..24 B/vert)
    PSP_BAKED_SKIN_VERSION_W8      = 3u,          // GU_WEIGHT_8BIT + float UV/XYZ (28..32 B/vert, zero quant seams)
    PSP_BAKED_SKIN_VERSION_Q16     = 4u,          // GU_WEIGHT_8BIT + global UV16 + col5551 + XYZ16 (pos_scale=16.0f)
    PSP_BAKED_SKIN_FLAG_STRIP      = 0x0001u      // reserved[0] bit in v4: degenerate-stitched GU_TRIANGLE_STRIP
};

static const float PSP_BAKED_SKIN_V4_POS_SCALE = 16.0f;

// PSP GE hardware vertex layout for PSK1 v4:
//   GU_WEIGHT_8BIT | GU_WEIGHTS(nb) | GU_TEXTURE_16BIT | GU_COLOR_5551 | GU_VERTEX_16BIT
// Strict align-2 layout:
//   w[nb] @ 0 (u8, sum=128) | uv[2] @ align2(nb) (u16, global UV16) |
//   col5551 @ align2(nb)+4 (u16) | pos[3] @ align2(nb)+6 (int16, pos_scale=16.0f)
static inline uint32_t psp_skin_q16_uv_off(uint32_t nb)
{
    return (nb + 1u) & ~1u;
}

static inline uint32_t psp_skin_q16_col_off(uint32_t nb)
{
    return ((nb + 1u) & ~1u) + 4u;
}

static inline uint32_t psp_skin_q16_pos_off(uint32_t nb)
{
    return ((nb + 1u) & ~1u) + 6u;
}

static inline uint32_t psp_skin_q16_stride(uint32_t nb)
{
    return ((nb + 1u) & ~1u) + 12u;
}

static inline uint32_t psp_skin_unpack_5551_rgba8888(uint16_t c)
{
    const uint32_t r5 = c & 0x1Fu;
    const uint32_t g5 = (c >> 5) & 0x1Fu;
    const uint32_t b5 = (c >> 10) & 0x1Fu;
    const uint32_t a1 = (c >> 15) & 1u;
    const uint32_t r = (r5 << 3) | (r5 >> 2);
    const uint32_t g = (g5 << 3) | (g5 >> 2);
    const uint32_t b = (b5 << 3) | (b5 >> 2);
    return r | (g << 8) | (b << 16) | (a1 ? 0xFF000000u : 0u);
}

// 64-byte 16-byte-aligned header for offline-baked PSP GE hardware skinning data.
// Embedded inside RpGeometry 0x03 Extension by tools/ps2_geometry.py (--offline-skins).
// In version 2, a 32-byte PspGuQuant16 immediately follows this 64-byte header (offset 64..95).
struct PspBakedSkinHeader
{
    uint32_t magic;            // PSP_BAKED_SKIN_MAGIC
    uint32_t version;          // 1 (float) or 2 (compact 8-bit weights + 16-bit UV/XYZ)
    uint32_t num_bones;        // 1..64 (must match RpSkin::numBones)
    uint32_t num_verts;        // must match RpGeometry::numVertices
    uint32_t batch_count;      // >= 1
    uint32_t total_bytes;      // exact size of PSK1 blob
    uint64_t used_mask;        // bitmask of referenced bones (0..num_bones-1)
    uint32_t baked_colors_off; // uint32_t[num_verts] (16B aligned)
    uint32_t bone_bounds_off;  // PspSkinBoneBox[num_bones] (16B aligned)
    uint32_t inv_binds_off;    // float[num_bones * 16] ScePspFMatrix4 (16B aligned)
    uint32_t batches_off;      // PspSkinHwBatch[batch_count] (16B aligned)
    uint32_t payload_off;      // GE vertex + uint16 index data (16B aligned)
    uint32_t payload_bytes;    // byte size of payload
    uint32_t reserved[2];
};

static inline const PspGuQuant16* psp_baked_skin_quant(const void* data)
{
    if (!data) return 0;
    const PspBakedSkinHeader* h = (const PspBakedSkinHeader*)data;
    if (h->version != PSP_BAKED_SKIN_VERSION_COMPACT) return 0;
    return (const PspGuQuant16*)((const uint8_t*)data + sizeof(PspBakedSkinHeader));
}

static inline bool psp_baked_skin_range_ok(uint32_t off, uint32_t bytes, uint32_t total)
{
    return (off & 15u) == 0u && off <= total && bytes <= total - off;
}

static inline bool psp_baked_skin_valid(const void* data, uint32_t size,
                                        uint32_t num_bones, uint32_t num_verts,
                                        uint32_t num_mats)
{
    if (!data || size < sizeof(PspBakedSkinHeader)) return false;
    const PspBakedSkinHeader* h = (const PspBakedSkinHeader*)data;
    const bool is_v2 = (h->version == PSP_BAKED_SKIN_VERSION_COMPACT);
    const bool is_v3 = (h->version == PSP_BAKED_SKIN_VERSION_W8);
    const bool is_v4 = (h->version == PSP_BAKED_SKIN_VERSION_Q16);
    if (h->magic != PSP_BAKED_SKIN_MAGIC ||
        (h->version != PSP_BAKED_SKIN_VERSION && !is_v2 && !is_v3 && !is_v4))
        return false;
    if (is_v4)
    {
        if ((h->reserved[0] & ~PSP_BAKED_SKIN_FLAG_STRIP) != 0u || h->reserved[1] != 0u)
            return false;
    }
    else
    {
        if (h->reserved[0] != 0u || h->reserved[1] != 0u)
            return false;
    }
    if (h->total_bytes != size) return false;
    const bool is_strip = is_v4 && ((h->reserved[0] & PSP_BAKED_SKIN_FLAG_STRIP) != 0u);
    const uint32_t min_hdr = (uint32_t)sizeof(PspBakedSkinHeader) + (is_v2 ? (uint32_t)sizeof(PspGuQuant16) : 0u);
    if (size < min_hdr) return false;
    if (is_v2)
    {
        const PspGuQuant16* q = psp_baked_skin_quant(data);
        if (!q || !psp_gu_finite_f(q->ox) || !psp_gu_finite_f(q->oy) || !psp_gu_finite_f(q->oz) ||
            !psp_gu_finite_f(q->pos_scale) || q->pos_scale <= 0.0f ||
            !psp_gu_finite_f(q->u_off) || !psp_gu_finite_f(q->v_off) ||
            !psp_gu_finite_f(q->uv_scale) || q->uv_scale <= 0.0f || q->flags != 0u)
            return false;
    }
    if (h->num_bones == 0u || h->num_bones > 64u || h->num_bones != num_bones) return false;
    if (h->num_verts == 0u || h->num_verts != num_verts) return false;
    if (h->batch_count == 0u || h->batch_count > 4096u) return false;
    if (h->payload_bytes == 0u || h->payload_bytes > 512u * 1024u) return false;

    if (h->baked_colors_off < min_hdr || h->bone_bounds_off < min_hdr ||
        h->inv_binds_off < min_hdr || h->batches_off < min_hdr || h->payload_off < min_hdr)
        return false;
    if (!psp_baked_skin_range_ok(h->baked_colors_off, num_verts * 4u, size)) return false;
    if (!psp_baked_skin_range_ok(h->bone_bounds_off, num_bones * (uint32_t)sizeof(PspSkinBoneBox), size)) return false;
    if (!psp_baked_skin_range_ok(h->inv_binds_off, num_bones * 64u, size)) return false;
    if (!psp_baked_skin_range_ok(h->batches_off, h->batch_count * (uint32_t)sizeof(PspSkinHwBatch), size)) return false;
    if (!psp_baked_skin_range_ok(h->payload_off, h->payload_bytes, size)) return false;

    const PspSkinHwBatch* batches = (const PspSkinHwBatch*)((const uint8_t*)data + h->batches_off);
    for (uint32_t bi = 0u; bi < h->batch_count; ++bi)
    {
        const PspSkinHwBatch& b = batches[bi];
        if (is_strip)
        {
            if (b.count < 3u) return false;
        }
        else
        {
            if (b.count < 3u || (b.count % 3u) != 0u) return false;
        }
        if (b.vertex_count == 0u || b.vertex_count > 65535u) return false;
        if (b.material >= num_mats) return false;
        if (b.bone_count == 0u || b.bone_count > 8u) return false;
        for (uint32_t k = 0u; k < b.bone_count; ++k)
        {
            if (b.bones[k] >= num_bones) return false;
        }
        const uint32_t stride = is_v4
            ? psp_skin_q16_stride((uint32_t)b.bone_count)
            : (is_v2 ? psp_skin_compact_stride((uint32_t)b.bone_count)
                     : (is_v3 ? psp_skin_w8_stride((uint32_t)b.bone_count)
                              : (24u + (uint32_t)b.bone_count * 4u)));
        if (b.count > h->payload_bytes / 2u) return false;
        const uint32_t vbytes = b.vertex_count * stride;
        const uint32_t ibytes = b.count * 2u;
        if (!psp_baked_skin_range_ok(b.vertex_offset, vbytes, h->payload_bytes)) return false;
        if (!psp_baked_skin_range_ok(b.index_offset, ibytes, h->payload_bytes)) return false;
        const uint8_t* payload = (const uint8_t*)data + h->payload_off;
        const uint16_t* bidx = (const uint16_t*)(payload + b.index_offset);
        if (b.index_offset & 1u) return false;
        for (uint32_t k = 0u; k < b.count; ++k)
        {
            if (bidx[k] >= b.vertex_count) return false;
        }
    }
    return true;
}

#endif
