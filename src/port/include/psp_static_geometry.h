#pragma once

#include <stdint.h>

struct PspGuVertex28
{
    float u, v;
    uint8_t r, g, b, a;
    int8_t nx, ny, nz, pad;
    float x, y, z;
};

// 24-byte unquantized PSP GE native vertex (GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF).
// Drops unused 8-bit normals (4B) while preserving exact float32 UV/XYZ, shared world GU_MODEL
// (0 24-bit GE float seams, 0 per-mesh matrix/UV state changes), and bit-exact BfVertex layout.
struct PspGuVertex24
{
    float u, v;
    uint8_t r, g, b, a;
    float x, y, z;
};

// 16-byte 16B-aligned PSP GE native vertex (GU_TEXTURE_16BIT | GU_COLOR_8888 | GU_VERTEX_16BIT).
// Drops unused 8-bit normals (4B) and quantizes UV (uint16 / 32768 * uv_scale + u/v_off) and
// XYZ (int16 / 32768 * pos_scale + ox/oy/oz), cutting static DDR traffic and RAM by 42.9%.
struct PspGuVertex16
{
    uint16_t u, v;
    uint8_t r, g, b, a;
    int16_t x, y, z, pad;
};

// 32-byte 16B-aligned per-mesh dequantization parameters stored after PspGuMeshEntry[mesh_count]
// in PSP1 v4 blobs. World-space JSP meshes snap (ox, oy, oz) to integer meters and power-of-2
// pos_scale (>=128.0f -> 1/256 m global grid) so adjacent meshes quantize shared edges identically.
struct PspGuQuant16
{
    float ox, oy, oz;
    float pos_scale;
    float u_off, v_off;
    float uv_scale;
    uint32_t flags;
};

// 16-byte 16B-aligned per-mesh position dequantization parameters stored after
// PspGuMeshEntry[mesh_count] in PSP1 v6 blobs (global UV16 uses scale=16, offset=-16).
struct PspGuPosQuant16
{
    float ox, oy, oz;
    float pos_scale;
};

// 12-byte 4B-aligned PSP GE native vertex (GU_TEXTURE_16BIT | GU_COLOR_5650 | GU_VERTEX_16BIT)
// for opaque static MODL meshes in PSP1 v6 (global UV16: scale=16, offset=-16).
struct PspGuVertex12C5650
{
    uint16_t u, v, color;
    int16_t x, y, z;
};

typedef char psp_gu_v28_size_check[sizeof(PspGuVertex28) == 28 ? 1 : -1];
typedef char psp_gu_v24_size_check[sizeof(PspGuVertex24) == 24 ? 1 : -1];
typedef char psp_gu_v16_size_check[sizeof(PspGuVertex16) == 16 ? 1 : -1];
typedef char psp_gu_v12_c5650_size_check[sizeof(PspGuVertex12C5650) == 12 ? 1 : -1];
typedef char psp_gu_pos_quant16_size_check[sizeof(PspGuPosQuant16) == 16 ? 1 : -1];
typedef char psp_gu_quant16_size_check[sizeof(PspGuQuant16) == 32 ? 1 : -1];

static const float PSP_GU_GLOBAL_UV16_SCALE  = 16.0f;
static const float PSP_GU_GLOBAL_UV16_OFFSET = -16.0f;

