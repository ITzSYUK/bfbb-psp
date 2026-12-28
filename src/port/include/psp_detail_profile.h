#ifndef BFBB_PSP_DETAIL_PROFILE_H
#define BFBB_PSP_DETAIL_PROFILE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

extern int g_psp_detail_prof_active;

enum PspDetailProfSlot
{
    PSP_DP_RP_SCRFX = 0,
    PSP_DP_RP_TEXT,
    PSP_DP_RP_ZCLEAR,
    PSP_DP_RP_ZUI,
    PSP_DP_RP_ZHUD,
    PSP_DP_RP_REST,

    PSP_DP_RB_FX,
    PSP_DP_RB_PARSYS,
    PSP_DP_RB_NPC,
    PSP_DP_RB_PTANK,

    PSP_DP_BO_LK,
    PSP_DP_BO_CULL,
    PSP_DP_BO_MAT,
    PSP_DP_BO_REN,

    PSP_DP_UL_UIFONT,
    PSP_DP_UL_NPC,
    PSP_DP_UL_PLTDYN,
    PSP_DP_UL_PKTRIG,
    PSP_DP_UL_PAR,
    PSP_DP_UL_OTHER,

    PSP_DP_COUNT
};

enum PspDetailCounter
{
    PSP_DC_ZUI_TEX = 0,
    PSP_DC_ZUI_MOD,
    PSP_DC_ZUI_FONT,
    PSP_DC_HUD_MOD2D,
    PSP_DC_BO_MODELS,
    PSP_DC_BO_LK_SW,
    PSP_DC_UL_UIFONT,
    PSP_DC_UL_NPC,
    PSP_DC_UL_PLTDYN,
    PSP_DC_UL_PKTRIG,
    PSP_DC_UL_PAR,
    PSP_DC_UL_OTHER,
    PSP_DC_COUNT
};

uint64_t psp_dp_now_us(void);
void psp_dp_add_us(int slot, uint64_t start_us);
void psp_dp_inc(int counter);

#ifdef __cplusplus
}

struct PspDetailScope
{
    int slot;
    uint64_t start;
    explicit PspDetailScope(int s) : slot(s), start(g_psp_detail_prof_active ? psp_dp_now_us() : 0ULL) {}
    ~PspDetailScope()
    {
        if (start) psp_dp_add_us(slot, start);
    }
};

struct PspFieldTimer
{
    unsigned& dst;
    unsigned* cnt;
    uint64_t start;
    PspFieldTimer(unsigned& d, unsigned* c = 0)
        : dst(d), cnt(c), start(g_psp_detail_prof_active ? psp_dp_now_us() : 0ULL)
    {
        if (start && cnt) (*cnt)++;
    }
    ~PspFieldTimer()
    {
        if (start) dst += (unsigned)(psp_dp_now_us() - start);
    }
};
#endif

#endif
