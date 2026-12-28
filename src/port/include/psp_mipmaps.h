#ifndef BFBB_PSP_MIPMAPS_H
#define BFBB_PSP_MIPMAPS_H

#include "psp_wood_mips.h"
#include <stdint.h>
#include <string.h>

enum { PSP_MIP_MAX_LEVELS = 3 }; // level 0 + up to 2 swizzled mip levels (16x8 min block)

// Distance-based PSP GE mipmap LOD parameters (GU_TEXTURE_SLOPE):
//   level(Z) = 1.0 + log2(slope) + log2(Z) + bias
// With slope=1.0, bias=-4.5:
//   0..11.31m  -> 100% sharp mip 0 (camera-angle & clip-independent around SpongeBob & near signs)
//   11.31..22.63m -> smooth trilinear fade mip 0 -> mip 1
//   22.63..45.25m -> smooth trilinear fade mip 1 -> mip 2
#define PSP_MIP_TEX_SLOPE  1.0f
#define PSP_MIP_SLOPE_BIAS (-4.5f)

enum PspMipmapMode
{
    PSP_MIP_TRILINEAR = 0,
    PSP_MIP_BILINEAR = 1,
    PSP_MIP_OFF = 2
};

inline PspMipmapMode psp_sanitize_mipmap_mode(int mode)
{
    if (mode == PSP_MIP_BILINEAR) return PSP_MIP_BILINEAR;
    if (mode == PSP_MIP_OFF) return PSP_MIP_OFF;
    return PSP_MIP_TRILINEAR;
}

inline const char* psp_mipmap_mode_name(int mode)
{
    switch (psp_sanitize_mipmap_mode(mode))
    {
    case PSP_MIP_BILINEAR: return "bilinear";
    case PSP_MIP_OFF: return "off";
    default: return "trilinear";
    }
}

inline bool psp_mip_is_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

inline char psp_mip_ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

inline bool psp_mip_token_eq(const char* begin, const char* end, const char* lit)
{
    while (begin < end && *lit)
    {
        if (psp_mip_ascii_lower(*begin++) != *lit++) return false;
    }
    return begin == end && *lit == '\0';
}

inline PspMipmapMode psp_parse_mipmap_mode(const char* text)
{
    if (!text) return PSP_MIP_TRILINEAR;
    while (*text && psp_mip_is_ws(*text)) ++text;
    const char* end = text;
    while (*end && !psp_mip_is_ws(*end)) ++end;
    const char* tail = end;
    while (*tail && psp_mip_is_ws(*tail)) ++tail;
    if (*tail != '\0') return PSP_MIP_TRILINEAR;
    if (psp_mip_token_eq(text, end, "bilinear")) return PSP_MIP_BILINEAR;
    if (psp_mip_token_eq(text, end, "off")) return PSP_MIP_OFF;
    return PSP_MIP_TRILINEAR;
}

inline int psp_mipmap_effective_max_mip(int mode, uint32_t raster_mip_count)
{
    if (psp_sanitize_mipmap_mode(mode) == PSP_MIP_OFF) return 0;
    return (raster_mip_count >= 2u && raster_mip_count <= 4u) ? (int)(raster_mip_count - 1u) : 0;
}

inline int psp_mipmap_min_filter(int mode, int max_mip,
                                 int linear_val, int mip_nearest_val, int mip_linear_val)
{
    if (max_mip <= 0) return linear_val;
    const PspMipmapMode sanitized = psp_sanitize_mipmap_mode(mode);
    if (sanitized == PSP_MIP_OFF) return linear_val;
    if (sanitized == PSP_MIP_BILINEAR) return mip_nearest_val;
    return mip_linear_val;
}

inline uint32_t psp_mipmap_vram_bytes(uint32_t width, uint32_t height,
                                      uint32_t raster_mip_count, bool is_t8,
                                      uint32_t total_pixel_bytes)
{
    // Legacy helper (returns level-0 bytes for T8 mipped textures).
    return (is_t8 && raster_mip_count >= 2u && raster_mip_count <= 4u)
        ? (width * height)
        : total_pixel_bytes;
}

