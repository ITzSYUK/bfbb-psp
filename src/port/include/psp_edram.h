#ifndef BFBB_PSP_EDRAM_H
#define BFBB_PSP_EDRAM_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum
{
    PSP_EDRAM_2M_BYTES = 2u * 1024u * 1024u, // 0x00200000
    PSP_EDRAM_4M_BYTES = 4u * 1024u * 1024u, // 0x00400000
    PSP_EDRAM_UPPER_OFF = 0x00200000u,
    PSP_EDRAM_SCR_WIDTH = 480u,
    PSP_EDRAM_SCR_HEIGHT = 272u,
    PSP_EDRAM_BUF_STRIDE = 512u,
    PSP_EDRAM_COLOR_BYTES = PSP_EDRAM_BUF_STRIDE * PSP_EDRAM_SCR_HEIGHT * 2u, // 272 KiB
    PSP_EDRAM_RTT_STRIDE = 256u,
    PSP_EDRAM_RTT_BYTES = PSP_EDRAM_RTT_STRIDE * PSP_EDRAM_RTT_STRIDE * 2u,   // 128 KiB
    PSP_EDRAM_LIST_BYTES = 256u * 1024u,     // 65536 words
    PSP_EDRAM_CLIP_BYTES = 32768u * 24u,     // 768 KiB (32768 BfVertex)
    PSP_EDRAM_IM_BYTES = 4096u * 24u,        // 96 KiB (4096 PspIm2DVertexGu)
    PSP_EDRAM_ALIGN = 64u
};

enum PspEdramMode
{
    PSP_EDRAM_MODE_AUTO = 0,
    PSP_EDRAM_MODE_2M = 2,
    PSP_EDRAM_MODE_4M = 4
};

struct PspEdramConfig
{
    int mode;              // PspEdramMode
    uint8_t want_list;     // move s_gu_list (256 KiB) to eDRAM when 4 MiB active
    uint8_t want_clip;     // move s_clip_buf (768 KiB) to eDRAM when 4 MiB active
    uint8_t want_im;       // move s_im_buf (96 KiB) to eDRAM when 4 MiB active
    uint8_t want_vram;     // expand VramCache to remaining 4 MiB tail
    uint8_t clip_uncached; // A/B flag: access eDRAM s_clip_buf via 0x44000000 (skip D-cache WB)
};

struct PspEdramLayout
{
    uint32_t edram_bytes;
    uint8_t active_4m;
    uint8_t triple_buffer;
    uint8_t rtt_overlaps_vram;
    uint8_t clip_uncached;

    uint32_t fb_offset;
    uint32_t fb_bytes;       // (triple ? 4 : 3) * 272 KiB (includes Z buffer)
    uint32_t depth_offset;

    uint32_t rtt_offset;
    uint32_t rtt_bytes;

    uint32_t list_offset;
    uint32_t list_bytes;     // 0 when kept in main DDR static .bss

    uint32_t clip_offset;
    uint32_t clip_bytes;     // 0 when allocated in main DDR heap

    uint32_t im_offset;
    uint32_t im_bytes;       // 0 when allocated in main DDR heap

    uint32_t vram_offset;
    uint32_t vram_bytes;
};

struct PspEdramStats
{
    uint32_t configured_mode;
    uint32_t initial_size;
    uint32_t active_size;
    int32_t  model;
    uint32_t active_4m;
    uint32_t selftest_ok;
    uint32_t setsize_nid;
    uint32_t unlocked_by_us;
    uint32_t reinit_ok;
    uint32_t reinit_fail;
    uint32_t verify_checks;
    const char* reason;
};

static inline void psp_edram_default_config(PspEdramConfig* cfg)
{
    if (!cfg) return;
    cfg->mode = PSP_EDRAM_MODE_AUTO;
    cfg->want_list = 1u;
    cfg->want_clip = 1u;
    cfg->want_im = 1u;
    cfg->want_vram = 1u;
    cfg->clip_uncached = 0u;
}

