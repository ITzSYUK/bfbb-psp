#ifndef BFBB_PSP_SKIN_COMPACT_H
#define BFBB_PSP_SKIN_COMPACT_H

#include "psp_static_geometry.h"
#include <math.h>
#include <stdint.h>
#include <string.h>

// PSP GE hardware vertex layout for:
//   GU_WEIGHT_8BIT | GU_WEIGHTS(nb) | GU_TEXTURE_16BIT | GU_COLOR_8888 | GU_VERTEX_16BIT
// Strict PSP GE component alignment rules:
//   weights: nb * uint8_t at offset 0 (align 1)
//   uv:      2 * uint16_t at align2(nb) (align 2, unsigned / 32768.0f)
//   color:   1 * uint32_t at align4(uv_off + 4) (align 4)
//   pos:     3 * int16_t  at col_off + 4 (align 2, signed / 32768.0f)
//   stride:  align4(pos_off + 6) == pos_off + 8
// Yields 20 B for nb=1..4 and 24 B for nb=5..8 (vs 28..56 B with 32-bit floats).
static inline uint32_t psp_skin_compact_uv_off(uint32_t nb)
{
    return (nb + 1u) & ~1u;
}

static inline uint32_t psp_skin_compact_col_off(uint32_t nb)
{
    return (psp_skin_compact_uv_off(nb) + 4u + 3u) & ~3u;
}

static inline uint32_t psp_skin_compact_pos_off(uint32_t nb)
{
    return psp_skin_compact_col_off(nb) + 4u;
}

static inline uint32_t psp_skin_compact_stride(uint32_t nb)
{
    return psp_skin_compact_pos_off(nb) + 8u;
}

// PSP GE hardware vertex layout for:
//   GU_WEIGHT_8BIT | GU_WEIGHTS(nb) | GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF
// Strict PSP GE component alignment rules:
//   weights: nb * uint8_t at offset 0 (align 1)
//   uv/col/pos (BfVertex, 24 B): at align4(nb) (align 4)
// Yields 28 B for nb=1..4 and 32 B for nb=5..8 (vs 28..56 B with GU_WEIGHT_32BITF),
// cutting GE skin DDR traffic up to 42.9% with zero bone-matrix quantization or UV state flushes.
static inline uint32_t psp_skin_w8_tail_off(uint32_t nb)
{
    return (nb + 3u) & ~3u;
}

static inline uint32_t psp_skin_w8_stride(uint32_t nb)
{
    return psp_skin_w8_tail_off(nb) + 24u;
}

// Quantize nb normalized float weights (sum ~= 1.0f) into PSP GU_WEIGHT_8BIT
// unsigned fixed-point bytes (128 == 1.0f), guaranteeing exact sum == 128.
static inline void psp_skin_quantize_weights_u8(const float* wf, uint32_t nb, uint8_t* out_u8)
{
    if (!out_u8 || nb == 0u) return;
    if (nb > 8u) nb = 8u;
    float total = 0.0f;
    for (uint32_t i = 0u; i < nb; ++i)
    {
        float w = (wf && wf[i] > 0.0f) ? wf[i] : 0.0f;
        total += w;
    }
    if (total <= 1e-6f)
    {
        out_u8[0] = 128u;
        for (uint32_t i = 1u; i < nb; ++i) out_u8[i] = 0u;
        return;
    }
    const float scale = 128.0f / total;
    int q[8];
    float frac[8];
    int sum = 0;
    for (uint32_t i = 0u; i < nb; ++i)
    {
        float w = (wf && wf[i] > 0.0f) ? wf[i] * scale : 0.0f;
        int qi = (int)(w + 0.5f);
        if (qi < 0) qi = 0;
        if (qi > 128) qi = 128;
        q[i] = qi;
        frac[i] = w - (float)qi;
        sum += qi;
    }
    // Distribute any rounding discrepancy (+/- 1..nb) using largest residual error.
    while (sum < 128)
    {
        uint32_t best = 0u;
        float best_r = -1e9f;
        for (uint32_t i = 0u; i < nb; ++i)
        {
            if (q[i] < 128 && frac[i] > best_r)
            {
                best_r = frac[i];
                best = i;
            }
        }
        q[best] += 1;
        frac[best] -= 1.0f;
        sum += 1;
    }
    while (sum > 128)
    {
        uint32_t best = 0u;
        float best_r = 1e9f;
        for (uint32_t i = 0u; i < nb; ++i)
        {
            if (q[i] > 0 && frac[i] < best_r)
            {
                best_r = frac[i];
                best = i;
            }
        }
        q[best] -= 1;
        frac[best] += 1.0f;
        sum -= 1;
    }
    for (uint32_t i = 0u; i < nb; ++i)
    {
        out_u8[i] = (uint8_t)q[i];
    }
}

