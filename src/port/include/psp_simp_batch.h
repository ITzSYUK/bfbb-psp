#ifndef BFBB_PSP_SIMP_BATCH_H
#define BFBB_PSP_SIMP_BATCH_H

#include "psp_static_geometry.h"
#include <stdint.h>

enum
{
    PSP_SIMP_BATCH_CHUNK   = 0x00505354u, // Custom RW Clump extension ("PSB1")
    PSP_SIMP_BATCH_MAGIC   = 0x31425350u, // "PSB1" LE
    PSP_SIMP_BATCH_VERSION = 1u,
    PSP_SIMP_FLAG_DOUBLE_SIDED = 1u,
    PSP_SIMP_FLAG_HAS_TEXTURE  = 2u,
    PSP_SIMP_FLAG_ALPHA_CUTOUT = 4u
};

struct PspSimpBatchEntry
{
    char tex_name[32];      // ASCII texture name (null-terminated)
    uint32_t filter_addr;   // RW texture filterAddressing
    uint8_t mat_rgba[4];    // R, G, B, A
    float cx, cy, cz, r;    // world bounding sphere
    float max_dist_sq;      // 0.0f = no extra cap (bounded by DrawDistance)
    uint32_t psp1_off;      // 16B-aligned offset to embedded PSP1 v3 blob
    uint32_t psp1_size;     // size of embedded PSP1 v3 blob
    uint32_t flags;         // PSP_SIMP_FLAG_*
};

struct PspSimpBatchHeader
{
    uint32_t magic;           // PSP_SIMP_BATCH_MAGIC
    uint32_t version;         // PSP_SIMP_BATCH_VERSION (1)
    uint32_t batch_count;     // number of PspSimpBatchEntry records
    uint32_t merged_id_count; // sorted uint32_t merged SIMP asset IDs
    uint32_t total_bytes;     // exact PSB1 blob size
    uint32_t entries_off;     // 16B-aligned offset to PspSimpBatchEntry[batch_count]
    uint32_t ids_off;         // 16B-aligned offset to uint32_t[merged_id_count]
    uint32_t reserved;
};

static inline bool psp_simp_batch_range_ok(uint32_t off, uint32_t bytes, uint32_t total)
{
    return (off & 15u) == 0u && off <= total && bytes <= total - off;
}

static inline bool psp_simp_batch_valid(const void* data, uint32_t size)
{
    if (!data || size < sizeof(PspSimpBatchHeader)) return false;
    const PspSimpBatchHeader* h = (const PspSimpBatchHeader*)data;
    if (h->magic != PSP_SIMP_BATCH_MAGIC || h->version != PSP_SIMP_BATCH_VERSION) return false;
    if (h->total_bytes != size) return false;
    if (h->batch_count == 0u || h->batch_count > 1024u) return false;
    if (h->merged_id_count == 0u || h->merged_id_count > 4096u) return false;
    if (!psp_simp_batch_range_ok(h->entries_off, h->batch_count * (uint32_t)sizeof(PspSimpBatchEntry), size))
        return false;
    if (!psp_simp_batch_range_ok(h->ids_off, h->merged_id_count * 4u, size))
        return false;

    const uint32_t* ids = (const uint32_t*)((const uint8_t*)data + h->ids_off);
    for (uint32_t i = 1u; i < h->merged_id_count; ++i)
    {
        if (ids[i] <= ids[i - 1u]) return false; // strictly sorted for binary search
    }

    const PspSimpBatchEntry* entries = (const PspSimpBatchEntry*)((const uint8_t*)data + h->entries_off);
    for (uint32_t i = 0u; i < h->batch_count; ++i)
    {
        const PspSimpBatchEntry& e = entries[i];
        if (e.r <= 0.0f || e.psp1_size < sizeof(PspGuGeomData)) return false;
        if (!psp_simp_batch_range_ok(e.psp1_off, e.psp1_size, size)) return false;
        const void* gptr = (const uint8_t*)data + e.psp1_off;
        if (!psp_gu_geometry_valid(gptr, e.psp1_size)) return false;
    }
    return true;
}

static inline bool psp_simp_batch_contains_id(const PspSimpBatchHeader* h, uint32_t asset_id)
{
    if (!h || h->merged_id_count == 0u) return false;
    const uint32_t* ids = (const uint32_t*)((const uint8_t*)h + h->ids_off);
    uint32_t lo = 0u, hi = h->merged_id_count;
    while (lo < hi)
    {
        uint32_t mid = lo + ((hi - lo) >> 1u);
        uint32_t v = ids[mid];
        if (v == asset_id) return true;
        if (v < asset_id) lo = mid + 1u;
        else hi = mid;
    }
    return false;
}

#endif
