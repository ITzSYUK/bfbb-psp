#ifndef BFBB_PSP_BLEND_FIX_H
#define BFBB_PSP_BLEND_FIX_H

#include <stdint.h>

// Portable RenderWare RwBlendFunction values (matches rwcore.h)
enum PspRwBlendFn
{
    PSP_RWBLEND_NA          = 0,
    PSP_RWBLEND_ZERO        = 1,
    PSP_RWBLEND_ONE         = 2,
    PSP_RWBLEND_SRCCOLOR    = 3,
    PSP_RWBLEND_INVSRCCOLOR = 4,
    PSP_RWBLEND_SRCALPHA    = 5,
    PSP_RWBLEND_INVSRCALPHA = 6,
    PSP_RWBLEND_DESTALPHA   = 7,
    PSP_RWBLEND_INVDESTALPHA = 8,
    PSP_RWBLEND_DESTCOLOR   = 9,
    PSP_RWBLEND_INVDESTCOLOR = 10,
    PSP_RWBLEND_SRCALPHASAT = 11
};

// Portable PSP GU sceGuBlendFunc factor codes (matches pspgu.h)
enum PspGuBlendFactor
{
    PSP_GU_SRC_COLOR           = 0,
    PSP_GU_DST_COLOR           = 0, // Same hardware code as SRC_COLOR; valid in src slot only
    PSP_GU_ONE_MINUS_SRC_COLOR = 1,
    PSP_GU_ONE_MINUS_DST_COLOR = 1, // Same hardware code as ONE_MINUS_SRC_COLOR; valid in src slot only
    PSP_GU_SRC_ALPHA           = 2,
    PSP_GU_ONE_MINUS_SRC_ALPHA = 3,
    PSP_GU_DST_ALPHA           = 4,
    PSP_GU_ONE_MINUS_DST_ALPHA = 5,
    PSP_GU_FIX                 = 10
};

struct PspResolvedBlend
{
    int src_gu;
    int dst_gu;
    uint32_t src_fix;
    uint32_t dst_fix;
};

// Map a single RenderWare blend function to a PSP GE blend factor, avoiding
// hardware slot aliasing:
// - PSP GE src slot supports DST_COLOR / ONE_MINUS_DST_COLOR (codes 0/1), NOT SRC_COLOR / ONE_MINUS_SRC_COLOR.
//   Both GC RenderWare (_rwDlRenderStateSrcBlend) and PS2 RenderWare (ps2device.cpp) reject
//   rwBLENDSRCCOLOR / rwBLENDINVSRCCOLOR in srcBlend, leaving srcBlend at rwBLENDSRCALPHA
//   (used by 11 smoke/steam/fire particle systems such as BC01 STEAM_SYSTEM).
// - PSP GE dst slot supports SRC_COLOR / ONE_MINUS_SRC_COLOR (codes 0/1), NOT DST_COLOR / ONE_MINUS_DST_COLOR.
inline int psp_rw_blend_to_gu(int fn, bool is_src)
{
    switch (fn)
    {
    case PSP_RWBLEND_ZERO:
    case PSP_RWBLEND_ONE:
        return PSP_GU_FIX;
    case PSP_RWBLEND_SRCCOLOR:
        return is_src ? PSP_GU_SRC_ALPHA : PSP_GU_SRC_COLOR;
    case PSP_RWBLEND_INVSRCCOLOR:
        return is_src ? PSP_GU_ONE_MINUS_SRC_ALPHA : PSP_GU_ONE_MINUS_SRC_COLOR;
    case PSP_RWBLEND_SRCALPHA:
        return PSP_GU_SRC_ALPHA;
    case PSP_RWBLEND_INVSRCALPHA:
        return PSP_GU_ONE_MINUS_SRC_ALPHA;
    case PSP_RWBLEND_DESTALPHA:
        return PSP_GU_DST_ALPHA;
    case PSP_RWBLEND_INVDESTALPHA:
        return PSP_GU_ONE_MINUS_DST_ALPHA;
    case PSP_RWBLEND_DESTCOLOR:
        return is_src ? PSP_GU_DST_COLOR : PSP_GU_ONE_MINUS_SRC_ALPHA;
    case PSP_RWBLEND_INVDESTCOLOR:
        return is_src ? PSP_GU_ONE_MINUS_DST_COLOR : PSP_GU_SRC_ALPHA;
    default:
        return is_src ? PSP_GU_SRC_ALPHA : PSP_GU_ONE_MINUS_SRC_ALPHA;
    }
}

inline PspResolvedBlend psp_resolve_rw_blend(int src_fn, int dst_fn)
{
    if (src_fn == PSP_RWBLEND_NA) src_fn = PSP_RWBLEND_SRCALPHA;
    if (dst_fn == PSP_RWBLEND_NA) dst_fn = PSP_RWBLEND_INVSRCALPHA;

    PspResolvedBlend out;
    out.src_fix = 0u;
    out.dst_fix = 0u;

    // xShadowSimple_Render / iShadowSurface submit black vertex RGB (0,0,0,alpha)
    // with a white/alpha shadow texture and (rwBLENDINVSRCCOLOR, rwBLENDDESTCOLOR).
    // Map to standard alpha darkening: out = 0 * srcA + dst * (1 - srcA).
    if (src_fn == PSP_RWBLEND_INVSRCCOLOR && dst_fn == PSP_RWBLEND_DESTCOLOR)
    {
        out.src_gu = PSP_GU_SRC_ALPHA;
        out.dst_gu = PSP_GU_ONE_MINUS_SRC_ALPHA;
        return out;
    }

    out.src_gu = psp_rw_blend_to_gu(src_fn, true);
    out.dst_gu = psp_rw_blend_to_gu(dst_fn, false);
    out.src_fix = (src_fn == PSP_RWBLEND_ONE) ? 0xFFFFFFFFu : 0x00000000u;
    out.dst_fix = (dst_fn == PSP_RWBLEND_ONE) ? 0xFFFFFFFFu : 0x00000000u;
    return out;
}

// In 16-bit GU_PSM_5650, PSP GE applies the signed 4x4 Bayer dither matrix
// (-4..+3) after blending and before 5/6/5 truncation on every pass. When an
// additive/screen pass draws black corners (RGB=0, alpha=255, bypassing alpha
// test) over multiple overlapping planes (e.g. Mermalair bc01_light_pole_glow
// with 10 crossed quads), pixels with negative dither entries lose a quantum
// per layer and form a dark translucent checkerboard box around the glow.
// Disabling GU_DITHER whenever dst is preserved at src=0 keeps dst+0 bit-exact.
inline bool psp_blend_disables_dither(int src_fn, int dst_fn)
{
    (void)src_fn;
    return dst_fn == PSP_RWBLEND_ONE || dst_fn == PSP_RWBLEND_INVSRCCOLOR;
}

#endif // BFBB_PSP_BLEND_FIX_H