static inline char psp_edram_tolower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static inline int psp_edram_streq(const char* a, size_t len, const char* lit)
{
    size_t i = 0u;
    for (; i < len && lit[i] != '\0'; ++i)
    {
        if (psp_edram_tolower(a[i]) != lit[i]) return 0;
    }
    return (i == len && lit[i] == '\0') ? 1 : 0;
}

// Parse edram.txt tokens separated by whitespace, commas, semicolons, or newlines.
// Supports: auto, 4 / 4mb / 4mib, 2 / 2mb / 2mib, plus optional A/B tokens:
//   list / no-list / list=0|1, clip / no-clip / clip=0|1,
//   im / no-im / im=0|1, vram / no-vram / vram=0|1,
//   clip-uncached / no-clip-uncached / clip-uncached=0|1.
static inline void psp_edram_parse_config(const char* text, PspEdramConfig* cfg)
{
    if (!text || !cfg) return;
    const char* p = text;
    while (*p != '\0')
    {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',' || *p == ';')
            ++p;
        if (*p == '#')
        {
            while (*p != '\0' && *p != '\n') ++p;
            continue;
        }
        if (*p == '\0') break;
        const char* start = p;
        while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != ',' && *p != ';')
            ++p;
        const size_t len = (size_t)(p - start);
        if (psp_edram_streq(start, len, "auto"))
            cfg->mode = PSP_EDRAM_MODE_AUTO;
        else if (psp_edram_streq(start, len, "4") || psp_edram_streq(start, len, "4mb") ||
                 psp_edram_streq(start, len, "4mib") || psp_edram_streq(start, len, "on"))
            cfg->mode = PSP_EDRAM_MODE_4M;
        else if (psp_edram_streq(start, len, "2") || psp_edram_streq(start, len, "2mb") ||
                 psp_edram_streq(start, len, "2mib") || psp_edram_streq(start, len, "off"))
            cfg->mode = PSP_EDRAM_MODE_2M;
        else if (psp_edram_streq(start, len, "no-list") || psp_edram_streq(start, len, "list=0"))
            cfg->want_list = 0u;
        else if (psp_edram_streq(start, len, "list") || psp_edram_streq(start, len, "list=1"))
            cfg->want_list = 1u;
        else if (psp_edram_streq(start, len, "no-clip") || psp_edram_streq(start, len, "clip=0"))
            cfg->want_clip = 0u;
        else if (psp_edram_streq(start, len, "clip") || psp_edram_streq(start, len, "clip=1"))
            cfg->want_clip = 1u;
        else if (psp_edram_streq(start, len, "no-im") || psp_edram_streq(start, len, "im=0"))
            cfg->want_im = 0u;
        else if (psp_edram_streq(start, len, "im") || psp_edram_streq(start, len, "im=1"))
            cfg->want_im = 1u;
        else if (psp_edram_streq(start, len, "no-vram") || psp_edram_streq(start, len, "vram=0"))
            cfg->want_vram = 0u;
        else if (psp_edram_streq(start, len, "vram") || psp_edram_streq(start, len, "vram=1"))
            cfg->want_vram = 1u;
        else if (psp_edram_streq(start, len, "clip-uncached") || psp_edram_streq(start, len, "clip-uncached=1"))
            cfg->clip_uncached = 1u;
        else if (psp_edram_streq(start, len, "no-clip-uncached") || psp_edram_streq(start, len, "clip-uncached=0"))
            cfg->clip_uncached = 0u;
    }
}

static inline bool psp_edram_is_valid_kernel_fn(uint32_t addr)
{
    if (addr == 0u || (addr & 3u) != 0u) return false;
    // PSP kernel text resides in kseg0 (0x88000000..0x8BFFFFFF) or kseg1 (0xA8000000..0xABFFFFFF).
    // Rejects error codes like 0x8002013A (LIBRARY_NOT_YET_LINKED) or 0x80000104 (INVALID_SIZE).
    return (addr >= 0x88000000u && addr < 0x8C000000u) ||
           (addr >= 0xA8000000u && addr < 0xAC000000u);
}

