#ifndef BFBB_PSP_INLINE_CLIP_H
#define BFBB_PSP_INLINE_CLIP_H

#include "psp_static_geometry.h"
extern "C" {
#include "view_clip.h"
}
#include <stdint.h>
#include <string.h>

template <typename V>
inline uint32_t psp_pack_psp1_color(const V& v)
{
    uint32_t c;
    memcpy(&c, &v.r, 4);
    return c;
}

inline void psp_copy_psp1_to_bf(const PspGuVertex28& sv, BfVertex& dv)
{
    dv.u = sv.u;
    dv.v = sv.v;
    dv.color = psp_pack_psp1_color(sv);
    dv.x = sv.x;
    dv.y = sv.y;
    dv.z = sv.z;
}

inline void psp_copy_psp1_to_bf(const PspGuVertex24& sv, BfVertex& dv)
{
    dv.u = sv.u;
    dv.v = sv.v;
    dv.color = psp_pack_psp1_color(sv);
    dv.x = sv.x;
    dv.y = sv.y;
    dv.z = sv.z;
}

inline bool psp_same_bf_pos(const BfVertex& a, const BfVertex& b)
{
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
inline uint32_t psp_interp_rgba(uint32_t ca, uint32_t cb, float t)
{
    if (ca == cb) return ca;
    uint32_t w = (uint32_t)(t * 256.0f + 0.5f);
    if (w > 256u) w = 256u;
    uint32_t iw = 256u - w;
    uint32_t r  = ((ca & 0xFFu) * iw + (cb & 0xFFu) * w + 128u) >> 8;
    uint32_t g  = (((ca >> 8) & 0xFFu) * iw + ((cb >> 8) & 0xFFu) * w + 128u) >> 8;
    uint32_t bl = (((ca >> 16) & 0xFFu) * iw + ((cb >> 16) & 0xFFu) * w + 128u) >> 8;
    uint32_t al = (((ca >> 24) & 0xFFu) * iw + ((cb >> 24) & 0xFFu) * w + 128u) >> 8;
    return r | (g << 8) | (bl << 16) | (al << 24);
}

inline BfVertex psp_interp_bf_edge(const BfVertex& a, const BfVertex& b, float da, float db)
{
    float denom = da - db;
    float t = (denom != 0.0f) ? (da / denom) : 0.0f;
    if (t < 0.0f) t = 0.0f;
    else if (t > 1.0f) t = 1.0f;
    BfVertex out;
    out.u = a.u + (b.u - a.u) * t;
    out.v = a.v + (b.v - a.v) * t;
    out.x = a.x + (b.x - a.x) * t;
    out.y = a.y + (b.y - a.y) * t;
    out.z = a.z + (b.z - a.z) * t;
    out.color = psp_interp_rgba(a.color, b.color, t);
    return out;
}

template <typename V>
inline BfVertex psp_interp_psp1_edge(const V& a, const V& b, float da, float db)
{
    float denom = da - db;
    float t = (denom != 0.0f) ? (da / denom) : 0.0f;
    if (t < 0.0f) t = 0.0f;
    else if (t > 1.0f) t = 1.0f;
    BfVertex out;
    out.u = a.u + (b.u - a.u) * t;
    out.v = a.v + (b.v - a.v) * t;
    out.x = a.x + (b.x - a.x) * t;
    out.y = a.y + (b.y - a.y) * t;
    out.z = a.z + (b.z - a.z) * t;
    out.color = psp_interp_rgba(psp_pack_psp1_color(a), psp_pack_psp1_color(b), t);
    return out;
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
inline BfVertex psp_ordered_interp_bf(const BfVertex& a, const BfVertex& b, float da, float db)
{
    const BfVertex* pa = &a;
    const BfVertex* pb = &b;
    float pda = da, pdb = db;
    if (a.x > b.x || (a.x == b.x && a.y > b.y) ||
        (a.x == b.x && a.y == b.y && a.z > b.z))
    {
        pa = &b; pb = &a; pda = db; pdb = da;
    }
    return psp_interp_bf_edge(*pa, *pb, pda, pdb);
}

template <typename V>
#if defined(__GNUC__)
__attribute__((noinline))
#endif
inline BfVertex psp_ordered_interp_psp1(const V& a, const V& b, float da, float db)
{
    const V* pa = &a;
    const V* pb = &b;
    float pda = da, pdb = db;
    if (a.x > b.x || (a.x == b.x && a.y > b.y) ||
        (a.x == b.x && a.y == b.y && a.z > b.z))
    {
        pa = &b; pb = &a; pda = db; pdb = da;
    }
    return psp_interp_psp1_edge(*pa, *pb, pda, pdb);
}

inline int psp_append_poly_vert(BfVertex out[12], int count, const BfVertex& v)
{
    if (count > 0 && psp_same_bf_pos(out[count - 1], v)) return count;
    if (count >= 12) return -1;
    out[count] = v;
    return count + 1;
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
inline int psp_clip_bf_polygon_plane(const BfPlane& pl, const BfVertex* in, int count, BfVertex out[12])
{
    if (count < 3) return 0;
    const float px = pl.x, py = pl.y, pz = pl.z, pd_off = pl.d;
    BfVertex previous = in[count - 1];
    float pd = px * previous.x + py * previous.y + pz * previous.z + pd_off;
    int n = 0;
    for (int i = 0; i < count; ++i)
    {
        const BfVertex& current = in[i];
        float cd = px * current.x + py * current.y + pz * current.z + pd_off;
        if ((pd < 0.0f) != (cd < 0.0f))
        {
            if (pd == cd) return -1;
            n = psp_append_poly_vert(out, n, psp_ordered_interp_bf(previous, current, pd, cd));
            if (n < 0) return -1;
        }
        if (cd >= 0.0f)
        {
            n = psp_append_poly_vert(out, n, current);
            if (n < 0) return -1;
        }
        previous = current;
        pd = cd;
    }
    if (n > 1 && psp_same_bf_pos(out[0], out[n - 1])) --n;
    return n;
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
inline size_t psp_emit_poly_fan(const BfVertex* poly, int n, BfVertex* dst, size_t cap)
{
    if (n < 3 || n > 9) return 0u;
    const size_t need = (size_t)(n - 2) * 3u;
    if (need > cap) return 0u;
    size_t out = 0u;
    for (int k = n - 1; k > 1; --k)
    {
        dst[out++] = poly[0];
        dst[out++] = poly[k - 1];
        dst[out++] = poly[k];
    }
    return out;
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
inline size_t psp_clip_bf_poly_masked_tail(const BfPlane planes[6], unsigned mask, unsigned first_p,
                                           BfVertex buffers[2][12], int n, int side,
                                           BfVertex* dst, size_t cap)
{
    for (unsigned p = first_p; p < 6u && n >= 3; ++p)
    {
        if (!(mask & (1u << p))) continue;
        n = psp_clip_bf_polygon_plane(planes[p], buffers[side], n, buffers[side ^ 1]);
        if (n < 0) return 0u;
        side ^= 1;
    }
    if (n < 3) return 0u;
    return psp_emit_poly_fan(buffers[side], n, dst, cap);
}

// Clip a single PSP1 triangle (PspGuVertex24 or PspGuVertex28) against one plane using precomputed
// vertex distances, writing directly to BfVertex destination without an intermediate BfVertex tri[3] copy.
template <typename V>
#if defined(__GNUC__)
__attribute__((noinline))
#endif
inline size_t psp_clip_psp1_tri_single_known_d(const V* v0, const V* v1, const V* v2,
                                                float d0, float d1, float d2, BfVertex* dst, size_t cap)
{
    const V* sv[3] = { v0, v1, v2 };
    const float td[3] = { d0, d1, d2 };
    BfVertex poly[12];
    int pn = 0;
    int prev = 2;
    float pd = td[2];
    for (int cur = 0; cur < 3; ++cur)
    {
        float cd = td[cur];
        if ((pd < 0.0f) != (cd < 0.0f))
        {
            pn = psp_append_poly_vert(poly, pn, psp_ordered_interp_psp1(*sv[prev], *sv[cur], pd, cd));
            if (pn < 0) return 0u;
        }
        if (cd >= 0.0f)
        {
            BfVertex tmp;
            psp_copy_psp1_to_bf(*sv[cur], tmp);
            pn = psp_append_poly_vert(poly, pn, tmp);
            if (pn < 0) return 0u;
        }
        prev = cur;
        pd = cd;
    }
    if (pn > 1 && psp_same_bf_pos(poly[0], poly[pn - 1])) --pn;
    if (pn < 3) return 0u;
    if (pn == 3)
    {
        if (cap < 3u) return 0u;
        dst[0] = poly[0]; dst[1] = poly[1]; dst[2] = poly[2];
        return 3u;
    }
    return psp_emit_poly_fan(poly, pn, dst, cap);
}

// Clip a single PSP1 triangle (PspGuVertex24 or PspGuVertex28) directly against a masked subset of
// planes into BfVertex dst, avoiding BfVertex tri[3] conversion and external view_clip.c calls.
template <typename V>
#if defined(__GNUC__)
__attribute__((noinline))
#endif
inline size_t psp_clip_psp1_tri_masked_to_bf(const BfPlane planes[6], unsigned tmask,
                                              const V& v0, const V& v1, const V& v2,
                                              BfVertex* dst, size_t cap, uint32_t& clipped_cnt)
{
    tmask &= 0x3Fu;
    if (tmask == 0u)
    {
        if (cap < 3u) return 0u;
        psp_copy_psp1_to_bf(v0, dst[0]);
        psp_copy_psp1_to_bf(v1, dst[1]);
        psp_copy_psp1_to_bf(v2, dst[2]);
        return 3u;
    }

    unsigned p0 = 0u;
    while (((tmask >> p0) & 1u) == 0u) ++p0;
    const BfPlane& pl0 = planes[p0];
    const float d0 = pl0.x * v0.x + pl0.y * v0.y + pl0.z * v0.z + pl0.d;
    const float d1 = pl0.x * v1.x + pl0.y * v1.y + pl0.z * v1.z + pl0.d;
    const float d2 = pl0.x * v2.x + pl0.y * v2.y + pl0.z * v2.z + pl0.d;
    const unsigned o0 = d0 < 0.0f;
    const unsigned o1 = d1 < 0.0f;
    const unsigned o2 = d2 < 0.0f;
    if (o0 & o1 & o2) return 0u;

    const unsigned rest = tmask & ~(1u << p0);
    if (rest == 0u)
    {
        if (!(o0 | o1 | o2))
        {
            if (cap < 3u) return 0u;
            psp_copy_psp1_to_bf(v0, dst[0]);
            psp_copy_psp1_to_bf(v1, dst[1]);
            psp_copy_psp1_to_bf(v2, dst[2]);
            return 3u;
        }
        size_t ov = psp_clip_psp1_tri_single_known_d(&v0, &v1, &v2, d0, d1, d2, dst, cap);
        if (ov > 0u) ++clipped_cnt;
        return ov;
    }

    BfVertex buffers[2][12];
    int n = 0;
    if (!(o0 | o1 | o2))
    {
        psp_copy_psp1_to_bf(v0, buffers[0][0]);
        psp_copy_psp1_to_bf(v1, buffers[0][1]);
        psp_copy_psp1_to_bf(v2, buffers[0][2]);
        n = 3;
    }
    else
    {
        const V* sv[3] = { &v0, &v1, &v2 };
        const float td[3] = { d0, d1, d2 };
        int prev = 2;
        float pd = td[2];
        for (int cur = 0; cur < 3; ++cur)
        {
            float cd = td[cur];
            if ((pd < 0.0f) != (cd < 0.0f))
            {
                n = psp_append_poly_vert(buffers[0], n, psp_ordered_interp_psp1(*sv[prev], *sv[cur], pd, cd));
                if (n < 0) return 0u;
            }
            if (cd >= 0.0f)
            {
                BfVertex tmp;
                psp_copy_psp1_to_bf(*sv[cur], tmp);
                n = psp_append_poly_vert(buffers[0], n, tmp);
                if (n < 0) return 0u;
            }
            prev = cur;
            pd = cd;
        }
        if (n > 1 && psp_same_bf_pos(buffers[0][0], buffers[0][n - 1])) --n;
        if (n < 3) return 0u;
    }

    size_t ov = psp_clip_bf_poly_masked_tail(planes, rest, p0 + 1u, buffers, n, 0, dst, cap);
    if (ov > 0u) ++clipped_cnt;
    return ov;
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
inline size_t psp_clip_bf_tri_single_plane(const BfPlane& pl, const BfVertex tri[3], BfVertex* dst, size_t cap)
{
    const float px = pl.x, py = pl.y, pz = pl.z, pd_off = pl.d;
    const float td[3] = {
        px * tri[0].x + py * tri[0].y + pz * tri[0].z + pd_off,
        px * tri[1].x + py * tri[1].y + pz * tri[1].z + pd_off,
        px * tri[2].x + py * tri[2].y + pz * tri[2].z + pd_off
    };
    const unsigned o0 = td[0] < 0.0f;
    const unsigned o1 = td[1] < 0.0f;
    const unsigned o2 = td[2] < 0.0f;
    if (o0 & o1 & o2) return 0u;
    if (!(o0 | o1 | o2))
    {
        if (cap < 3u) return 0u;
        dst[0] = tri[0]; dst[1] = tri[1]; dst[2] = tri[2];
        return 3u;
    }
    BfVertex poly[12];
    int pn = 0;
    int prev = 2;
    float pd = td[2];
    for (int cur = 0; cur < 3; ++cur)
    {
        float cd = td[cur];
        if ((pd < 0.0f) != (cd < 0.0f))
        {
            pn = psp_append_poly_vert(poly, pn, psp_ordered_interp_bf(tri[prev], tri[cur], pd, cd));
            if (pn < 0) return 0u;
        }
        if (cd >= 0.0f)
        {
            pn = psp_append_poly_vert(poly, pn, tri[cur]);
            if (pn < 0) return 0u;
        }
        prev = cur;
        pd = cd;
    }
    if (pn > 1 && psp_same_bf_pos(poly[0], poly[pn - 1])) --pn;
    if (pn < 3) return 0u;
    return psp_emit_poly_fan(poly, pn, dst, cap);
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
inline size_t psp_clip_bf_tri_known_mask(const BfPlane planes[6], unsigned tmask,
                                         const BfVertex tri[3], BfVertex* dst, size_t cap,
                                         uint32_t& clipped_cnt)
{
    tmask &= 0x3Fu;
    if (tmask == 0u)
    {
        if (cap < 3u) return 0u;
        dst[0] = tri[0]; dst[1] = tri[1]; dst[2] = tri[2];
        return 3u;
    }
    if ((tmask & (tmask - 1u)) == 0u)
    {
        unsigned p0 = 0u;
        while (((tmask >> p0) & 1u) == 0u) ++p0;
        size_t ov = psp_clip_bf_tri_single_plane(planes[p0], tri, dst, cap);
        if (ov > 0u) ++clipped_cnt;
        return ov;
    }
    BfVertex buffers[2][12];
    buffers[0][0] = tri[0];
    buffers[0][1] = tri[1];
    buffers[0][2] = tri[2];
    size_t ov = psp_clip_bf_poly_masked_tail(planes, tmask, 0u, buffers, 3, 0, dst, cap);
    if (ov > 0u) ++clipped_cnt;
    return ov;
}

inline unsigned psp_bf_outcode_masked(const BfPlane planes[6], unsigned plane_mask, const BfVertex& v)
{
    unsigned r = 0u;
    const float vx = v.x, vy = v.y, vz = v.z;
    if ((plane_mask & 1u)  && (planes[0].x * vx + planes[0].y * vy + planes[0].z * vz + planes[0].d) < 0.0f) r |= 1u;
    if ((plane_mask & 4u)  && (planes[2].x * vx + planes[2].y * vy + planes[2].z * vz + planes[2].d) < 0.0f) r |= 4u;
    if ((plane_mask & 8u)  && (planes[3].x * vx + planes[3].y * vy + planes[3].z * vz + planes[3].d) < 0.0f) r |= 8u;
    if ((plane_mask & 16u) && (planes[4].x * vx + planes[4].y * vy + planes[4].z * vz + planes[4].d) < 0.0f) r |= 16u;
    if ((plane_mask & 32u) && (planes[5].x * vx + planes[5].y * vy + planes[5].z * vz + planes[5].d) < 0.0f) r |= 32u;
    if ((plane_mask & 2u)  && (planes[1].x * vx + planes[1].y * vy + planes[1].z * vz + planes[1].d) < 0.0f) r |= 2u;
    return r;
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
inline int psp_clip_bf_triangles_masked_multi_cold(const BfPlane planes[6], unsigned plane_mask,
                                                   const BfVertex* vertices, size_t count,
                                                   BfVertex* output, size_t capacity,
                                                   uint32_t& out_clipped)
{
    size_t used = 0u;
    for (size_t i = 0; i < count; i += 3u)
    {
        const BfVertex& v0 = vertices[i + 0u];
        const BfVertex& v1 = vertices[i + 1u];
        const BfVertex& v2 = vertices[i + 2u];
        const unsigned a = psp_bf_outcode_masked(planes, plane_mask, v0);
        const unsigned b = psp_bf_outcode_masked(planes, plane_mask, v1);
        const unsigned c = psp_bf_outcode_masked(planes, plane_mask, v2);
        if (a & b & c) continue;
        const unsigned tmask = a | b | c;
        if (!tmask)
        {
            if (capacity - used < 3u) return -1;
            output[used + 0u] = v0;
            output[used + 1u] = v1;
            output[used + 2u] = v2;
            used += 3u;
        }
        else
        {
            BfVertex buffers[2][12];
            int n = 3, side = 0;
            ++out_clipped;
            buffers[0][0] = v0;
            buffers[0][1] = v1;
            buffers[0][2] = v2;
            for (unsigned p = 0u; p < 6u && n >= 3; ++p)
            {
                if (!(tmask & (1u << p))) continue;
                n = psp_clip_bf_polygon_plane(planes[p], buffers[side], n, buffers[side ^ 1]);
                if (n < 0) return -1;
                side ^= 1;
            }
            if (n < 3) continue;
            if (n > 9 || capacity - used < (size_t)(n - 2) * 3u) return -1;
            used += psp_emit_poly_fan(buffers[side], n, output + used, capacity - used);
        }
    }
    return (int)used;
}

inline int psp_clip_bf_triangles_masked_inline(const BfPlane planes[6], unsigned plane_mask,
                                               const BfVertex* vertices, size_t count,
                                               BfVertex* output, size_t capacity,
                                               uint32_t& out_clipped)
{
    out_clipped = 0u;
    plane_mask &= 0x3Fu;
    if (plane_mask == 0u)
    {
        if (capacity < count) return -1;
        memcpy(output, vertices, count * sizeof(BfVertex));
        return (int)count;
    }
    if ((plane_mask & (plane_mask - 1u)) == 0u)
    {
        unsigned pi = 0u;
        while (((plane_mask >> pi) & 1u) == 0u) ++pi;
        const BfPlane& pl = planes[pi];
        const float px = pl.x, py = pl.y, pz = pl.z, pd = pl.d;
        size_t used = 0u;
        for (size_t i = 0; i < count; i += 3u)
        {
            const BfVertex& v0 = vertices[i + 0u];
            const BfVertex& v1 = vertices[i + 1u];
            const BfVertex& v2 = vertices[i + 2u];
            const float d0 = px * v0.x + py * v0.y + pz * v0.z + pd;
            const float d1 = px * v1.x + py * v1.y + pz * v1.z + pd;
            const float d2 = px * v2.x + py * v2.y + pz * v2.z + pd;
            const unsigned o0 = d0 < 0.0f;
            const unsigned o1 = d1 < 0.0f;
            const unsigned o2 = d2 < 0.0f;
            if (o0 & o1 & o2) continue;
            if (!(o0 | o1 | o2))
            {
                if (capacity - used < 3u) return -1;
                output[used + 0u] = v0;
                output[used + 1u] = v1;
                output[used + 2u] = v2;
                used += 3u;
            }
            else
            {
                // Clipping a single triangle against 1 plane yields at most 4 unique vertices (1 or 2 triangles).
                BfVertex poly[6];
                int pn = 0;
                if (o2 != o0) pn = psp_append_poly_vert(poly, pn, psp_ordered_interp_bf(v2, v0, d2, d0));
                if (!o0)      pn = psp_append_poly_vert(poly, pn, v0);
                if (o0 != o1) pn = psp_append_poly_vert(poly, pn, psp_ordered_interp_bf(v0, v1, d0, d1));
                if (!o1)      pn = psp_append_poly_vert(poly, pn, v1);
                if (o1 != o2) pn = psp_append_poly_vert(poly, pn, psp_ordered_interp_bf(v1, v2, d1, d2));
                if (!o2)      pn = psp_append_poly_vert(poly, pn, v2);
                ++out_clipped;
                if (pn > 1 && psp_same_bf_pos(poly[0], poly[pn - 1])) --pn;
                if (pn == 3)
                {
                    if (capacity - used < 3u) return -1;
                    output[used + 0u] = poly[0];
                    output[used + 1u] = poly[1];
                    output[used + 2u] = poly[2];
                    used += 3u;
                }
                else if (pn == 4)
                {
                    if (capacity - used < 6u) return -1;
                    // Match psp_emit_poly_fan descending k order: (0,2,3) then (0,1,2).
                    output[used + 0u] = poly[0];
                    output[used + 1u] = poly[2];
                    output[used + 2u] = poly[3];
                    output[used + 3u] = poly[0];
                    output[used + 4u] = poly[1];
                    output[used + 5u] = poly[2];
                    used += 6u;
                }
            }
        }
        return (int)used;
    }

    return psp_clip_bf_triangles_masked_multi_cold(planes, plane_mask, vertices, count, output, capacity, out_clipped);
}

#endif