// PSP1 v1: flags=0, vertex_count expanded triangle-list PspGuVertex28 vertices.
// PSP1 v2: flags=unique vertex count (0 means v1 layout for this mesh), PspGuVertex28.
// PSP1 v3: flags=(unique vertex count) | optional PSP_GU_MESH_HAS_STRIP / PSP_GU_MESH_HAS_SPHERE;
//          mesh_count=0 (16B blob) marks a JSP peer whose geometry was merged into a lead atomic.
// PSP1 v4: same layout as v3, except vertex_stride=16 (PspGuVertex16) and PspGuQuant16[mesh_count]
//          immediately follows PspGuMeshEntry[mesh_count] before mesh payloads.
// PSP1 v5: same layout as v3 (no PspGuQuant16 table), except vertex_stride=24 (PspGuVertex24,
//          dropping unused 8-bit normals for -14.3% static DDR/RAM with 0 quantization seams).
// PSP1 v6: static MODL compact format with vertex_stride=0 (per-mesh format via flags bits 17..19),
//          PspGuPosQuant16[mesh_count] (16B/mesh) after PspGuMeshEntry[mesh_count], and global UV16
//          (scale=16.0f, offset=-16.0f) when PSP_GU_MESH_GLOBAL_UV16 is set.
// uint16 indices follow unique vertices at the next 16-byte boundary.
// In v3/v4 with PSP_GU_MESH_HAS_STRIP, a 16-byte aligned PspGuOfflineStripHeader + offsets + elements
// follows indices; with PSP_GU_MESH_HAS_SPHERE, a 16-byte aligned float[4] {cx,cy,cz,r} follows.
// vertex_count always counts draw elements; triangle/material order is unchanged.
enum
{
    PSP_GU_MESH_UNIQUE_MASK   = 0x0001FFFFu,
    PSP_GU_MESH_FMT_MASK      = 0x000E0000u,
    PSP_GU_MESH_FMT_V16_C5650 = 0x00000000u,
    PSP_GU_MESH_FMT_V16_C8888 = 0x00020000u,
    PSP_GU_MESH_FMT_V24_F32   = 0x00040000u,
    PSP_GU_MESH_GLOBAL_UV16   = 0x00100000u,
    PSP_GU_MESH_HAS_SPHERE    = 0x40000000u,
    PSP_GU_MESH_HAS_STRIP     = 0x80000000u,
    PSP_GU_OFFLINE_STRIP_BLOCK = 24u
};

struct PspGuMeshEntry
{
    uint32_t material_index, vertex_count, vertex_offset, flags;
};

struct PspGuOfflineStripHeader
{
    uint32_t strip_count;
    uint32_t block_count;
    uint32_t pad0;
    uint32_t pad1;
};

struct PspGuGeomData
{
    uint32_t magic, version, mesh_count, vertex_stride;
};

inline bool psp_gu_is_compact(const PspGuGeomData* g)
{
    return g && g->magic == 0x31505350u && g->version == 4u && g->vertex_stride == sizeof(PspGuVertex16);
}

inline bool psp_gu_is_v24(const PspGuGeomData* g)
{
    return g && g->magic == 0x31505350u && g->version == 5u && g->vertex_stride == sizeof(PspGuVertex24);
}

inline bool psp_gu_is_v6(const PspGuGeomData* g)
{
    return g && g->magic == 0x31505350u && g->version == 6u && g->vertex_stride == 0u;
}

inline uint32_t psp_gu_mesh_fmt(const PspGuMeshEntry& e)
{
    return e.flags & PSP_GU_MESH_FMT_MASK;
}

inline uint32_t psp_gu_mesh_stride(const PspGuGeomData* g, const PspGuMeshEntry& e)
{
    if (g && g->version == 6u)
    {
        const uint32_t fmt = psp_gu_mesh_fmt(e);
        if (fmt == PSP_GU_MESH_FMT_V16_C5650) return (uint32_t)sizeof(PspGuVertex12C5650);
        if (fmt == PSP_GU_MESH_FMT_V16_C8888) return (uint32_t)sizeof(PspGuVertex16);
        if (fmt == PSP_GU_MESH_FMT_V24_F32)   return (uint32_t)sizeof(PspGuVertex24);
        return 0u;
    }
    return g ? g->vertex_stride : (uint32_t)sizeof(PspGuVertex28);
}

inline const PspGuPosQuant16* psp_gu_pos_quant_table(const PspGuGeomData* g)
{
    if (!psp_gu_is_v6(g)) return 0;
    return (const PspGuPosQuant16*)((const uint8_t*)g + sizeof(PspGuGeomData) +
                                    g->mesh_count * sizeof(PspGuMeshEntry));
}