static inline bool psp_edram_ranges_overlap(uint32_t a_off, uint32_t a_len,
                                            uint32_t b_off, uint32_t b_len)
{
    if (a_len == 0u || b_len == 0u) return false;
    const uint32_t a_end = a_off + a_len;
    const uint32_t b_end = b_off + b_len;
    if (a_end < a_off || b_end < b_off) return true;
    return (a_off < b_end) && (b_off < a_end);
}

static inline bool psp_edram_layout_is_valid(const PspEdramLayout* l)
{
    if (!l) return false;
    if (l->edram_bytes != PSP_EDRAM_2M_BYTES && l->edram_bytes != PSP_EDRAM_4M_BYTES)
        return false;

    const uint32_t offs[6] = {
        l->fb_offset, l->rtt_offset, l->list_offset,
        l->clip_offset, l->im_offset, l->vram_offset
    };
    const uint32_t lens[6] = {
        l->fb_bytes, l->rtt_bytes, l->list_bytes,
        l->clip_bytes, l->im_bytes, l->vram_bytes
    };
    for (int i = 0; i < 6; ++i)
    {
        if (lens[i] == 0u) continue;
        if ((offs[i] & (PSP_EDRAM_ALIGN - 1u)) != 0u) return false;
        if ((lens[i] & 15u) != 0u) return false;
        if (offs[i] + lens[i] < offs[i] || offs[i] + lens[i] > l->edram_bytes) return false;
    }
    if (l->depth_offset + PSP_EDRAM_COLOR_BYTES > l->fb_offset + l->fb_bytes) return false;
    if (l->depth_offset < l->fb_offset) return false;

    for (int i = 0; i < 6; ++i)
    {
        for (int j = i + 1; j < 6; ++j)
        {
            // In 2 MiB legacy mode, RTT (128 KiB at top) intentionally shares the VramCache tail
            // and VramCache dynamically shrinks when s_camera_textures > 0.
            if (!l->active_4m && l->rtt_overlaps_vram && i == 1 && j == 5)
                continue;
            if (psp_edram_ranges_overlap(offs[i], lens[i], offs[j], lens[j]))
                return false;
        }
    }
    if (l->active_4m && l->rtt_overlaps_vram) return false;
    return true;
}