// Compute level-0 byte size for T4 (gu_psm==4) or T8 (gu_psm==5) or unmipped formats.
inline uint32_t psp_mipmap_level0_bytes(uint32_t width, uint32_t height,
                                        uint32_t raster_mip_count, uint32_t gu_psm,
                                        uint32_t total_pixel_bytes)
{
    if (raster_mip_count >= 2u && raster_mip_count <= 4u)
    {
        if (gu_psm == 5u) return width * height;
        if (gu_psm == 4u) return (width * height) >> 1;
    }
    return total_pixel_bytes;
}

// Compute expected total bytes for a T4 swizzled mip chain of `mip_count` levels.
// PSP T4 swizzle tiles are 16 bytes x 8 rows == 32 pixels x 8 pixels.
inline uint32_t psp_t4_mip_chain_bytes(uint32_t width, uint32_t height, uint32_t mip_count)
{
    if (width == 0u || (width & (width - 1u)) != 0u) return 0u;
    if (height == 0u || (height & (height - 1u)) != 0u) return 0u;
    if (mip_count < 1u || mip_count > 4u) return 0u;
    uint32_t w = width, h = height;
    uint32_t total = 0u;
    for (uint32_t lvl = 0; lvl < mip_count; ++lvl)
    {
        if (w < 32u || h < 8u) return 0u;
        total += (w * h) >> 1;
        w >>= 1;
        h >>= 1;
    }
    return total;
}

// Compute full swizzled mip chain bytes (TBP0+1+2) to upload into EDRAM VRAM when mipmaps are enabled.
inline uint32_t psp_mipmap_vram_chain_bytes(uint32_t width, uint32_t height,
                                            uint32_t raster_mip_count, int max_mip,
                                            uint32_t gu_psm, uint32_t total_pixel_bytes)
{
    if (max_mip <= 0)
        return psp_mipmap_level0_bytes(width, height, raster_mip_count, gu_psm, total_pixel_bytes);
    if (raster_mip_count >= 2u && raster_mip_count <= 4u)
    {
        uint32_t levels = (uint32_t)max_mip + 1u;
        if (levels > raster_mip_count) levels = raster_mip_count;
        if (gu_psm == 4u)
        {
            uint32_t cb = psp_t4_mip_chain_bytes(width, height, levels);
            if (cb > 0u && cb <= total_pixel_bytes) return cb;
        }
        else if (gu_psm == 5u)
        {
            uint32_t w = width, h = height, cb = 0u;
            bool ok = (width != 0u && (width & (width - 1u)) == 0u &&
                       height != 0u && (height & (height - 1u)) == 0u);
            for (uint32_t lvl = 0u; ok && lvl < levels; ++lvl)
            {
                if (w < 16u || h < 8u) { ok = false; break; }
                cb += w * h;
                w >>= 1; h >>= 1;
            }
            if (ok && cb > 0u && cb <= total_pixel_bytes) return cb;
        }
    }
    return psp_mipmap_level0_bytes(width, height, raster_mip_count, gu_psm, total_pixel_bytes);
}

struct PspMipColorCache
{
    uint16_t epoch[4096];
    uint8_t idx[4096];
    uint16_t cur_epoch;
};

inline bool psp_mip_is_pow2(uint32_t v)
{
    return v != 0u && (v & (v - 1u)) == 0u;
}

inline char psp_mip_tolower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

inline bool psp_mip_contains_ci(const char* hay, const char* needle)
{
    if (!hay || !needle || !needle[0]) return false;
    for (size_t i = 0; i < 32u && hay[i] != '\0'; ++i)
    {
        size_t j = 0;
        while (needle[j] != '\0' && (i + j) < 32u && hay[i + j] != '\0' &&
               psp_mip_tolower(hay[i + j]) == needle[j])
        {
            ++j;
        }
        if (needle[j] == '\0') return true;
    }
    return false;
}

