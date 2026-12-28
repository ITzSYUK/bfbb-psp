#pragma once
#include "psp_static_geometry.h"
#include <string.h>

// No triangle sorting, vertex welding or ADC reconstruction. Each 8-triangle
// block starts at even strip parity; only repeated-index degenerates join blocks.
enum { PSP_STRIP_BLOCK = 24, PSP_STRIP_BLOCK_MAX = 48 };
inline unsigned psp_ordered_strip_block(const uint16_t* src, unsigned count, uint16_t* out)
{
    unsigned n = 0;
    for (unsigned i = 0; i < count; i += 3)
    {
        const uint16_t* t = src + i;
        if (n >= 2)
        {
            uint16_t a = out[n - 2], b = out[n - 1];
            if ((n - 2) & 1u) { uint16_t tmp = a; a = b; b = tmp; }
            unsigned k;
            for (k = 0; k < 3; ++k)
                if (t[k] == a && t[(k + 1) % 3] == b) break;
            if (k < 3) { out[n++] = t[(k + 2) % 3]; continue; }
            // Restart with the exact source orientation at even parity.
            const unsigned odd = n & 1u;
            out[n] = out[n - 1]; ++n;
            out[n++] = t[0];
            if (odd) out[n++] = t[0];
        }
        out[n++] = t[0]; out[n++] = t[1]; out[n++] = t[2];
    }
    if (n & 1u) { out[n] = out[n - 1]; ++n; }
    return n;
}

struct PspOrderedStripMesh
{
    const uint32_t* offsets; // block payload starts; sentinel includes final 2-index gap
    const uint16_t* elements;
    uint32_t source_count;
};

inline bool psp_gu_offline_strip_mesh(const void* blob, const PspGuMeshEntry& e, PspOrderedStripMesh& out)
{
    if (!(e.flags & PSP_GU_MESH_HAS_STRIP) || !blob) return false;
    const uint8_t* base = (const uint8_t*)blob;
    const uint32_t hdr_off = psp_gu_offline_strip_header_offset((const PspGuGeomData*)blob, e);
    const PspGuOfflineStripHeader* hdr = (const PspGuOfflineStripHeader*)(base + hdr_off);
    out.offsets = (const uint32_t*)(hdr + 1);
    out.elements = (const uint16_t*)(base + psp_gu_offline_strip_elements_offset(hdr_off, hdr->block_count));
    out.source_count = e.vertex_count;
    return true;
}
struct PspOrderedStripCache
{
    uint32_t bytes, mesh_count;
    // PspOrderedStripMesh[mesh_count], offset arrays, aligned index payloads follow.
    PspOrderedStripMesh* meshes() { return (PspOrderedStripMesh*)(this + 1); }
};

inline unsigned psp_ordered_strip_mesh(const uint16_t* src, unsigned count,
                                       uint16_t* out, uint32_t* offsets)
{
    uint16_t block[PSP_STRIP_BLOCK_MAX];
    unsigned n = 0, bi = 0;
    for (unsigned i = 0; i < count; i += PSP_STRIP_BLOCK, ++bi)
    {
        unsigned size = count - i;
        if (size > PSP_STRIP_BLOCK) size = PSP_STRIP_BLOCK;
        unsigned len = psp_ordered_strip_block(src + i, size, block);
        if (i)
        {
            if (out) { out[n] = out[n - 1]; out[n + 1] = block[0]; }
            n += 2;
        }
        if (offsets) offsets[bi] = n;
        if (out) memcpy(out + n, block, len * sizeof(uint16_t));
        n += len;
    }
    if (offsets) offsets[bi] = n + 2;
    return n;
}

// Bounded, single allocation for indexed static PSP1 v2 meshes. Input has passed
// psp_gu_geometry_valid(). Exhaustion leaves the original triangle list intact.
inline PspOrderedStripCache* psp_ordered_strip_build(const PspGuGeomData* gu,
        unsigned budget, void* (*allocate)(unsigned))
{
    const unsigned mesh_count = gu->mesh_count;
    const PspGuMeshEntry* entries = (const PspGuMeshEntry*)(gu + 1);
    uint64_t bytes = sizeof(PspOrderedStripCache) + (uint64_t)mesh_count * sizeof(PspOrderedStripMesh);
    if (bytes > budget) return 0;
    unsigned accepted = 0;
    for (unsigned m = 0; m < mesh_count; ++m)
    {
        const PspGuMeshEntry& e = entries[m];
        const PspStaticVertices v(gu, e, m);
        if (!v.indices || !e.vertex_count || e.vertex_count % 3u) continue;
        const unsigned n = psp_ordered_strip_mesh(v.indices, e.vertex_count, 0, 0);
        if (n >= e.vertex_count) continue;
        bytes += ((e.vertex_count + PSP_STRIP_BLOCK - 1) / PSP_STRIP_BLOCK + 1) * 4u;
        bytes = (bytes + 15u) & ~(uint64_t)15u;
        bytes += n * 2u; ++accepted;
    }
    if (!accepted || bytes > budget) return 0;
    PspOrderedStripCache* cache = (PspOrderedStripCache*)allocate((unsigned)bytes);
    if (!cache) return 0;
    memset(cache, 0, (unsigned)bytes);
    cache->bytes = (unsigned)bytes; cache->mesh_count = mesh_count;
    uintptr_t at = (uintptr_t)(cache->meshes() + mesh_count);
    for (unsigned m = 0; m < mesh_count; ++m)
    {
        const PspGuMeshEntry& e = entries[m];
        const PspStaticVertices v(gu, e, m);
        if (!v.indices || !e.vertex_count || e.vertex_count % 3u) continue;
        const unsigned n = psp_ordered_strip_mesh(v.indices, e.vertex_count, 0, 0);
        if (n >= e.vertex_count) continue;
        PspOrderedStripMesh& dst = cache->meshes()[m];
        uint32_t* dst_offsets = (uint32_t*)at;
        at += ((e.vertex_count + PSP_STRIP_BLOCK - 1) / PSP_STRIP_BLOCK + 1) * 4u;
        at = (at + 15u) & ~(uintptr_t)15u;
        uint16_t* dst_elements = (uint16_t*)at;
        dst.offsets = dst_offsets; dst.elements = dst_elements; dst.source_count = e.vertex_count;
        psp_ordered_strip_mesh(v.indices, e.vertex_count, dst_elements, dst_offsets);
        at += n * 2u;
    }
    return cache;
}
inline bool psp_ordered_strip_range(const PspOrderedStripMesh* mesh, unsigned first,
        unsigned count, const uint16_t*& elements, unsigned& length)
{
    if (!mesh || !mesh->offsets || !count || first % PSP_STRIP_BLOCK ||
        first > mesh->source_count || count > mesh->source_count - first) return false;
    unsigned end = first + count;
    if (end != mesh->source_count && end % PSP_STRIP_BLOCK) return false;
    unsigned a = mesh->offsets[first / PSP_STRIP_BLOCK];
    unsigned b = mesh->offsets[(end + PSP_STRIP_BLOCK - 1) / PSP_STRIP_BLOCK] - 2;
    if (b <= a || b - a >= count || b - a > 65535u) return false;
    elements = mesh->elements + a; length = b - a;
    return true;
}