inline uint32_t psp_gu_unpack_5650_rgba8888(uint16_t c)
{
    const uint32_t r5 = c & 0x1Fu;
    const uint32_t g6 = (c >> 5) & 0x3Fu;
    const uint32_t b5 = (c >> 11) & 0x1Fu;
    const uint32_t r = (r5 << 3) | (r5 >> 2);
    const uint32_t g = (g6 << 2) | (g6 >> 4);
    const uint32_t b = (b5 << 3) | (b5 >> 2);
    return r | (g << 8) | (b << 16) | 0xFF000000u;
}

inline void psp_gu_dequant_v12_c5650(const PspGuVertex12C5650& sv, const PspGuPosQuant16& q,
                                     float& u, float& v, uint32_t& color,
                                     float& x, float& y, float& z)
{
    const float uv_step = PSP_GU_GLOBAL_UV16_SCALE * (1.0f / 32768.0f);
    const float pos_step = q.pos_scale * (1.0f / 32768.0f);
    u = (float)sv.u * uv_step + PSP_GU_GLOBAL_UV16_OFFSET;
    v = (float)sv.v * uv_step + PSP_GU_GLOBAL_UV16_OFFSET;
    color = psp_gu_unpack_5650_rgba8888(sv.color);
    x = (float)sv.x * pos_step + q.ox;
    y = (float)sv.y * pos_step + q.oy;
    z = (float)sv.z * pos_step + q.oz;
}

inline void psp_gu_dequant_v16_c8888(const PspGuVertex16& sv, const PspGuPosQuant16& q,
                                     float& u, float& v, uint32_t& color,
                                     float& x, float& y, float& z)
{
    const float uv_step = PSP_GU_GLOBAL_UV16_SCALE * (1.0f / 32768.0f);
    const float pos_step = q.pos_scale * (1.0f / 32768.0f);
    u = (float)sv.u * uv_step + PSP_GU_GLOBAL_UV16_OFFSET;
    v = (float)sv.v * uv_step + PSP_GU_GLOBAL_UV16_OFFSET;
    color = (uint32_t)sv.r | ((uint32_t)sv.g << 8) | ((uint32_t)sv.b << 16) | ((uint32_t)sv.a << 24);
    x = (float)sv.x * pos_step + q.ox;
    y = (float)sv.y * pos_step + q.oy;
    z = (float)sv.z * pos_step + q.oz;
}

inline bool psp_gu_is_float_geom(const PspGuGeomData* g)
{
    if (!g || g->magic != 0x31505350u || g->mesh_count == 0u) return false;
    return ((g->version >= 1u && g->version <= 3u && g->vertex_stride == sizeof(PspGuVertex28)) ||
            (g->version == 5u && g->vertex_stride == sizeof(PspGuVertex24)));
}

inline bool psp_gu_is_supported_geom(const PspGuGeomData* g)
{
    if (!g || g->magic != 0x31505350u || g->mesh_count == 0u) return false;
    return ((g->version >= 1u && g->version <= 3u && g->vertex_stride == sizeof(PspGuVertex28)) ||
            (g->version == 4u && g->vertex_stride == sizeof(PspGuVertex16)) ||
            (g->version == 5u && g->vertex_stride == sizeof(PspGuVertex24)) ||
            (g->version == 6u && g->vertex_stride == 0u));
}

inline const PspGuQuant16* psp_gu_quant_table(const PspGuGeomData* g)
{
    if (!psp_gu_is_compact(g)) return 0;
    return (const PspGuQuant16*)((const uint8_t*)g + sizeof(PspGuGeomData) +
                                 g->mesh_count * sizeof(PspGuMeshEntry));
}

inline uint32_t psp_gu_unique_vertices(const PspGuMeshEntry& e)
{
    return e.flags & PSP_GU_MESH_UNIQUE_MASK;
}

inline uint32_t psp_gu_stored_vertices(const PspGuMeshEntry& e)
{
    const uint32_t u = psp_gu_unique_vertices(e);
    return u ? u : e.vertex_count;
}