inline bool psp_mip_starts_ci(const char* hay, const char* prefix)
{
    if (!hay || !prefix) return false;
    for (size_t j = 0; prefix[j] != '\0'; ++j)
    {
        if (j >= 32u || hay[j] == '\0') return false;
        if (psp_mip_tolower(hay[j]) != prefix[j]) return false;
    }
    return true;
}

// Keep UI, HUD, fonts, menus, skyboxes, shadows, and FX sprites razor-sharp at level 0.
inline bool psp_mipmap_excluded_name(const char* name)
{
    if (!name || !name[0]) return false;
    if (psp_wood_mip_texture(name)) return false;

    static const char* const kPrefixes[] = {
        "ui_", "fx_", "par_", "map_", "pt_", "mnu", "hud"
    };
    for (size_t i = 0; i < sizeof(kPrefixes) / sizeof(kPrefixes[0]); ++i)
    {
        if (psp_mip_starts_ci(name, kPrefixes[i])) return true;
    }

    static const char* const kSubstrings[] = {
        "font", "menu", "sky", "shadow", "glow", "flare", "spark",
        "smoke", "bubble", "splash", "icon", "button", "cursor",
        "logo", "title", "copy", "legal", "load", "pause",
        "textbox", "talk", "crosshair", "reticle", "vignette",
        "fade", "lens", "particle", "edgetrans"
    };
    for (size_t i = 0; i < sizeof(kSubstrings) / sizeof(kSubstrings[0]); ++i)
    {
        if (psp_mip_contains_ci(name, kSubstrings[i])) return true;
    }
    return false;
}

// Compute expected total bytes for a T8 swizzled mip chain of `mip_count` levels.
// Returns 0 if dimensions/count are invalid for PSP 16x8 T8 swizzling.
inline uint32_t psp_t8_mip_chain_bytes(uint32_t width, uint32_t height, uint32_t mip_count)
{
    if (!psp_mip_is_pow2(width) || !psp_mip_is_pow2(height)) return 0u;
    if (mip_count < 1u || mip_count > 4u) return 0u;
    uint32_t w = width, h = height;
    uint32_t total = 0u;
    for (uint32_t lvl = 0; lvl < mip_count; ++lvl)
    {
        if (w < 16u || h < 8u) return 0u;
        total += w * h;
        w >>= 1;
        h >>= 1;
    }
    return total;
}

// Plan load-time swizzled T8 mipmap generation for 3D textures.
// Requires power-of-two dimensions with at least one axis >= 64 and both >= 32,
// generating up to 2 extra levels while each level stays >= 16x8 (PSP T8 swizzle block).
inline bool psp_t8_mip_plan(uint32_t width, uint32_t height,
                            uint32_t& out_mip_count, uint32_t& out_extra_bytes)
{
    out_mip_count = 1u;
    out_extra_bytes = 0u;
    if (!psp_mip_is_pow2(width) || !psp_mip_is_pow2(height)) return false;
    if (width < 32u || height < 32u) return false;
    if (width < 64u && height < 64u) return false;
    if (width > 512u || height > 512u) return false;

    uint32_t w = width, h = height;
    uint32_t count = 1u;
    uint32_t extra = 0u;
    while (count < PSP_MIP_MAX_LEVELS && (w >> 1) >= 16u && (h >> 1) >= 8u)
    {
        w >>= 1;
        h >>= 1;
        extra += w * h;
        ++count;
    }
    if (count < 2u) return false;
    out_mip_count = count;
    out_extra_bytes = extra;
    return true;
}