// Compute safe power-of-2 position & UV quantization parameters for a skinned model.
// Returns false if any vertex coordinate is non-finite or exceeds safe 16-bit ranges.
static inline bool psp_skin_compute_quant(const float* pos_xyz, uint32_t pos_stride_floats,
                                          const float* uv_xy, uint32_t uv_stride_floats,
                                          uint32_t num_verts, PspGuQuant16& out_q)
{
    if (!pos_xyz || num_verts == 0u) return false;
    float minx = 1e30f, miny = 1e30f, minz = 1e30f;
    float maxx = -1e30f, maxy = -1e30f, maxz = -1e30f;
    float minu = uv_xy ? 1e30f : 0.0f;
    float minv = uv_xy ? 1e30f : 0.0f;
    float maxu = uv_xy ? -1e30f : 0.0f;
    float maxv = uv_xy ? -1e30f : 0.0f;

    for (uint32_t i = 0u; i < num_verts; ++i)
    {
        const float* p = pos_xyz + (size_t)i * pos_stride_floats;
        const float x = p[0], y = p[1], z = p[2];
        if (!psp_gu_finite_f(x) || !psp_gu_finite_f(y) || !psp_gu_finite_f(z)) return false;
        if (x < minx) minx = x;
        if (x > maxx) maxx = x;
        if (y < miny) miny = y;
        if (y > maxy) maxy = y;
        if (z < minz) minz = z;
        if (z > maxz) maxz = z;
        if (uv_xy)
        {
            const float* t = uv_xy + (size_t)i * uv_stride_floats;
            const float u = t[0], v = t[1];
            if (!psp_gu_finite_f(u) || !psp_gu_finite_f(v)) return false;
            if (u < minu) minu = u;
            if (u > maxu) maxu = u;
            if (v < minv) minv = v;
            if (v > maxv) maxv = v;
        }
    }

    const float ox = floorf(0.5f * (minx + maxx) + 0.5f);
    const float oy = floorf(0.5f * (miny + maxy) + 0.5f);
    const float oz = floorf(0.5f * (minz + maxz) + 0.5f);
    float half_span = 0.0f;
    const float dx0 = fabsf(minx - ox), dx1 = fabsf(maxx - ox);
    const float dy0 = fabsf(miny - oy), dy1 = fabsf(maxy - oy);
    const float dz0 = fabsf(minz - oz), dz1 = fabsf(maxz - oz);
    if (dx0 > half_span) half_span = dx0;
    if (dx1 > half_span) half_span = dx1;
    if (dy0 > half_span) half_span = dy0;
    if (dy1 > half_span) half_span = dy1;
    if (dz0 > half_span) half_span = dz0;
    if (dz1 > half_span) half_span = dz1;

    float pos_scale = 0.5f;
    while (half_span > pos_scale * (32767.0f / 32768.0f))
    {
        pos_scale *= 2.0f;
        if (pos_scale > 1024.0f) return false;
    }

    const float u_off = uv_xy ? floorf(minu) : 0.0f;
    const float v_off = uv_xy ? floorf(minv) : 0.0f;
    float uv_span = 0.0f;
    if (uv_xy)
    {
        const float su = maxu - u_off;
        const float sv = maxv - v_off;
        uv_span = su > sv ? su : sv;
    }
    float uv_scale = 1.0f;
    while (uv_span > uv_scale * (65535.0f / 32768.0f))
    {
        uv_scale *= 2.0f;
        if (uv_scale > 128.0f) return false;
    }

    out_q.ox = ox;
    out_q.oy = oy;
    out_q.oz = oz;
    out_q.pos_scale = pos_scale;
    out_q.u_off = u_off;
    out_q.v_off = v_off;
    out_q.uv_scale = uv_scale;
    out_q.flags = 0u;
    return true;
}

