#ifndef BFBB_PSP_ENV_PVS_H
#define BFBB_PSP_ENV_PVS_H

#include <math.h>
#include <stdint.h>

enum
{
    PSP_ENV_PVS_CHUNK   = 0x00505353u, // Custom RW Clump extension ("PVS1")
    PSP_ENV_PVS_MAGIC   = 0x31535650u, // "PVS1" LE
    PSP_ENV_PVS_VERSION = 1u
};

// Conservative 0-leak 3D cell PVS for static world JSP atomics.
// Embedded in the first JSP RpClump's 0x03 Extension by tools/psp_pvs.py.
// Bit `node_idx` in the camera cell's row is 0 only when the inflated atomic sphere
// is provably occluded from all 8 corners + center of the inflated camera cell.
struct PspEnvPvsHeader
{
    uint32_t magic;       // PSP_ENV_PVS_MAGIC
    uint32_t version;     // PSP_ENV_PVS_VERSION (1)
    uint32_t node_count;  // must match env->jsp->jspNodeCount
    uint32_t word_count;  // (node_count + 31) / 32
    float origin_x;
    float origin_y;
    float origin_z;
    float cell_size_xz;
    float cell_size_y;
    uint16_t nx;
    uint16_t ny;
    uint16_t nz;
    uint16_t flags;
    uint32_t cell_count;  // nx * ny * nz
    // Followed immediately by uint32_t bitsets[cell_count * word_count].
};

static inline bool psp_env_pvs_valid(const void* data, uint32_t size)
{
    if (!data || size < sizeof(PspEnvPvsHeader)) return false;
    const PspEnvPvsHeader* h = (const PspEnvPvsHeader*)data;
    if (h->magic != PSP_ENV_PVS_MAGIC || h->version != PSP_ENV_PVS_VERSION) return false;
    if (h->node_count == 0u || h->node_count > 8192u) return false;
    if (h->word_count != (h->node_count + 31u) / 32u) return false;
    if (h->nx == 0u || h->ny == 0u || h->nz == 0u) return false;
    if (!(h->cell_size_xz > 0.5f) || !(h->cell_size_y > 0.5f)) return false;
    const uint32_t cc = (uint32_t)h->nx * (uint32_t)h->ny * (uint32_t)h->nz;
    if (cc != h->cell_count || cc > 65536u) return false;
    const uint64_t payload_bytes = (uint64_t)cc * (uint64_t)h->word_count * 4u;
    if ((uint64_t)sizeof(PspEnvPvsHeader) + payload_bytes > (uint64_t)size) return false;
    return true;
}

static inline const uint32_t* psp_env_pvs_row(const PspEnvPvsHeader* h,
                                              float cam_x, float cam_y, float cam_z)
{
    if (!h) return NULL;
    const float fx = (cam_x - h->origin_x) / h->cell_size_xz;
    const float fy = (cam_y - h->origin_y) / h->cell_size_y;
    const float fz = (cam_z - h->origin_z) / h->cell_size_xz;
    if (fx < 0.0f || fy < 0.0f || fz < 0.0f) return NULL;
    const uint32_t ix = (uint32_t)fx;
    const uint32_t iy = (uint32_t)fy;
    const uint32_t iz = (uint32_t)fz;
    if (ix >= (uint32_t)h->nx || iy >= (uint32_t)h->ny || iz >= (uint32_t)h->nz) return NULL;
    const uint32_t cell = (iy * (uint32_t)h->nz + iz) * (uint32_t)h->nx + ix;
    const uint32_t* table = (const uint32_t*)(h + 1);
    return table + cell * h->word_count;
}

static inline bool psp_env_pvs_visible(const uint32_t* row, uint32_t node_idx)
{
    return ((row[node_idx >> 5u] >> (node_idx & 31u)) & 1u) != 0u;
}

#endif