inline uint8_t psp_mip_nearest_palette(int red, int green, int blue,
                                       const uint8_t* pr, const uint8_t* pg,
                                       const uint8_t* pb, const uint8_t* pidx,
                                       uint32_t pcnt, uint8_t fallback)
{
    uint8_t best = fallback;
    int best_err = 3 * 256 * 256;
    for (uint32_t i = 0; i < pcnt; ++i)
    {
        const int dr = red - (int)pr[i];
        const int dg = green - (int)pg[i];
        const int db = blue - (int)pb[i];
        const int err = dr * dr + dg * dg + db * db;
        if (err < best_err)
        {
            best_err = err;
            best = pidx[i];
            if (err == 0) break;
        }
    }
    return best;
}

// Fast load-time mipmap builder for opaque swizzled T8 textures sharing a 256-entry RGBA8888 CLUT.
// Uses a flat 2x2 fast path plus an epoch-tagged 12-bit RGB444 lookup cache (~80x faster than O(256)/texel).
inline void psp_build_t8_swizzled_mips(uint8_t* pixels, uint32_t width, uint32_t height,
                                       uint32_t mip_count, const uint8_t* palette,
                                       PspMipColorCache* cache)
{
    if (!pixels || !palette || mip_count < 2u || mip_count > 4u) return;

    // Compact opaque palette entries once per texture.
    uint8_t pr[256], pg[256], pb[256], pidx[256];
    uint32_t pcnt = 0u;
    for (uint32_t i = 0; i < 256u; ++i)
    {
        const uint8_t* e = palette + 4u * i;
        if (e[3] < 252u) continue;
        pr[pcnt] = e[0];
        pg[pcnt] = e[1];
        pb[pcnt] = e[2];
        pidx[pcnt] = (uint8_t)i;
        ++pcnt;
    }
    if (pcnt == 0u) return;

    uint16_t cur_epoch = 0u;
    if (cache)
    {
        ++cache->cur_epoch;
        if (cache->cur_epoch == 0u)
        {
            memset(cache->epoch, 0, sizeof(cache->epoch));
            cache->cur_epoch = 1u;
        }
        cur_epoch = cache->cur_epoch;
    }

    uint32_t src_w = width;
    uint32_t src_h = height;
    uint8_t* src = pixels;
    for (uint32_t lvl = 1u; lvl < mip_count; ++lvl)
    {
        const uint32_t dst_w = src_w >> 1;
        const uint32_t dst_h = src_h >> 1;
        if (dst_w < 16u || dst_h < 8u) break;
        uint8_t* dst = src + src_w * src_h;

        for (uint32_t y = 0; y < dst_h; ++y)
        {
            const uint32_t sy = y << 1;
            const uint32_t src_row_base = (sy & ~7u) * src_w + (sy & 7u) * 16u;
            const uint32_t dst_row_base = (y & ~7u) * dst_w + (y & 7u) * 16u;
            for (uint32_t x = 0; x < dst_w; ++x)
            {
                const uint32_t sx = x << 1;
                const uint32_t off = src_row_base + (sx & ~15u) * 8u + (sx & 15u);
                const uint8_t i0 = src[off];
                const uint8_t i1 = src[off + 1u];
                const uint8_t i2 = src[off + 16u];
                const uint8_t i3 = src[off + 17u];

                uint8_t best;
                if (i0 == i1 && i0 == i2 && i0 == i3)
                {
                    best = i0;
                }
                else
                {
                    const uint8_t* a = palette + 4u * i0;
                    const uint8_t* b = palette + 4u * i1;
                    const uint8_t* c = palette + 4u * i2;
                    const uint8_t* d = palette + 4u * i3;
                    const int red   = ((int)a[0] + (int)b[0] + (int)c[0] + (int)d[0] + 2) >> 2;
                    const int green = ((int)a[1] + (int)b[1] + (int)c[1] + (int)d[1] + 2) >> 2;
                    const int blue  = ((int)a[2] + (int)b[2] + (int)c[2] + (int)d[2] + 2) >> 2;

                    if (cache)
                    {
                        const uint32_t key = (((uint32_t)red >> 4) << 8) |
                                             (((uint32_t)green >> 4) << 4) |
                                             ((uint32_t)blue >> 4);
                        if (cache->epoch[key] == cur_epoch)
                        {
                            best = cache->idx[key];
                        }
                        else
                        {
                            const int cr = (red & ~15) + 8;
                            const int cg = (green & ~15) + 8;
                            const int cb = (blue & ~15) + 8;
                            best = psp_mip_nearest_palette(cr, cg, cb, pr, pg, pb, pidx, pcnt, i0);
                            cache->idx[key] = best;
                            cache->epoch[key] = cur_epoch;
                        }
                    }
                    else
                    {
                        best = psp_mip_nearest_palette(red, green, blue, pr, pg, pb, pidx, pcnt, i0);
                    }
                }
                dst[dst_row_base + (x & ~15u) * 8u + (x & 15u)] = best;
            }
        }
        src = dst;
        src_w = dst_w;
        src_h = dst_h;
    }
}