inline uint32_t psp_gu_index_offset_stride(const PspGuMeshEntry& e, uint32_t stride)
{
    return (e.vertex_offset + psp_gu_unique_vertices(e) * stride + 15u) & ~15u;
}

inline uint32_t psp_gu_index_offset(const PspGuMeshEntry& e)
{
    return psp_gu_index_offset_stride(e, (uint32_t)sizeof(PspGuVertex28));
}

inline uint32_t psp_gu_index_offset(const PspGuGeomData* g, const PspGuMeshEntry& e)
{
    return psp_gu_index_offset_stride(e, psp_gu_mesh_stride(g, e));
}

inline uint32_t psp_gu_offline_strip_header_offset_stride(const PspGuMeshEntry& e, uint32_t stride)
{
    return (psp_gu_index_offset_stride(e, stride) + e.vertex_count * sizeof(uint16_t) + 15u) & ~15u;
}

inline uint32_t psp_gu_offline_strip_header_offset(const PspGuMeshEntry& e)
{
    return psp_gu_offline_strip_header_offset_stride(e, (uint32_t)sizeof(PspGuVertex28));
}

inline uint32_t psp_gu_offline_strip_header_offset(const PspGuGeomData* g, const PspGuMeshEntry& e)
{
    return psp_gu_offline_strip_header_offset_stride(e, psp_gu_mesh_stride(g, e));
}

inline uint32_t psp_gu_offline_strip_elements_offset(uint32_t hdr_off, uint32_t block_count)
{
    return (hdr_off + sizeof(PspGuOfflineStripHeader) + (block_count + 1u) * sizeof(uint32_t) + 15u) & ~15u;
}

inline bool psp_gu_mesh_sphere(const void* blob, const PspGuMeshEntry& e, float out_sphere[4])
{
    if (!(e.flags & PSP_GU_MESH_HAS_SPHERE) || !blob) return false;
    const PspGuGeomData* g = (const PspGuGeomData*)blob;
    const uint32_t stride = psp_gu_mesh_stride(g, e);
    if (stride == 0u) return false;
    const uint8_t* base = (const uint8_t*)blob;
    const uint32_t unique = psp_gu_unique_vertices(e);
    uint32_t end = e.vertex_offset + psp_gu_stored_vertices(e) * stride;
    if (unique)
    {
        end = (end + 15u) & ~15u;
        end += e.vertex_count * sizeof(uint16_t);
    }
    if (e.flags & PSP_GU_MESH_HAS_STRIP)
    {
        end = (end + 15u) & ~15u;
        const PspGuOfflineStripHeader* hdr = (const PspGuOfflineStripHeader*)(base + end);
        end = psp_gu_offline_strip_elements_offset(end, hdr->block_count) + hdr->strip_count * sizeof(uint16_t);
    }
    end = (end + 15u) & ~15u;
    const float* s = (const float*)(base + end);
    out_sphere[0] = s[0]; out_sphere[1] = s[1]; out_sphere[2] = s[2]; out_sphere[3] = s[3];
    return true;
}

inline bool psp_gu_finite_f(float f)
{
    return (f == f) && ((f - f) == 0.0f);
}

