#ifndef BFBB_PSP_GE_SUBMIT_H
#define BFBB_PSP_GE_SUBMIT_H

#include <stdint.h>
#include <string.h>

// Only the registered, fenced GU_DIRECT buffer is cached. Configure before GU init.
void psp_ge_submit_configure(void* list, unsigned bytes, bool batch, bool cached);
// Optional kick policy override (first_kick / batch_draws in draw calls; kick_after_env
// triggers one publication at psp_ge_submit_kick_now() when static world render ends).
void psp_ge_submit_set_kick_policy(unsigned first_kick, unsigned batch_draws, bool kick_after_env);
// Adaptive policy: switches smoothly between early kick (4, 12) on fast frames
// and after-env (batch_draws) on heavy frames (>= 28.5 ms EMA, exits <= 25.0 ms EMA).
void psp_ge_submit_set_adaptive(bool enable, unsigned heavy_batch_draws);
void psp_ge_submit_update_adaptive(unsigned frame_work_us);
void psp_ge_submit_kick_now();
bool psp_ge_submit_near_full(unsigned reserve_bytes);
void psp_ge_submit_report();

// Single-pass finite check (12 elements of 4x3) + direct 13-word GE display-list emit
// matching PSPSDK sceGuSetMatrix(GU_MODEL) and sceGuBoneMatrix(slot).
// Returns false ONLY when the matrix contains NaN/Inf/magnitude >= 2^24 (nothing emitted).
bool psp_ge_emit_model_matrix(const float* mat16);
bool psp_ge_emit_bone_matrix(unsigned slot, const float* mat16);
bool psp_ge_matrix4x3_is_finite(const float* mat16);
bool psp_ge_emit_bone_matrix_trusted(unsigned slot, const float* mat16);
bool psp_ge_emit_bone_matrix_trusted_ex(unsigned slot, const float* mat16, bool scale16);
// Emit up to 8 pre-validated bone matrices in one room() check / DL advance.
bool psp_ge_emit_bone_batch_trusted(const uint8_t* slots, const float* const* mats, unsigned count);

// Zero-stack -O2 GE emitters for global UV16 (q16 <-> f32) and animated UV scale/offset.
bool psp_ge_emit_tex_q16_fast(bool enable);
bool psp_ge_emit_tex_scale_offset_fast(float su, float sv, float ou, float ov);

struct PspGeTexBindCmd
{
    uint8_t set_mode;      // 1 = emit TMODE (0xC2) + TPSM (0xC3)
    uint8_t psm;           // GU_PSM_*
    uint8_t max_mip;       // 0..7
    uint8_t swizzled;      // 0 or 1
    uint8_t set_cmode;     // 1 = emit CMODE (0xC5)
    uint8_t clut_mask;     // 0x0F (T4) or 0xFF (T8)
    uint8_t set_clut;      // 1 = emit CBP/CBPH/CLOAD (0xB0/0xB1/0xC4)
    uint8_t clut_blocks;   // 2 (T4) or 32 (T8)
    const void* clut_ptr;
    uint8_t set_images;    // 1 = emit TBP/TBW/TSIZE for levels 0..max_mip + ONE TFLUSH (0xCB)
    uint8_t set_filter;    // 1 = emit TFILTER (0xC6)
    uint8_t filter_min;
    uint8_t filter_mag;
    uint8_t set_wrap;      // 1 = emit TWRAP (0xC7)
    uint8_t wrap_u;
    uint8_t wrap_v;
    uint8_t pad0;
    uint16_t width;
    uint16_t height;
    const void* level0_ptr;
    const void* mip_base_ptr; // NULL => follow level0_ptr; non-NULL => levels 1..max_mip start from mip_base_ptr
};

// Batched texture-bind command emitter matching PSPSDK sceGuTexMode/ClutMode/ClutLoad/
// TexImage(0..max_mip)/TexFlush/TexFilter/TexWrap with a SINGLE TFLUSH (0xCB) per bind.
bool psp_ge_emit_tex_bind(const PspGeTexBindCmd& cmd);

// Zero-stack-struct -O2 fast emitters for hot bind_psp_raster() (single TFLUSH per raster bind).
bool psp_ge_emit_clut_fast(bool set_cmode, uint8_t mask, uint8_t blocks, const void* clut_ptr);
bool psp_ge_emit_tex_images_fast(bool set_mode, uint8_t psm, uint8_t max_mip, uint8_t swizzled,
                                 uint16_t width, uint16_t height,
                                 const void* level0_ptr, const void* mip_base_ptr);
bool psp_ge_emit_tex_filter_wrap_fast(bool set_filter, uint8_t min_f, uint8_t mag_f,
                                      bool set_wrap, uint8_t wrap_u, uint8_t wrap_v);
// Direct 3-word GE fog emitter (FCOL 0xCF / FFAR 0xCD / FDIST 0xCE) matching libpspgu sceGuFog.
bool psp_ge_emit_fog_fast(float near_f, float far_f, uint32_t abgr);

static inline bool psp_ge_matrix4x3_is_finite_inline(const float* mat16)
{
    if (!mat16) return false;
    uint32_t w[12];
    memcpy(&w[0], &mat16[0], 12);
    memcpy(&w[3], &mat16[4], 12);
    memcpy(&w[6], &mat16[8], 12);
    memcpy(&w[9], &mat16[12], 12);
    uint32_t bad = 0u;
    for (int i = 0; i < 12; ++i)
    {
        const uint32_t exp = (w[i] >> 23) & 0xFFu;
        bad |= (exp >= (127u + 24u)) ? 1u : 0u;
    }
    return bad == 0u;
}

#endif