inline uint8_t psp_mip_nearest_palette_rgba(int red, int green, int blue, int alpha,
                                            const uint8_t* pr, const uint8_t* pg,
                                            const uint8_t* pb, const uint8_t* pa,
                                            const uint8_t* pidx, uint32_t pcnt,
                                            uint8_t fallback)
{
    uint8_t best = fallback;
    int best_err = 0x7FFFFFFF;
    for (uint32_t i = 0; i < pcnt; ++i)
    {
        const int dr = red - (int)pr[i];
        const int dg = green - (int)pg[i];
        const int db = blue - (int)pb[i];
        const int da = alpha - (int)pa[i];
        const int err = 2 * dr * dr + 4 * dg * dg + 3 * db * db + 12 * da * da;
        if (err < best_err)
        {
            best_err = err;
            best = pidx[i];
            if (err == 0) break;
        }
    }
    return best;
}

// Fast load-time premultiplied-alpha mipmap builder for swizzled T8 textures with alpha.
// Averages RGB weighted by alpha (zero dark fringe from transparent black texels) and
// matches the 256-entry CLUT in weighted RGBA space via an epoch-tagged 12-bit RGB333A3 cache.
inline void psp_build_t8_swizzled_alpha_mips(uint8_t* pixels, uint32_t width, uint32_t height,
                                             uint32_t mip_count, const uint8_t* palette,
                                             PspMipColorCache* cache)
{
    if (!pixels || !palette || mip_count < 2u || mip_count > 4u) return;

    uint8_t pr[256], pg[256], pb[256], pa[256], pidx[256];
    uint32_t pcnt = 0u;
    uint8_t fallback_trans = 0u;
    bool has_trans = false;
    for (uint32_t i = 0; i < 256u; ++i)
    {
        const uint8_t* e = palette + 4u * i;
        const uint8_t r = e[0];
        const uint8_t g = e[1];
        const uint8_t b = e[2];
        const uint8_t a = e[3];
        if (!has_trans && a == 0u)
        {
            fallback_trans = (uint8_t)i;
            has_trans = true;
        }
        bool dup = false;
        for (uint32_t j = 0; j < pcnt; ++j)
        {
            if (pr[j] == r && pg[j] == g && pb[j] == b && pa[j] == a)
            {
                dup = true;
                break;
            }
        }
        if (!dup)
        {
            pr[pcnt] = r;
            pg[pcnt] = g;
            pb[pcnt] = b;
            pa[pcnt] = a;
            pidx[pcnt] = (uint8_t)i;
            ++pcnt;
        }
    }
    if (pcnt == 0u) return;

    static const uint8_t kQ3[8] = { 0u, 36u, 73u, 109u, 146u, 182u, 219u, 255u };

    uint16_t cur_epoch = 0u;
    if (cache)
    {
        ++cache->cur_epoch;
        if (cache->cur_epoch == 0u)
        {
            memset(cache->epoch, 0, sizeof(cache->epoch));
            cache->cur_epoch = 1u;
        }
        cur_epoch = cache->cur_epoch;
    }

    uint32_t src_w = width;
    uint32_t src_h = height;
    uint8_t* src = pixels;
    for (uint32_t lvl = 1u; lvl < mip_count; ++lvl)
    {
        const uint32_t dst_w = src_w >> 1;
        const uint32_t dst_h = src_h >> 1;
        if (dst_w < 16u || dst_h < 8u) break;
        uint8_t* dst = src + src_w * src_h;

        for (uint32_t y = 0; y < dst_h; ++y)
        {
            const uint32_t sy = y << 1;
            const uint32_t src_row_base = (sy & ~7u) * src_w + (sy & 7u) * 16u;
            const uint32_t dst_row_base = (y & ~7u) * dst_w + (y & 7u) * 16u;
            for (uint32_t x = 0; x < dst_w; ++x)
            {
                const uint32_t sx = x << 1;
                const uint32_t off = src_row_base + (sx & ~15u) * 8u + (sx & 15u);
                const uint8_t i0 = src[off];
                const uint8_t i1 = src[off + 1u];
                const uint8_t i2 = src[off + 16u];
                const uint8_t i3 = src[off + 17u];

                uint8_t best;
                if (i0 == i1 && i0 == i2 && i0 == i3)
                {
                    best = i0;
                }
                else
                {
                    const uint8_t* a = palette + 4u * i0;
                    const uint8_t* b = palette + 4u * i1;
                    const uint8_t* c = palette + 4u * i2;
                    const uint8_t* d = palette + 4u * i3;
                    const int a0 = (int)a[3];
                    const int a1 = (int)b[3];
                    const int a2 = (int)c[3];
                    const int a3 = (int)d[3];
                    const int sum_a = a0 + a1 + a2 + a3;
                    if (sum_a == 0)
                    {
                        best = (a0 == 0) ? i0 : fallback_trans;
                    }
                    else
                    {
                        const int alpha = (sum_a + 2) >> 2;
                        const int half_a = sum_a >> 1;
                        const int red = ((int)a[0] * a0 + (int)b[0] * a1 +
                                         (int)c[0] * a2 + (int)d[0] * a3 + half_a) / sum_a;
                        const int green = ((int)a[1] * a0 + (int)b[1] * a1 +
                                           (int)c[1] * a2 + (int)d[1] * a3 + half_a) / sum_a;
                        const int blue = ((int)a[2] * a0 + (int)b[2] * a1 +
                                          (int)c[2] * a2 + (int)d[2] * a3 + half_a) / sum_a;

                        if (cache)
                        {
                            const uint32_t qr = (uint32_t)((red * 7 + 128) >> 8);
                            const uint32_t qg = (uint32_t)((green * 7 + 128) >> 8);
                            const uint32_t qb = (uint32_t)((blue * 7 + 128) >> 8);
                            const uint32_t qa = (uint32_t)((alpha * 7 + 128) >> 8);
                            const uint32_t key = (qr << 9) | (qg << 6) | (qb << 3) | qa;
                            if (cache->epoch[key] == cur_epoch)
                            {
                                best = cache->idx[key];
                            }
                            else
                            {
                                best = psp_mip_nearest_palette_rgba(
                                    (int)kQ3[qr], (int)kQ3[qg], (int)kQ3[qb], (int)kQ3[qa],
                                    pr, pg, pb, pa, pidx, pcnt, i0);
                                cache->idx[key] = best;
                                cache->epoch[key] = cur_epoch;
                            }
                        }
                        else
                        {
                            best = psp_mip_nearest_palette_rgba(
                                red, green, blue, alpha,
                                pr, pg, pb, pa, pidx, pcnt, i0);
                        }
                    }
                }
                dst[dst_row_base + (x & ~15u) * 8u + (x & 15u)] = best;
            }
        }
        src = dst;
        src_w = dst_w;
        src_h = dst_h;
    }
}

#endif