// Validate once at load time, before any renderer pointer arithmetic or GE DMA.
inline bool psp_gu_geometry_valid(const void* blob, uint32_t size)
{
    if (!blob || ((uintptr_t)blob & 15u) || size < sizeof(PspGuGeomData)) return false;
    const PspGuGeomData* g = (const PspGuGeomData*)blob;
    if (g->magic != 0x31505350u) return false;
    const bool is_v4 = (g->version == 4u);
    const bool is_v5 = (g->version == 5u);
    const bool is_v6 = (g->version == 6u);
    if (is_v4)
    {
        if (g->vertex_stride != sizeof(PspGuVertex16)) return false;
    }
    else if (is_v5)
    {
        if (g->vertex_stride != sizeof(PspGuVertex24)) return false;
    }
    else if (is_v6)
    {
        if (g->vertex_stride != 0u || g->mesh_count == 0u) return false;
    }
    else
    {
        if ((g->version != 1u && g->version != 2u && g->version != 3u) ||
            g->vertex_stride != sizeof(PspGuVertex28))
            return false;
    }
    const uint32_t meta_per_mesh = (uint32_t)sizeof(PspGuMeshEntry) +
        (is_v4 ? (uint32_t)sizeof(PspGuQuant16) : (is_v6 ? (uint32_t)sizeof(PspGuPosQuant16) : 0u));
    if (g->mesh_count > (size - sizeof(*g)) / meta_per_mesh) return false;
    const PspGuMeshEntry* entries = (const PspGuMeshEntry*)(g + 1);
    uint32_t end = (uint32_t)sizeof(*g) + g->mesh_count * (uint32_t)sizeof(PspGuMeshEntry);
    if (is_v4)
    {
        const PspGuQuant16* quants = (const PspGuQuant16*)((const uint8_t*)blob + end);
        for (uint32_t m = 0; m < g->mesh_count; ++m)
        {
            const PspGuQuant16& q = quants[m];
            if (!psp_gu_finite_f(q.ox) || !psp_gu_finite_f(q.oy) || !psp_gu_finite_f(q.oz) ||
                !psp_gu_finite_f(q.pos_scale) || q.pos_scale <= 0.0f ||
                !psp_gu_finite_f(q.u_off) || !psp_gu_finite_f(q.v_off) ||
                !psp_gu_finite_f(q.uv_scale) || q.uv_scale <= 0.0f || q.flags != 0u)
                return false;
        }
        end += g->mesh_count * (uint32_t)sizeof(PspGuQuant16);
    }
    else if (is_v6)
    {
        const PspGuPosQuant16* pquants = (const PspGuPosQuant16*)((const uint8_t*)blob + end);
        for (uint32_t m = 0; m < g->mesh_count; ++m)
        {
            const PspGuPosQuant16& q = pquants[m];
            if (!psp_gu_finite_f(q.ox) || !psp_gu_finite_f(q.oy) || !psp_gu_finite_f(q.oz) ||
                !psp_gu_finite_f(q.pos_scale) || q.pos_scale <= 0.0f || q.pos_scale > 512.0f)
                return false;
        }
        end += g->mesh_count * (uint32_t)sizeof(PspGuPosQuant16);
    }
    const uint32_t allowed_flags = is_v6
        ? (PSP_GU_MESH_UNIQUE_MASK | PSP_GU_MESH_HAS_STRIP | PSP_GU_MESH_HAS_SPHERE |
           PSP_GU_MESH_FMT_MASK | PSP_GU_MESH_GLOBAL_UV16)
        : ((g->version >= 3u)
            ? (PSP_GU_MESH_UNIQUE_MASK | PSP_GU_MESH_HAS_STRIP | PSP_GU_MESH_HAS_SPHERE)
            : PSP_GU_MESH_UNIQUE_MASK);
    const uint32_t voff_align_mask = is_v6 ? 3u : 15u;
    for (uint32_t m = 0; m < g->mesh_count; ++m)
    {
        const PspGuMeshEntry& e = entries[m];
        uint32_t stride = g->vertex_stride;
        if (is_v6)
        {
            const uint32_t fmt = psp_gu_mesh_fmt(e);
            if (fmt == PSP_GU_MESH_FMT_V24_F32)
            {
                if ((e.flags & PSP_GU_MESH_GLOBAL_UV16) != 0u) return false;
                stride = (uint32_t)sizeof(PspGuVertex24);
            }
            else if (fmt == PSP_GU_MESH_FMT_V16_C5650)
            {
                if ((e.flags & PSP_GU_MESH_GLOBAL_UV16) == 0u) return false;
                stride = (uint32_t)sizeof(PspGuVertex12C5650);
            }
            else if (fmt == PSP_GU_MESH_FMT_V16_C8888)
            {
                if ((e.flags & PSP_GU_MESH_GLOBAL_UV16) == 0u) return false;
                stride = (uint32_t)sizeof(PspGuVertex16);
            }
            else
            {
                return false;
            }
        }
        const uint32_t unique = psp_gu_unique_vertices(e);
        if ((e.flags & ~allowed_flags) != 0u ||
            (e.vertex_offset & voff_align_mask) || e.vertex_offset < end || e.vertex_offset > size ||
            e.vertex_count % 3u || e.vertex_count > 0x7fffffffu ||
            (g->version == 1u && e.flags) || unique > 65536u ||
            psp_gu_stored_vertices(e) > (size - e.vertex_offset) / stride) return false;
        end = e.vertex_offset + psp_gu_stored_vertices(e) * stride;
        if (unique)
        {
            if (size - end < ((0u - end) & 15u)) return false;
            end = (end + 15u) & ~15u;
            if (e.vertex_count > (size - end) / sizeof(uint16_t)) return false;
            const uint16_t* indices = (const uint16_t*)((const uint8_t*)blob + end);
            for (uint32_t i = 0; i < e.vertex_count; ++i)
                if (indices[i] >= unique) return false;
            end += e.vertex_count * sizeof(uint16_t);
        }
        if (e.flags & PSP_GU_MESH_HAS_STRIP)
        {
            if (!unique || e.vertex_count == 0u) return false;
            if (size - end < ((0u - end) & 15u)) return false;
            end = (end + 15u) & ~15u;
            if (size - end < sizeof(PspGuOfflineStripHeader)) return false;
            const PspGuOfflineStripHeader* hdr = (const PspGuOfflineStripHeader*)((const uint8_t*)blob + end);
            const uint32_t expected_blocks = (e.vertex_count + PSP_GU_OFFLINE_STRIP_BLOCK - 1u) / PSP_GU_OFFLINE_STRIP_BLOCK;
            if (hdr->block_count != expected_blocks || hdr->pad0 != 0u || hdr->pad1 != 0u ||
                hdr->strip_count == 0u || hdr->strip_count >= e.vertex_count || (hdr->strip_count & 1u) != 0u)
                return false;
            end += sizeof(PspGuOfflineStripHeader);
            if ((hdr->block_count + 1u) > (size - end) / sizeof(uint32_t)) return false;
            const uint32_t* offsets = (const uint32_t*)((const uint8_t*)blob + end);
            if (offsets[0] != 0u || offsets[hdr->block_count] != hdr->strip_count + 2u) return false;
            for (uint32_t bi = 0; bi < hdr->block_count; ++bi)
            {
                if ((offsets[bi] & 1u) != 0u || offsets[bi] >= offsets[bi + 1u] ||
                    offsets[bi + 1u] - offsets[bi] < 2u || offsets[bi + 1u] > hdr->strip_count + 2u)
                    return false;
            }
            end += (hdr->block_count + 1u) * sizeof(uint32_t);
            if (size - end < ((0u - end) & 15u)) return false;
            end = (end + 15u) & ~15u;
            if (hdr->strip_count > (size - end) / sizeof(uint16_t)) return false;
            const uint16_t* elements = (const uint16_t*)((const uint8_t*)blob + end);
            for (uint32_t i = 0; i < hdr->strip_count; ++i)
                if (elements[i] >= unique) return false;
            end += hdr->strip_count * sizeof(uint16_t);
        }
        if (e.flags & PSP_GU_MESH_HAS_SPHERE)
        {
            if (size - end < ((0u - end) & 15u)) return false;
            end = (end + 15u) & ~15u;
            if (size - end < 16u) return false;
            const float* s = (const float*)((const uint8_t*)blob + end);
            for (int k = 0; k < 4; ++k)
                if (!psp_gu_finite_f(s[k])) return false;
            if (s[3] < 0.0f) return false;
            end += 16u;
        }
    }
    return end == size;
}