static inline int16_t psp_skin_quant_s16(float val, float origin, float inv_step)
{
    float s = (val - origin) * inv_step;
    int q = (int)(s >= 0.0f ? (s + 0.5f) : (s - 0.5f));
    if (q < -32768) q = -32768;
    else if (q > 32767) q = 32767;
    return (int16_t)q;
}

static inline uint16_t psp_skin_quant_u16(float val, float origin, float inv_step)
{
    float s = (val - origin) * inv_step;
    int q = (int)(s + 0.5f);
    if (q < 0) q = 0;
    else if (q > 65535) q = 65535;
    return (uint16_t)q;
}

static inline void psp_skin_pack_compact_vert(uint8_t* dst, uint32_t nb, const float* wf,
                                              float u, float v, uint32_t color,
                                              float x, float y, float z,
                                              const PspGuQuant16& q)
{
    const uint32_t stride = psp_skin_compact_stride(nb);
    memset(dst, 0, stride);
    psp_skin_quantize_weights_u8(wf, nb, dst);
    const float uv_inv = 32768.0f / q.uv_scale;
    const float pos_inv = 32768.0f / q.pos_scale;
    uint16_t* uvp = (uint16_t*)(dst + psp_skin_compact_uv_off(nb));
    uvp[0] = psp_skin_quant_u16(u, q.u_off, uv_inv);
    uvp[1] = psp_skin_quant_u16(v, q.v_off, uv_inv);
    uint32_t* colp = (uint32_t*)(dst + psp_skin_compact_col_off(nb));
    *colp = color;
    int16_t* posp = (int16_t*)(dst + psp_skin_compact_pos_off(nb));
    posp[0] = psp_skin_quant_s16(x, q.ox, pos_inv);
    posp[1] = psp_skin_quant_s16(y, q.oy, pos_inv);
    posp[2] = psp_skin_quant_s16(z, q.oz, pos_inv);
    posp[3] = 0;
}

// Compute bone_mat_quant = bone_mat * Translate(ox, oy, oz) * Scale(pos_scale)
// so GE skinning on quantized GU_VERTEX_16BIT positions produces identical local coordinates
// to float vertices without mutating cached s_bone_mats.
template <typename Mat4>
static inline void psp_skin_quantize_bone_mat(const Mat4& bm, const PspGuQuant16& q, Mat4& out)
{
    const float ps = q.pos_scale;
    out.x.x = bm.x.x * ps; out.x.y = bm.x.y * ps; out.x.z = bm.x.z * ps; out.x.w = 0.0f;
    out.y.x = bm.y.x * ps; out.y.y = bm.y.y * ps; out.y.z = bm.y.z * ps; out.y.w = 0.0f;
    out.z.x = bm.z.x * ps; out.z.y = bm.z.y * ps; out.z.z = bm.z.z * ps; out.z.w = 0.0f;
    out.w.x = bm.w.x + bm.x.x * q.ox + bm.y.x * q.oy + bm.z.x * q.oz;
    out.w.y = bm.w.y + bm.x.y * q.ox + bm.y.y * q.oy + bm.z.y * q.oz;
    out.w.z = bm.w.z + bm.x.z * q.ox + bm.y.z * q.oy + bm.z.z * q.oz;
    out.w.w = 1.0f;
}

#endif