static inline void psp_edram_compute_layout(uint32_t active_edram_bytes, bool triple_buffer,
                                            const PspEdramConfig* cfg, PspEdramLayout* out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    PspEdramConfig eff;
    if (cfg) eff = *cfg;
    else psp_edram_default_config(&eff);

    const uint32_t fb_count = triple_buffer ? 3u : 2u;
    const uint32_t fb_bytes = (fb_count + 1u) * PSP_EDRAM_COLOR_BYTES; // +Z buffer
    const uint32_t base_2m_vram = PSP_EDRAM_2M_BYTES - fb_bytes;       // 960 KiB TB / 1232 KiB DB

    out->triple_buffer = triple_buffer ? 1u : 0u;
    out->fb_offset = 0u;
    out->fb_bytes = fb_bytes;
    out->depth_offset = fb_count * PSP_EDRAM_COLOR_BYTES;
    out->rtt_bytes = PSP_EDRAM_RTT_BYTES;

    const bool use_4m = (active_edram_bytes >= PSP_EDRAM_4M_BYTES) &&
                        (eff.mode != PSP_EDRAM_MODE_2M);
    if (!use_4m)
    {
        // Exact legacy 2 MiB layout (identical to Wave-6b BEA2A1D1).
        out->edram_bytes = PSP_EDRAM_2M_BYTES;
        out->active_4m = 0u;
        out->rtt_overlaps_vram = 1u;
        out->clip_uncached = 0u;
        out->rtt_offset = PSP_EDRAM_2M_BYTES - PSP_EDRAM_RTT_BYTES;
        out->vram_offset = fb_bytes;
        out->vram_bytes = base_2m_vram;
        return;
    }

    // Disjoint 4 MiB layout:
    // [FB0..FB(n-1) + Z] [RTT 128K] [optional List 256K] [optional Clip 768K] [optional Im 96K] [VramCache tail]
    // s_skin_buf (192 KiB) stays in main DDR RAM: it is CPU-only scratch never read by GE.
    out->edram_bytes = PSP_EDRAM_4M_BYTES;
    out->active_4m = 1u;
    out->rtt_overlaps_vram = 0u;
    out->clip_uncached = (eff.want_clip && eff.clip_uncached) ? 1u : 0u;

    uint32_t cursor = fb_bytes;
    out->rtt_offset = cursor;
    cursor += PSP_EDRAM_RTT_BYTES;

    if (eff.want_list && cursor + PSP_EDRAM_LIST_BYTES <= PSP_EDRAM_4M_BYTES)
    {
        out->list_offset = cursor;
        out->list_bytes = PSP_EDRAM_LIST_BYTES;
        cursor += PSP_EDRAM_LIST_BYTES;
    }
    if (eff.want_clip && cursor + PSP_EDRAM_CLIP_BYTES <= PSP_EDRAM_4M_BYTES)
    {
        out->clip_offset = cursor;
        out->clip_bytes = PSP_EDRAM_CLIP_BYTES;
        cursor += PSP_EDRAM_CLIP_BYTES;
    }
    if (eff.want_im && cursor + PSP_EDRAM_IM_BYTES <= PSP_EDRAM_4M_BYTES)
    {
        out->im_offset = cursor;
        out->im_bytes = PSP_EDRAM_IM_BYTES;
        cursor += PSP_EDRAM_IM_BYTES;
    }

    out->vram_offset = cursor;
    const uint32_t rem = (PSP_EDRAM_4M_BYTES > cursor) ? (PSP_EDRAM_4M_BYTES - cursor) : 0u;
    out->vram_bytes = eff.want_vram ? rem : ((base_2m_vram < rem) ? base_2m_vram : rem);
}

// Verify upper 2 MiB [base + 2 MiB, base + 4 MiB) does not alias/mirror lower 2 MiB
// [base, base + 2 MiB), has no stuck bits across two complementary patterns, and stays
// coherent across D-cache writeback/invalidate ops. Original words are always restored.
static inline const uint32_t* psp_edram_test_offsets(size_t* out_count)
{
    static const uint32_t kOffsets[] = {
        0x000000u, 0x000040u, 0x001000u, 0x004000u,
        0x030000u, 0x048000u, 0x080000u, 0x0C0000u,
        0x100000u, 0x140000u, 0x180000u, 0x1FFFC0u
    };
    if (out_count) *out_count = sizeof(kOffsets) / sizeof(kOffsets[0]);
    return kOffsets;
}

