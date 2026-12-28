#ifndef PSP_DEPTH_STATE_H
#define PSP_DEPTH_STATE_H

// PSP GE disables Z-buffer writes whenever GU_DEPTH_TEST is disabled, even if
// sceGuDepthMask(GU_FALSE) allows writes. RenderWare's ZTEST=0 + ZWRITE=1
// (used by SDRS_Newsfish on boss arenas and SDRS_OOBFade) expects fragments to
// always pass the depth test AND still write depth into the Z-buffer, which on
// PSP GU requires GU_DEPTH_TEST enabled with GU_ALWAYS.

enum PspGuDepthMode
{
    PSP_GU_DEPTH_OFF = 0,          // ztest=0, zwrite=0: GU_DEPTH_TEST off, mask=TRUE
    PSP_GU_DEPTH_TEST_ONLY = 1,    // ztest=1, zwrite=0: GU_DEPTH_TEST on,  GU_GEQUAL, mask=TRUE
    PSP_GU_DEPTH_WRITE_ALWAYS = 2, // ztest=0, zwrite=1: GU_DEPTH_TEST on,  GU_ALWAYS, mask=FALSE
    PSP_GU_DEPTH_TEST_WRITE = 3    // ztest=1, zwrite=1: GU_DEPTH_TEST on,  GU_GEQUAL, mask=FALSE
};

inline int psp_gu_depth_mode(bool ztest_enable, bool zwrite_enable)
{
    return (zwrite_enable ? 2 : 0) | (ztest_enable ? 1 : 0);
}

inline bool psp_gu_depth_needs_test(int mode)
{
    return mode != PSP_GU_DEPTH_OFF;
}

inline bool psp_gu_depth_uses_always(int mode)
{
    return mode == PSP_GU_DEPTH_WRITE_ALWAYS;
}

inline bool psp_gu_depth_mask_disable_write(int mode)
{
    return (mode & 2) == 0;
}

#endif // PSP_DEPTH_STATE_H