// Expanded logical view for the existing AABB builder and CPU clipper. GE uses
// vertices/indices directly, without expanding or allocating a second buffer.
struct PspOrderedStripMesh;
struct PspStaticVertices
{
    const PspGuVertex28* vertices;
    const PspGuVertex24* vertices24;
    const PspGuVertex16* vertices16;
    const PspGuQuant16* quant;
    const uint16_t* indices;
    const PspOrderedStripMesh* strip;
    uint32_t first;

    PspStaticVertices(const void* blob, const PspGuMeshEntry& e, uint32_t mesh_index = 0u)
        : vertices(0), vertices24(0), vertices16(0), quant(0), indices(0), strip(0), first(0)
    {
        const PspGuGeomData* g = (const PspGuGeomData*)blob;
        const uint8_t* base = (const uint8_t*)blob;
        if (psp_gu_is_v6(g))
        {
            // Keep v6 quantized meshes out of float28 casts; v24 fallback meshes expose vertices24 safely.
            if (psp_gu_mesh_fmt(e) == PSP_GU_MESH_FMT_V24_F32)
            {
                vertices24 = (const PspGuVertex24*)(base + e.vertex_offset);
                indices = psp_gu_unique_vertices(e)
                    ? (const uint16_t*)(base + psp_gu_index_offset_stride(e, sizeof(PspGuVertex24)))
                    : 0;
            }
        }
        else if (psp_gu_is_v24(g))
        {
            vertices24 = (const PspGuVertex24*)(base + e.vertex_offset);
            indices = psp_gu_unique_vertices(e)
                ? (const uint16_t*)(base + psp_gu_index_offset_stride(e, sizeof(PspGuVertex24)))
                : 0;
        }
        else if (psp_gu_is_compact(g))
        {
            vertices16 = (const PspGuVertex16*)(base + e.vertex_offset);
            quant = psp_gu_quant_table(g) + mesh_index;
            indices = psp_gu_unique_vertices(e)
                ? (const uint16_t*)(base + psp_gu_index_offset_stride(e, sizeof(PspGuVertex16)))
                : 0;
        }
        else
        {
            vertices = (const PspGuVertex28*)(base + e.vertex_offset);
            indices = psp_gu_unique_vertices(e)
                ? (const uint16_t*)(base + psp_gu_index_offset_stride(e, sizeof(PspGuVertex28)))
                : 0;
        }
    }
    PspStaticVertices(const PspGuVertex28* v, const uint16_t* i)
        : vertices(v), vertices24(0), vertices16(0), quant(0), indices(i), strip(0), first(0) {}
    PspStaticVertices(const PspGuVertex24* v24, const uint16_t* i)
        : vertices(0), vertices24(v24), vertices16(0), quant(0), indices(i), strip(0), first(0) {}
    PspStaticVertices(const PspGuVertex16* v16, const PspGuQuant16* q, const uint16_t* i)
        : vertices(0), vertices24(0), vertices16(v16), quant(q), indices(i), strip(0), first(0) {}

    bool is_v24() const { return vertices24 != 0; }
    bool is_compact() const { return vertices16 != 0; }
    const void* raw_vertices() const
    {
        return vertices24 ? (const void*)vertices24
                          : (vertices16 ? (const void*)vertices16 : (const void*)vertices);
    }
    const PspGuVertex28& operator[](uint32_t i) const { return vertices[indices ? indices[i] : i]; }
    const PspGuVertex24& v24(uint32_t i) const { return vertices24[indices ? indices[i] : i]; }
    const PspGuVertex16& v16(uint32_t i) const { return vertices16[indices ? indices[i] : i]; }

    PspStaticVertices operator+(uint32_t i) const
    {
        if (vertices24)
        {
            PspStaticVertices result(indices ? vertices24 : vertices24 + i, indices ? indices + i : 0);
            result.strip = strip;
            result.first = first + i;
            return result;
        }
        if (vertices16)
        {
            PspStaticVertices result(indices ? vertices16 : vertices16 + i, quant, indices ? indices + i : 0);
            result.strip = strip;
            result.first = first + i;
            return result;
        }
        PspStaticVertices result(indices ? vertices : vertices + i, indices ? indices + i : 0);
        result.strip = strip;
        result.first = first + i;
        return result;
    }
};