template <typename BarrierFn, typename CacheWbFn, typename CacheInvFn>
static inline int psp_edram_self_test_upper_2m(volatile uint32_t* lo_uncached,
                                               volatile uint32_t* hi_uncached,
                                               volatile uint32_t* hi_cached,
                                               BarrierFn barrier,
                                               CacheWbFn wb_line,
                                               CacheInvFn inv_line,
                                               const uint32_t* offsets,
                                               size_t offset_count,
                                               const char** out_fail_reason)
{
    if (!lo_uncached || !hi_uncached || !offsets || offset_count == 0u)
    {
        if (out_fail_reason) *out_fail_reason = "selftest_null";
        return 0;
    }

    int ok = 1;
    const char* fail = NULL;
    for (size_t i = 0u; i < offset_count; ++i)
    {
        const uint32_t widx = offsets[i] >> 2;
        volatile uint32_t* const lo_ptr = lo_uncached + widx;
        volatile uint32_t* const hi_ptr = hi_uncached + widx;

        if (hi_cached) wb_line((void*)(hi_cached + widx), PSP_EDRAM_ALIGN);
        const uint32_t orig_lo = *lo_ptr;
        const uint32_t orig_hi = *hi_ptr;

        const uint32_t pat_lo = 0xA55A0001u ^ (offsets[i] * 0x9E3779B1u);
        const uint32_t pat_hi = ~pat_lo;
        *lo_ptr = pat_lo;
        *hi_ptr = pat_hi;
        barrier();
        const uint32_t rd_lo1 = *lo_ptr;
        const uint32_t rd_hi1 = *hi_ptr;

        const uint32_t pat_lo2 = 0x5AA5F00Du ^ (offsets[i] * 0x85EBCA6Bu);
        const uint32_t pat_hi2 = ~pat_lo2;
        *hi_ptr = pat_hi2;
        *lo_ptr = pat_lo2;
        barrier();
        const uint32_t rd_lo2 = *lo_ptr;
        const uint32_t rd_hi2 = *hi_ptr;

        // Restore immediately before checking/returning so framebuffer contents stay intact.
        *lo_ptr = orig_lo;
        *hi_ptr = orig_hi;
        barrier();

        if (rd_lo1 != pat_lo || rd_hi1 != pat_hi || rd_lo1 == rd_hi1 ||
            rd_lo2 != pat_lo2 || rd_hi2 != pat_hi2 || rd_lo2 == rd_hi2)
        {
            ok = 0;
            fail = (rd_lo1 == rd_hi1 || rd_lo2 == rd_hi2 || rd_lo1 == pat_hi || rd_lo2 == pat_hi2)
                ? "alias_mirror_detected" : "upper_readback_mismatch";
            break;
        }
    }

    if (ok && hi_cached)
    {
        const uint32_t widx = offsets[offset_count / 2u] >> 2;
        volatile uint32_t* const hc = hi_cached + widx;
        volatile uint32_t* const hu = hi_uncached + widx;
        wb_line((void*)hc, PSP_EDRAM_ALIGN);
        const uint32_t orig = *hu;

        // Cached write -> writeback -> uncached readback.
        const uint32_t cpat1 = 0x3C6EF372u;
        inv_line((void*)hc, PSP_EDRAM_ALIGN);
        *hc = cpat1;
        wb_line((void*)hc, PSP_EDRAM_ALIGN);
        barrier();
        const uint32_t urd = *hu;

        // Uncached write -> invalidate -> cached readback.
        const uint32_t cpat2 = 0xC3910C8Du;
        *hu = cpat2;
        barrier();
        inv_line((void*)hc, PSP_EDRAM_ALIGN);
        const uint32_t crd = *hc;

        // Restore clean line.
        *hu = orig;
        barrier();
        inv_line((void*)hc, PSP_EDRAM_ALIGN);

        if (urd != cpat1 || crd != cpat2)
        {
            ok = 0;
            fail = "dcache_coherency_mismatch";
        }
    }

    if (!ok && out_fail_reason) *out_fail_reason = fail;
    return ok;
}

#ifdef __cplusplus
extern "C" {
#endif

void psp_edram_configure(const struct PspEdramConfig* cfg);
// Attempt safe 4 MiB unlock (if permitted by config/hardware) + alias/dcache self-test,
// compute final disjoint layout, and return 1 if 4 MiB mode is active (0 = 2 MiB fallback).
int psp_edram_init(int triple_buffer);
// Lightweight guard after PSP sleep/resume or AVCODEC/sceJpeg teardown:
// re-applies sceGeEdramSetSize(0x400000) if firmware reset it to 2 MiB.
int psp_edram_verify_after_event(const char* event_tag);
const struct PspEdramLayout* psp_edram_get_layout(void);
void psp_edram_get_stats(struct PspEdramStats* out);
int psp_edram_is_4m_active(void);

#ifdef __cplusplus
}
#endif

#endif // BFBB_PSP_EDRAM_H
