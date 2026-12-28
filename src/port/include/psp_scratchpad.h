#ifndef BFBB_PSP_SCRATCHPAD_H
#define BFBB_PSP_SCRATCHPAD_H

#include <stddef.h>
#include <stdint.h>

enum
{
    PSP_SCRATCHPAD_ADDR = 0x00010000u,
    PSP_SCRATCHPAD_BYTES = 16384u,
    PSP_SCRATCH_ANIM_POSE_SIZE = 0x720u,
    PSP_SCRATCH_ANIM_BYTES = 5u * PSP_SCRATCH_ANIM_POSE_SIZE,
    PSP_SCRATCH_CHUNK_VERTS = 24u
};

struct PspScratchPlane
{
    float x, y, z, d;
};

struct PspScratchFastPlane
{
    float x, y, z, d;
    float ax, ay, az;
};

struct PspScratchPlane4
{
    float px[4], py[4], pz[4], pd[4];
    float ax[4], ay[4], az[4];
} __attribute__((aligned(16)));

// CPU-private hot scratchpad layout mapped to PSP 16 KiB Scratchpad RAM (0x00010000).
// HARD RULE: NEVER place GE-DMA buffers (display list, s_clip_buf, s_skin_buf, vertices/indices
// passed to sceGuDrawArray) here -- GE cannot DMA from PSP Scratchpad RAM!
// Note: sceGuBoneMatrix copies 12 floats via CPU into the display list (verified in libpspgu.a).
struct PspScratchpadRam
{
    float bone_mats[64][16];                            // 4096 B (ScePspFMatrix4[64])
    PspScratchPlane4 simd_clip;                         //  112 B (16B-aligned 4-plane SoA)
    PspScratchPlane4 simd_guard;                        //  112 B
    PspScratchPlane4 simd_local_clip;                   //  112 B
    PspScratchPlane4 simd_local_guard;                  //  112 B
    uint8_t anim_scratch[PSP_SCRATCH_ANIM_BYTES];       // 9120 B (giAnimScratch)
    PspScratchPlane clip_planes[6];                     //   96 B
    PspScratchPlane guard_planes[6];                    //   96 B
    PspScratchFastPlane fast_clip[6];                   //  168 B
    PspScratchFastPlane fast_guard[6];                  //  168 B
    PspScratchFastPlane local_clip[6];                  //  168 B
    PspScratchFastPlane local_guard[6];                 //  168 B
    const void* chunk_sv_ptrs[PSP_SCRATCH_CHUNK_VERTS]; //   96 B
    float chunk_near_d[PSP_SCRATCH_CHUNK_VERTS];        //   96 B
    uint8_t chunk_vout[PSP_SCRATCH_CHUNK_VERTS];        //   24 B
};

typedef char psp_scratchpad_fits_16k[(sizeof(PspScratchpadRam) <= PSP_SCRATCHPAD_BYTES) ? 1 : -1];
typedef char psp_scratchpad_simd_aligned[
    ((offsetof(PspScratchpadRam, simd_clip) & 15u) == 0u &&
     (offsetof(PspScratchpadRam, simd_guard) & 15u) == 0u &&
     (offsetof(PspScratchpadRam, simd_local_clip) & 15u) == 0u &&
     (offsetof(PspScratchpadRam, simd_local_guard) & 15u) == 0u &&
     (offsetof(PspScratchpadRam, anim_scratch) & 15u) == 0u) ? 1 : -1];

#ifdef __cplusplus
extern "C" {
#endif

extern PspScratchpadRam* g_psp_scratchpad_ptr;
extern int g_psp_scratchpad_enabled;

void psp_scratchpad_configure(int enable);
void psp_scratchpad_shutdown(void);
const char* psp_scratchpad_mode(void);

#ifdef __cplusplus
}
#endif

static inline PspScratchpadRam* psp_scratchpad(void)
{
    return g_psp_scratchpad_ptr;
}

#endif
