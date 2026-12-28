#include "iAnim.h"
#include "iAnimSKB.h"
#include "iCollide.h"
#include "iCollideFast.h"
#include "iColor.h"
#include "iCutscene.h"
#include "iDraw.h"
#include "iEnv.h"
#include "iFMV.h"
#include "iFX.h"
#include "iLight.h"
#include "iModel.h"
#include "iMorph.h"
#include "iParMgr.h"
#include "iScrFX.h"
#include "iSnd.h"
#include "xSnd.h"
#include "iTRC.h"
#include "isavegame.h"
#include "rw_psp_internal.h"
#include "psp_anim_fast.h"
#include "xJaw.h"
#include "xModel.h"
#include "xpkrsvc.h"
#include "xString.h"
#include "xstransvc.h"
#include "zCamera.h"

extern "C" {
#include "platform.h"
}

#include <math.h>
#include <stdio.h>
#include "psp_anim_skb.h"
#include "psp_cutscene_clock.h"
#include "psp_scratchpad.h"
#include "psp_vfpu.h"

typedef char psp_anim_scratch_size_ok[(5 * IANIM_POSE_SIZE == PSP_SCRATCH_ANIM_BYTES) ? 1 : -1];

#if defined(PSP) && defined(__mips__)
PspScratchpadRam* g_psp_scratchpad_ptr = (PspScratchpadRam*)(uintptr_t)PSP_SCRATCHPAD_ADDR;
int g_psp_scratchpad_enabled = 1;
static PspScratchpadRam* s_psp_scratchpad_fallback = NULL;
int g_psp_vfpu_enabled = BFBB_HAS_PSP_VFPU;
#else
static PspScratchpadRam s_host_scratchpad __attribute__((aligned(16))) = {};
PspScratchpadRam* g_psp_scratchpad_ptr = &s_host_scratchpad;
int g_psp_scratchpad_enabled = 0;
int g_psp_vfpu_enabled = 0;
#endif

extern "C" void psp_vfpu_configure(int enable)
{
#if BFBB_HAS_PSP_VFPU
    g_psp_vfpu_enabled = enable ? 1 : 0;
#else
    (void)enable;
    g_psp_vfpu_enabled = 0;
#endif
}

extern "C" int psp_vfpu_xmat4x3_mul(void* o, const void* a, const void* b)
{
#if BFBB_HAS_PSP_VFPU
    if (!g_psp_vfpu_enabled || !o || !a || !b) return 0;
    if (!psp_is_aligned16(o) || !psp_is_aligned16(a) || !psp_is_aligned16(b)) return 0;
    uint32_t* ow = (uint32_t*)o;
    const uint32_t f0 = ow[3], f1 = ow[7], f2 = ow[11], f3 = ow[15];
    // Row-vector xMat4x3Mul(o, a, b) computes v' = (v * a) * b, which is column-major b * a.
    psp_vfpu_mul_rw_rw_to_psp_raw(b, a, o);
    ow[3] = f0; ow[7] = f1; ow[11] = f2; ow[15] = f3;
    return 1;
#else
    (void)o; (void)a; (void)b;
    return 0;
#endif
}

extern "C" int psp_vfpu_self_test(float* out_max_err)
{
    if (out_max_err) *out_max_err = 0.0f;
#if BFBB_HAS_PSP_VFPU
    if (!g_psp_vfpu_enabled) return 1;
    // Asymmetric test matrices with quiet-NaN bit patterns in flags/pad (.w) words.
    float a[16] __attribute__((aligned(16))) = {
        0.80f, -0.35f, 0.48f, 0.0f,
        0.42f,  0.88f, -0.21f, 0.0f,
        -0.31f, 0.33f, 0.89f, 0.0f,
        12.5f, -3.25f, 7.75f, 0.0f
    };
    float b[16] __attribute__((aligned(16))) = {
        0.60f,  0.50f, -0.62f, 0.0f,
        -0.75f, 0.65f, 0.14f, 0.0f,
        0.28f,  0.57f, 0.77f, 0.0f,
        -4.5f,  9.25f, -2.0f, 0.0f
    };
    float b_clean[16] __attribute__((aligned(16)));
    memcpy(b_clean, b, sizeof(b));
    b_clean[3] = 0.0f; b_clean[7] = 0.0f; b_clean[11] = 0.0f; b_clean[15] = 1.0f;
    const uint32_t nan_bits = 0x7FC01234u;
    memcpy(&a[3], &nan_bits, 4); memcpy(&a[7], &nan_bits, 4);
    memcpy(&a[11], &nan_bits, 4); memcpy(&a[15], &nan_bits, 4);
    memcpy(&b[3], &nan_bits, 4); memcpy(&b[7], &nan_bits, 4);
    memcpy(&b[11], &nan_bits, 4); memcpy(&b[15], &nan_bits, 4);

    float ref_col[16] __attribute__((aligned(16)));
    psp_scalar_xmat4x3_mul(ref_col, b, a);
    ref_col[3] = 0.0f; ref_col[7] = 0.0f; ref_col[11] = 0.0f; ref_col[15] = 1.0f;

    float got1[16] __attribute__((aligned(16)));
    float got2[16] __attribute__((aligned(16)));
    psp_vfpu_mul_rw_rw_to_psp_raw(a, b, got1);
    psp_vfpu_mul_rw_psp_to_psp_raw(a, b_clean, got2);

    float max_err = 0.0f;
    for (int i = 0; i < 16; ++i)
    {
        if (!isfinite(got1[i]) || !isfinite(got2[i]))
        {
            g_psp_vfpu_enabled = 0;
            if (out_max_err) *out_max_err = -1.0f;
            return 0;
        }
        float e1 = fabsf(got1[i] - ref_col[i]);
        float e2 = fabsf(got2[i] - ref_col[i]);
        if (e1 > max_err) max_err = e1;
        if (e2 > max_err) max_err = e2;
    }

    // Row-vector xMat4x3Mul check (out != a/b, plus aliasing out == a and out == b + flags).
    float ref_row[16] __attribute__((aligned(16)));
    psp_scalar_xmat4x3_mul(ref_row, a, b);
    float o_row[16] __attribute__((aligned(16))) = {};
    uint32_t* ow = (uint32_t*)o_row;
    ow[3] = 0x1111u; ow[7] = 0x2222u; ow[11] = 0x3333u; ow[15] = 0x4444u;
    if (!psp_vfpu_xmat4x3_mul(o_row, a, b) ||
        ow[3] != 0x1111u || ow[7] != 0x2222u || ow[11] != 0x3333u || ow[15] != 0x4444u)
    {
        g_psp_vfpu_enabled = 0;
        if (out_max_err) *out_max_err = -2.0f;
        return 0;
    }
    for (int i = 0; i < 16; ++i)
    {
        if ((i & 3) == 3) continue;
        float e = fabsf(o_row[i] - ref_row[i]);
        if (e > max_err) max_err = e;
    }
    float alias_a[16] __attribute__((aligned(16)));
    memcpy(alias_a, a, sizeof(a));
    if (!psp_vfpu_xmat4x3_mul(alias_a, alias_a, b))
    {
        g_psp_vfpu_enabled = 0;
        if (out_max_err) *out_max_err = -3.0f;
        return 0;
    }
    for (int i = 0; i < 16; ++i)
    {
        if ((i & 3) == 3) continue;
        float e = fabsf(alias_a[i] - ref_row[i]);
        if (e > max_err) max_err = e;
    }

    // 4-plane AABB cull check (inside, straddling near, outside left).
    PspSimdPlane4 p4 __attribute__((aligned(16))) = {
        { 0.0f,  1.0f, -1.0f,  0.0f },
        { 0.0f,  0.0f,  0.0f,  1.0f },
        { 1.0f,  1.0f,  1.0f,  1.0f },
        { -0.35f, 0.0f, 0.0f,  0.0f },
        { 0.0f,  1.0f,  1.0f,  0.0f },
        { 0.0f,  0.0f,  0.0f,  1.0f },
        { 1.0f,  1.0f,  1.0f,  1.0f }
    };
    unsigned m = 0xFFu;
    if (psp_vfpu_cull_aabb4(p4, 0.0f, 0.0f, 5.0f, 0.5f, 0.5f, 0.5f, m) != 0 || m != 0u)
    {
        g_psp_vfpu_enabled = 0;
        if (out_max_err) *out_max_err = -4.0f;
        return 0;
    }
    if (psp_vfpu_cull_aabb4(p4, 0.0f, 0.0f, 0.4f, 0.1f, 0.1f, 0.2f, m) != 0 || m != 1u)
    {
        g_psp_vfpu_enabled = 0;
        if (out_max_err) *out_max_err = -5.0f;
        return 0;
    }
    if (psp_vfpu_cull_aabb4(p4, -10.0f, 0.0f, 2.0f, 1.0f, 1.0f, 1.0f, m) != -1)
    {
        g_psp_vfpu_enabled = 0;
        if (out_max_err) *out_max_err = -6.0f;
        return 0;
    }

    if (out_max_err) *out_max_err = max_err;
    if (!(max_err <= 1e-4f))
    {
        g_psp_vfpu_enabled = 0;
        return 0;
    }
    return 1;
#else
    return 1;
#endif
}

extern "C" void psp_scratchpad_configure(int enable)
{
#if defined(PSP) && defined(__mips__)
    if (enable)
    {
        g_psp_scratchpad_ptr = (PspScratchpadRam*)(uintptr_t)PSP_SCRATCHPAD_ADDR;
        g_psp_scratchpad_enabled = 1;
    }
    else
    {
        if (!s_psp_scratchpad_fallback)
        {
            s_psp_scratchpad_fallback = (PspScratchpadRam*)platform_allocate(sizeof(PspScratchpadRam));
            if (s_psp_scratchpad_fallback)
            {
                memset(s_psp_scratchpad_fallback, 0, sizeof(PspScratchpadRam));
            }
        }
        if (s_psp_scratchpad_fallback)
        {
            g_psp_scratchpad_ptr = s_psp_scratchpad_fallback;
            g_psp_scratchpad_enabled = 0;
        }
    }
#else
    (void)enable;
    g_psp_scratchpad_ptr = &s_host_scratchpad;
    g_psp_scratchpad_enabled = 0;
#endif
    giAnimScratch = g_psp_scratchpad_ptr->anim_scratch;
}

extern "C" const char* psp_scratchpad_mode(void)
{
    return g_psp_scratchpad_enabled ? "scratchpad" : "ram-fallback";
}

extern "C" void psp_scratchpad_shutdown(void)
{
#if defined(PSP) && defined(__mips__)
    if (s_psp_scratchpad_fallback)
    {
        g_psp_scratchpad_ptr = (PspScratchpadRam*)(uintptr_t)PSP_SCRATCHPAD_ADDR;
        g_psp_scratchpad_enabled = 1;
        giAnimScratch = g_psp_scratchpad_ptr->anim_scratch;
        platform_free(s_psp_scratchpad_fallback);
        s_psp_scratchpad_fallback = NULL;
    }
#endif
}
#include <string.h>

// ============================================================================
// iColor
// ============================================================================
iColor_tag& iColor_tag::operator=(const iColor_tag& rhs)
{
    this->r = rhs.r;
    this->g = rhs.g;
    this->b = rhs.b;
    this->a = rhs.a;
    return *this;
}

// ============================================================================
// iAnim / iAnimSKB
// ============================================================================
U8* giAnimScratch = g_psp_scratchpad_ptr->anim_scratch;

void iAnimInit()
{
    giAnimScratch = psp_scratchpad()->anim_scratch;
    memset(giAnimScratch, 0, PSP_SCRATCH_ANIM_BYTES);
}

F32 iAnimDuration(void* RawData)
{
    return RawData ? iAnimDurationSKB((iAnimSKBHeader*)RawData) : 0.0f;
}

U32 iAnimBoneCount(void* RawData)
{
    if (!RawData) return 0;
    return ((iAnimSKBHeader*)RawData)->BoneCount;
}

static void quat_nlerp(xQuat* out, const xQuat* a, const xQuat* b, F32 t)
{
    psp_quat_nlerp_fast(out->v.x, out->v.y, out->v.z, out->s,
                        a->v.x, a->v.y, a->v.z, a->s,
                        b->v.x, b->v.y, b->v.z, b->s, t);
}

void iAnimBlend(F32 BlendFactor, F32 BlendRecip, U16* BlendTimeOffset, F32* BoneTable,
                U32 BoneCount, xVec3* Tran1, xQuat* Quat1,
                xVec3* Tran2, xQuat* Quat2, xVec3* TranDest, xQuat* QuatDest)
{
    if (BoneCount == 0) return;
    if (BoneCount > IANIM_MAXBONES) BoneCount = IANIM_MAXBONES;

    // Mirror gc/iAnim.cpp: when Quat2 is NULL, blend against identity pose with invert=1.
    // Negative BlendFactor negates and flips invert. BoneTable scales per-bone lerp even
    // when BlendTimeOffset is NULL (e.g. NPC talking/jaw bilinear blend).
    static const xQuat kIdentQuat = { { 0.0f, 0.0f, 0.0f }, 1.0f };
    static const xVec3 kZeroTran = { 0.0f, 0.0f, 0.0f };

    U32 invert = 0;
    const xQuat* q2_base;
    const xVec3* t2_base;
    bool has_pose2 = (Quat2 != NULL);
    if (!has_pose2)
    {
        q2_base = &kIdentQuat;
        t2_base = &kZeroTran;
        invert = 1;
    }
    else
    {
        q2_base = Quat2;
        t2_base = Tran2 ? Tran2 : &kZeroTran;
    }
    const bool advance_t2 = has_pose2 && (Tran2 != NULL);

    if (BlendFactor < 0.0f)
    {
        BlendFactor = -BlendFactor;
        invert ^= 1U;
    }

    if (!BoneTable && !BlendTimeOffset)
    {
        F32 lerp = BlendFactor * BlendRecip;
        if (lerp < 0.0f) lerp = 0.0f;
        else if (lerp > 1.0f) lerp = 1.0f;
        if (invert) lerp = 1.0f - lerp;

        if (QuatDest && Quat1)
        {
            if (lerp <= 0.0f)
            {
                if (QuatDest != Quat1) memcpy(QuatDest, Quat1, BoneCount * sizeof(xQuat));
            }
            else if (lerp >= 1.0f)
            {
                if (has_pose2)
                {
                    if (QuatDest != q2_base) memcpy(QuatDest, q2_base, BoneCount * sizeof(xQuat));
                }
                else
                {
                    for (U32 i = 0; i < BoneCount; ++i) QuatDest[i] = kIdentQuat;
                }
            }
            else
            {
                for (U32 i = 0; i < BoneCount; ++i)
                {
                    const xQuat* q2 = has_pose2 ? &q2_base[i] : &kIdentQuat;
                    quat_nlerp(&QuatDest[i], &Quat1[i], q2, lerp);
                }
            }
        }
        if (TranDest && Tran1)
        {
            if (lerp <= 0.0f)
            {
                if (TranDest != Tran1) memcpy(TranDest, Tran1, BoneCount * sizeof(xVec3));
            }
            else if (lerp >= 1.0f)
            {
                if (advance_t2)
                {
                    if (TranDest != t2_base) memcpy(TranDest, t2_base, BoneCount * sizeof(xVec3));
                }
                else
                {
                    memset(TranDest, 0, BoneCount * sizeof(xVec3));
                }
            }
            else
            {
                for (U32 i = 0; i < BoneCount; ++i)
                {
                    const xVec3* t2 = advance_t2 ? &t2_base[i] : &kZeroTran;
                    TranDest[i].x = Tran1[i].x + lerp * (t2->x - Tran1[i].x);
                    TranDest[i].y = Tran1[i].y + lerp * (t2->y - Tran1[i].y);
                    TranDest[i].z = Tran1[i].z + lerp * (t2->z - Tran1[i].z);
                }
            }
        }
        return;
    }

    F32 baselerp = 0.0f;
    if (!BlendTimeOffset)
    {
        baselerp = BlendFactor * BlendRecip;
        if (baselerp < 0.0f) baselerp = 0.0f;
        else if (baselerp > 1.0f) baselerp = 1.0f;
        if (invert) baselerp = 1.0f - baselerp;
    }

    for (U32 i = 0; i < BoneCount; ++i)
    {
        if (BlendTimeOffset)
        {
            baselerp = -((1.0f / 1024.0f) * (F32)BlendTimeOffset[i * 2] - BlendFactor);
            if (BlendTimeOffset[i * 2 + 1] != 0)
            {
                baselerp *= (1.0f / 1024.0f) * (F32)BlendTimeOffset[i * 2 + 1];
                if (baselerp < 0.0f) baselerp = 0.0f;
                else if (baselerp > 1.0f) baselerp = 1.0f;
            }
            else
            {
                baselerp = (baselerp < 0.0f) ? 0.0f : 1.0f;
            }
            if (invert) baselerp = 1.0f - baselerp;
        }

        F32 lerp = BoneTable ? (baselerp * BoneTable[i]) : baselerp;
        const xQuat* q2 = has_pose2 ? &q2_base[i] : &kIdentQuat;
        const xVec3* t2 = advance_t2 ? &t2_base[i] : &kZeroTran;

        if (QuatDest && Quat1)
        {
            if (lerp <= 0.0f) QuatDest[i] = Quat1[i];
            else if (lerp >= 1.0f) QuatDest[i] = *q2;
            else quat_nlerp(&QuatDest[i], &Quat1[i], q2, lerp);
        }
        if (TranDest && Tran1)
        {
            if (lerp <= 0.0f)
            {
                TranDest[i] = Tran1[i];
            }
            else if (lerp >= 1.0f)
            {
                TranDest[i] = *t2;
            }
            else
            {
                TranDest[i].x = Tran1[i].x + lerp * (t2->x - Tran1[i].x);
                TranDest[i].y = Tran1[i].y + lerp * (t2->y - Tran1[i].y);
                TranDest[i].z = Tran1[i].z + lerp * (t2->z - Tran1[i].z);
            }
        }
    }
}

void iAnimEval(void* RawData, float time, unsigned int flags, xVec3* tran, xQuat* quat)
{
    if (RawData)
    {
        iAnimEvalSKB((iAnimSKBHeader*)RawData, time, flags, tran, quat);
    }
}

void iAnimEvalSKB(iAnimSKBHeader* data, F32 time, U32 flags, xVec3* tran, xQuat* quat)
{
    if (!data || data->BoneCount == 0 || data->TimeCount == 0) return;

    U32 tcount = data->TimeCount;
    U32 bcount = data->BoneCount;
    iAnimSKBKey* keys = (iAnimSKBKey*)(data + 1);
    F32* times = (F32*)(keys + data->KeyCount);
    U16* offsets = (U16*)(times + tcount);

    if (tcount == 0) return;
    if (!(time >= 0.0f)) time = 0.0f;
    else if (time > times[tcount - 1]) time = times[tcount - 1];

    U32 tidx = (tcount - 1) % 4;
    while (tidx + 4 < tcount && times[tidx] < time)
    {
        tidx += 4;
    }
    while (tidx > 0 && time <= times[tidx])
    {
        tidx--;
    }

    offsets += tidx * bcount;
    if (flags & 0x1) bcount = 1;
    if (flags & 0x2)
    {
        if (bcount > 0) bcount--;
        offsets++;
    }
    if (bcount > IANIM_MAXBONES) bcount = IANIM_MAXBONES;

    const F32 qscale = 1.0f / 32767.0f;
    const F32 sx = data->Scale[0];
    const F32 sy = data->Scale[1];
    const F32 sz = data->Scale[2];

    if (tcount == 1)
    {
        for (U32 i = 0; i < bcount; ++i)
        {
            const iAnimSKBKey* k = &keys[i * 2];
            if (quat)
            {
                quat[i].v.x = (F32)k->Quat[0] * qscale;
                quat[i].v.y = (F32)k->Quat[1] * qscale;
                quat[i].v.z = (F32)k->Quat[2] * qscale;
                quat[i].s   = (F32)k->Quat[3] * qscale;
            }
            if (tran)
            {
                tran[i].x = sx * (F32)k->Tran[0];
                tran[i].y = sy * (F32)k->Tran[1];
                tran[i].z = sz * (F32)k->Tran[2];
            }
        }
        return;
    }

    U16 prev_ti0 = 0xFFFFu;
    U16 prev_ti1 = 0xFFFFu;
    F32 prev_lerp = 0.0f;
    F32 prev_omt_q = qscale;
    F32 prev_t_q = 0.0f;

    for (U32 i = 0; i < bcount; ++i)
    {
        U32 kidx = offsets[i];
        if (kidx + 1 >= data->KeyCount) kidx = (data->KeyCount >= 2) ? (data->KeyCount - 2) : 0;
        const iAnimSKBKey* k = &keys[kidx];
        const U16 ti0 = k[0].TimeIndex;
        const U16 ti1 = k[1].TimeIndex;

        F32 lerp;
        F32 omt_q;
        F32 t_q;
        if (ti0 == prev_ti0 && ti1 == prev_ti1)
        {
            lerp = prev_lerp;
            omt_q = prev_omt_q;
            t_q = prev_t_q;
        }
        else
        {
            F32 t0 = times[ti0];
            F32 t1 = times[ti1];
            F32 denom = t1 - t0;
            lerp = (denom > 1e-6f) ? ((time - t0) / denom) : 0.0f;
            if (lerp < 0.0f) lerp = 0.0f;
            else if (lerp > 1.0f) lerp = 1.0f;
            omt_q = (1.0f - lerp) * qscale;
            t_q = lerp * qscale;
            prev_ti0 = ti0;
            prev_ti1 = ti1;
            prev_lerp = lerp;
            prev_omt_q = omt_q;
            prev_t_q = t_q;
        }

        if (quat)
        {
            const S16 q0x = k[0].Quat[0], q0y = k[0].Quat[1], q0z = k[0].Quat[2], q0s = k[0].Quat[3];
            const S16 q1x = k[1].Quat[0], q1y = k[1].Quat[1], q1z = k[1].Quat[2], q1s = k[1].Quat[3];
            if (lerp <= 0.0f || (q0x == q1x && q0y == q1y && q0z == q1z && q0s == q1s))
            {
                quat[i].v.x = (F32)q0x * qscale;
                quat[i].v.y = (F32)q0y * qscale;
                quat[i].v.z = (F32)q0z * qscale;
                quat[i].s   = (F32)q0s * qscale;
            }
            else if (lerp >= 1.0f)
            {
                quat[i].v.x = (F32)q1x * qscale;
                quat[i].v.y = (F32)q1y * qscale;
                quat[i].v.z = (F32)q1z * qscale;
                quat[i].s   = (F32)q1s * qscale;
            }
            else
            {
                const F32 f0x = (F32)q0x, f0y = (F32)q0y, f0z = (F32)q0z, f0s = (F32)q0s;
                const F32 f1x = (F32)q1x, f1y = (F32)q1y, f1z = (F32)q1z, f1s = (F32)q1s;
                const F32 dot = f0x * f1x + f0y * f1y + f0z * f1z + f0s * f1s;
                const F32 bt_q = (dot < 0.0f) ? -t_q : t_q;
                const F32 x = omt_q * f0x + bt_q * f1x;
                const F32 y = omt_q * f0y + bt_q * f1y;
                const F32 z = omt_q * f0z + bt_q * f1z;
                const F32 s = omt_q * f0s + bt_q * f1s;
                const F32 len2 = x * x + y * y + z * z + s * s;
                if (len2 > 1e-12f)
                {
                    const F32 inv = psp_fast_inv_sqrt(len2);
                    quat[i].v.x = x * inv;
                    quat[i].v.y = y * inv;
                    quat[i].v.z = z * inv;
                    quat[i].s   = s * inv;
                }
                else
                {
                    quat[i].v.x = 0.0f; quat[i].v.y = 0.0f; quat[i].v.z = 0.0f; quat[i].s = 1.0f;
                }
            }
        }

        if (tran)
        {
            const S16 t0x = k[0].Tran[0], t0y = k[0].Tran[1], t0z = k[0].Tran[2];
            const F32 x0 = sx * (F32)t0x;
            const F32 y0 = sy * (F32)t0y;
            const F32 z0 = sz * (F32)t0z;
            if (lerp <= 0.0f || (t0x == k[1].Tran[0] && t0y == k[1].Tran[1] && t0z == k[1].Tran[2]))
            {
                tran[i].x = x0;
                tran[i].y = y0;
                tran[i].z = z0;
            }
            else if (lerp >= 1.0f)
            {
                tran[i].x = sx * (F32)k[1].Tran[0];
                tran[i].y = sy * (F32)k[1].Tran[1];
                tran[i].z = sz * (F32)k[1].Tran[2];
            }
            else
            {
                const F32 x1 = sx * (F32)k[1].Tran[0];
                const F32 y1 = sy * (F32)k[1].Tran[1];
                const F32 z1 = sz * (F32)k[1].Tran[2];
                tran[i].x = x0 + lerp * (x1 - x0);
                tran[i].y = y0 + lerp * (y1 - y0);
                tran[i].z = z0 + lerp * (z1 - z0);
            }
        }
    }
}

F32 iAnimDurationSKB(iAnimSKBHeader* data)
{
    if (!data || data->TimeCount == 0) return 0.0f;
    const iAnimSKBKey* keys = (const iAnimSKBKey*)(data + 1);
    const F32* times = (const F32*)(keys + data->KeyCount);
    return times[data->TimeCount - 1];
}

S32 _iAnimSKBExtractTranslate(iAnimSKBHeader* data, U32 bone, xVec3* tranArray, S32 maxTran)
{
    return (S32)psp_anim_skb_extract_translate<iAnimSKBHeader, iAnimSKBKey, xVec3>(
        data, (uint32_t)bone, tranArray, (int32_t)maxTran);
}

void _iAnimSKBAdjustTranslate(iAnimSKBHeader* data, U32 bone, F32* starttran, F32* endtran)
{
    psp_anim_skb_adjust_translate<iAnimSKBHeader, iAnimSKBKey>(
        data, (uint32_t)bone, starttran, endtran);
}

// ============================================================================
// iMorph
// ============================================================================
void iMorphOptimize(RpAtomic*, S32) {}
void iMorphRender(RpAtomic*, RwMatrix*, S16**, S16*, U32, F32) {}
void FastS16unpack(F32* dest, S16* v, S32 count, F32 scale)
{
    if (!dest || !v) return;
    for (S32 i = 0; i < count; ++i) dest[i] = (F32)v[i] * scale;
}
void FastS16weight2(F32* dest, S16** v_array, S16* weight, S32 count, F32 scale)
{
    if (!dest || !v_array || !weight) return;
    for (S32 i = 0; i < count; ++i)
    {
        F32 v0 = v_array[0] ? (F32)v_array[0][i] * (F32)weight[0] : 0.0f;
        F32 v1 = v_array[1] ? (F32)v_array[1][i] * (F32)weight[1] : 0.0f;
        dest[i] = (v0 + v1) * scale;
    }
}
void FastS16weight4(F32* dest, S16** v_array, S16* weight, S32 count, F32 scale)
{
    if (!dest || !v_array || !weight) return;
    for (S32 i = 0; i < count; ++i)
    {
        F32 acc = 0.0f;
        for (int k = 0; k < 4; ++k)
        {
            if (v_array[k]) acc += (F32)v_array[k][i] * (F32)weight[k];
        }
        dest[i] = acc * scale;
    }
}

// iModel* is implemented in iModel.cpp
// iEnv* is implemented in iEnv.cpp
// iCollide* / iCollideFast* are implemented in iCollide.cpp

// ============================================================================
// iLight
// ============================================================================
RpWorld* gLightWorld = NULL;
void iLightInit(RpWorld* world) { gLightWorld = world; }
iLight* iLightCreate(iLight* light, U32 type)
{
    if (light)
    {
        memset(light, 0, sizeof(*light));
        light->type = type;
    }
    return light;
}
void iLightModify(iLight*, U32) {}
void iLightSetColor(iLight* light, _xFColor* col)
{
    if (light && col) light->color = *col;
}
void iLightSetPos(iLight* light, xVec3* pos)
{
    if (light && pos) light->sph.center = *pos;
}
void iLightDestroy(iLight*) {}
void iLightEnv(iLight*, S32) {}

// ============================================================================
// iDraw / iFX / iScrFX
// ============================================================================
void iDrawSetFBMSK(U32 abgr)
{
    psp_gu_set_fbmsk(abgr);
}
void iDrawBegin() {}
void iDrawEnd() {}
RxPipeline* iFXanimUVCreatePipe() { return psp_rw_get_anim_uv_pipeline(); }

void iScrFxInit() {}
void iScrFxBegin() {}
void iScrFxEnd() {}
void iScrFxDrawBox(F32 x0, F32 y0, F32 x1, F32 y1, U8 r, U8 g, U8 b, U8 a)
{
    if (a == 0) return;

    void* prev_tex = NULL;
    void* prev_ztest = NULL;
    void* prev_zwrite = NULL;
    void* prev_valpha = NULL;
    void* prev_src = NULL;
    void* prev_dst = NULL;
    RwRenderStateGet(rwRENDERSTATETEXTURERASTER, &prev_tex);
    RwRenderStateGet(rwRENDERSTATEZTESTENABLE, &prev_ztest);
    RwRenderStateGet(rwRENDERSTATEZWRITEENABLE, &prev_zwrite);
    RwRenderStateGet(rwRENDERSTATEVERTEXALPHAENABLE, &prev_valpha);
    RwRenderStateGet(rwRENDERSTATESRCBLEND, &prev_src);
    RwRenderStateGet(rwRENDERSTATEDESTBLEND, &prev_dst);

    RwRenderStateSet(rwRENDERSTATETEXTURERASTER, NULL);
    RwRenderStateSet(rwRENDERSTATEZTESTENABLE, (void*)FALSE);
    RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void*)FALSE);
    RwRenderStateSet(rwRENDERSTATEVERTEXALPHAENABLE, (void*)TRUE);
    RwRenderStateSet(rwRENDERSTATESRCBLEND, (void*)rwBLENDSRCALPHA);
    RwRenderStateSet(rwRENDERSTATEDESTBLEND, (void*)rwBLENDINVSRCALPHA);

    RwIm2DVertex verts[4];
    memset(verts, 0, sizeof(verts));
    const F32 xs[4] = { x0, x1, x1, x0 };
    const F32 ys[4] = { y0, y0, y1, y1 };
    for (int i = 0; i < 4; ++i)
    {
        verts[i].x = xs[i];
        verts[i].y = ys[i];
        verts[i].z = 0.0f;
        verts[i].emissiveColor.red = r;
        verts[i].emissiveColor.green = g;
        verts[i].emissiveColor.blue = b;
        verts[i].emissiveColor.alpha = a;
    }
    RwIm2DRenderPrimitive(rwPRIMTYPETRIFAN, verts, 4);

    RwRenderStateSet(rwRENDERSTATETEXTURERASTER, prev_tex);
    RwRenderStateSet(rwRENDERSTATEZTESTENABLE, prev_ztest);
    RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, prev_zwrite);
    RwRenderStateSet(rwRENDERSTATEVERTEXALPHAENABLE, prev_valpha);
    RwRenderStateSet(rwRENDERSTATESRCBLEND, prev_src);
    RwRenderStateSet(rwRENDERSTATEDESTBLEND, prev_dst);
}
void iCameraMotionBlurActivate(U32) {}
void iCameraSetBlurriness(F32) {}
void iScrFxCameraCreated(RwCamera*) {}
void iScrFxCameraEndScene(RwCamera*) {}
void iScrFxPostCameraEnd(RwCamera*) {}
RwRaster* FBMBlur_DebugIntervention(RwCamera*, RwRaster* ras) { return ras; }
S32 iScrFxMotionBlurOpen(RwCamera*) { return 0; }
S32 iScrFxCameraDestroyed(RwCamera*) { return 0; }
void iScrFxMotionBlurRender(RwCamera*, U32) {}
void GCMB_MakeFrameBufferCopy(const RwCamera*) {}
void GCMB_KillFrameBufferCopy() {}
void GCMB_SiphonFrameBuffer(const RwCamera*) {}

// ============================================================================
// iFMV
// ============================================================================
void* iFMV::mXFBs[2] = { NULL, NULL };
void* iFMV::mCurrentFrameBuffer = NULL;
_GXRenderModeObj* iFMV::mRenderMode = NULL;
U8 iFMV::mFirstFrame = 0;

void iFMV::InitDisplay(_GXRenderModeObj*) {}
void iFMV::InitGX() {}
void iFMV::InitVI() {}
void iFMV::Suspend() {}
void iFMV::Resume() {}
void* iFMVmalloc(size_t size) { return platform_allocate(size ? size : 1); }
void iFMVfree(void* mem) { platform_free(mem); }
// iFMVPlay() implemented in Core/psp/iFMV.cpp (hardware sceJpeg + audioMeHold).

// ============================================================================
// iCutscene (PSP file streaming + embedded RW model / JDeltaModel loader)
// ============================================================================
static inline U32 ics_align(U32 val, U32 alignment)
{
    return (val + (alignment - 1U)) & ~(alignment - 1U);
}

void iCSSoundSetup(xCutscene* csn)
{
    if (!csn || !csn->Play) return;
    xCutsceneData* data = (xCutsceneData*)(csn->Play + 1);
    U32 numData = csn->Play->NumData;
    for (U32 dataIndex = 0; dataIndex < numData; ++dataIndex)
    {
        if (data->DataType == XCUTSCENEDATA_TYPE_SOUND)
        {
            if (csn->SndNumChannel >= 2) break;
            csn->SndAssetID[csn->SndNumChannel] = data->AssetID;
            csn->SndNumChannel++;
        }
        data = (xCutsceneData*)((U8*)data + ics_align(data->ChunkSize, 16U) + sizeof(xCutsceneData));
    }
}

void* iCSSoundGetData(xSndVoiceInfo* vp, U32* size)
{
    if (size) *size = 0;
    xCutscene* csn = xCutscene_CurrentCutscene();
    if (!csn || !vp || !csn->Play) return NULL;

    S32 sndChannelIndex = -1;
    U32 sndChannelReq = 0;
    for (U32 ch = 0; ch < csn->SndNumChannel; ++ch)
    {
        if (csn->SndAssetID[ch] == vp->assetID)
        {
            sndChannelIndex = (S32)ch;
            sndChannelReq = csn->SndChannelReq[ch];
        }
    }
    if (sndChannelIndex == -1) return NULL;

    U32 numData = 0;
    xCutsceneData* data = NULL;
    if (!csn->Waiting && csn->Stream && csn->Stream->ChunkIndex == sndChannelReq)
    {
        numData = csn->Stream->NumData;
        data = (xCutsceneData*)(csn->Stream + 1);
    }
    else
    {
        numData = csn->Play->NumData;
        data = (xCutsceneData*)(csn->Play + 1);
        if (csn->SndChannelReq[sndChannelIndex] != csn->Play->ChunkIndex)
        {
            csn->SndChannelReq[sndChannelIndex] = csn->Play->ChunkIndex;
        }
    }

    void* retdata = NULL;
    U32 retSize = 0;
    S32 curCh = 0;
    for (U32 i = 0; i < numData; ++i)
    {
        if (data->DataType == XCUTSCENEDATA_TYPE_SOUND)
        {
            if (!retdata)
            {
                retdata = (void*)(data + 1);
                retSize = data->ChunkSize;
            }
            if (sndChannelIndex == curCh)
            {
                retdata = (void*)(data + 1);
                retSize = data->ChunkSize;
                break;
            }
            curCh++;
        }
        data = (xCutsceneData*)((U8*)data + ics_align(data->ChunkSize, 16U) + sizeof(xCutsceneData));
    }
    if (!retdata) return NULL;

    while (((uintptr_t)retdata & 0x1FU) && retSize >= 16U)
    {
        retdata = (void*)((U8*)retdata + 16U);
        retSize -= 16U;
    }
    if (size) *size = retSize;
    csn->SndChannelReq[sndChannelIndex]++;
    return retdata;
}

static xCutscene* s_failed_read_csn;
static bool s_csn_trace;
static bool s_csn_real_clock;
static PspCutsceneClock s_csn_clock = {};
static uint64_t s_csn_start_us;
static unsigned s_csn_updates, s_csn_wait_frames;

extern "C" void psp_cutscene_clock_reset(void) { s_csn_clock.reset(); }

S32 psp_cutscene_update(xCutscene* csn, F32 dt)
{
    const uint64_t now = platform_time_us();
    if (s_csn_real_clock)
    {
        dt = s_csn_clock.step(now, platform_resume_generation());
        // The engine advances at most one time chunk per call. Never evaluate
        // animation outside the data it has loaded, including after a long I/O
        // stall. Its existing bad-read pause stops the sound at that boundary.
        if (csn->PlaybackSpeed > 0.0f)
        {
            F32 end = csn->Play->EndTime;
            if (!csn->Waiting && csn->Stream && csn->Stream->ChunkIndex == csn->PlayIndex + 1U)
                end = csn->Stream->EndTime;
            F32 available = end - csn->Time + 0.00001f;
            if (available < 0.00001f) available = 0.00001f;
            if (dt * csn->PlaybackSpeed > available) dt = available / csn->PlaybackSpeed;
        }
    }
    if (!s_csn_trace) return xCutscene_Update(csn, dt);
    if (!s_csn_updates) s_csn_start_us = now;
    if (csn->BadReadPause || csn->Waiting) ++s_csn_wait_frames;
    const S32 result = xCutscene_Update(csn, dt);
    if (s_csn_trace && (s_csn_updates % 300U == 0U || !result))
        platform_log("CutsceneTime: aid=%08X frame=%u wall_ms=%u time_ms=%u dt_us=%u speed=%.3f chunk=%u waiting=%u badpause=%u wait_frames=%u",
                     (unsigned)csn->Info->AssetID, s_csn_updates,
                     (unsigned)((now - s_csn_start_us) / 1000ULL),
                     (unsigned)(csn->Time * 1000.0f), (unsigned)(dt * 1000000.0f),
                     csn->PlaybackSpeed, csn->PlayIndex, csn->Waiting,
                     csn->BadReadPause, s_csn_wait_frames);
    ++s_csn_updates;
    return result;
}

extern "C" int psp_cutscene_read_failed(void* csn)
{
    return csn && csn == s_failed_read_csn;
}

static void ics_read_failure(xCutscene* csn)
{
    s_failed_read_csn = csn;
    csn->Waiting = 0;
    platform_log("iCSFileAsyncRead: failed aid=0x%08X key=%d; aborting cutscene",
                 (unsigned)csn->Info->AssetID, (int)csn->File.ps.asynckey);
}

static void iCSAsyncReadCB(tag_xFile* file)
{
    if (!file) return;
    // The worker already advances the native cursor and ps.offset; no extra seek.
    // This callback runs in the game thread, after the complete buffer is visible.
    xCutscene* csn = xCutscene_CurrentCutscene();
    if (!csn || &csn->File != file) return;
    if (iFileReadAsyncStatus(file->ps.asynckey, NULL) != IFILE_RDSTAT_DONE)
        ics_read_failure(csn);
    else csn->Waiting = 0;
}

U32 iCSFileOpen(xCutscene* csn)
{
    if (!csn || !csn->Info) return 0;
    s_failed_read_csn = NULL;
    s_csn_updates = s_csn_wait_frames = 0;
    s_csn_clock.reset();
    FILE* legacy_clock = fopen("cutsceneclock-off.txt", "rb");
    s_csn_real_clock = legacy_clock == NULL;
    if (legacy_clock) fclose(legacy_clock);
    FILE* trace = fopen("cutscenetrace.txt", "rb");
    s_csn_trace = trace != NULL;
    if (trace) fclose(trace);

    st_PKR_ASSET_TOCINFO ainfo;
    memset(&ainfo, 0, sizeof(ainfo));
    if (!xSTGetAssetInfo(csn->Info->AssetID, &ainfo))
    {
        platform_log("iCSFileOpen: miss asset 0x%08X", (unsigned)csn->Info->AssetID);
        return 0;
    }

    const char* filename = xST_xAssetID_HIPFullPath(csn->Info->AssetID);
    if (!filename || !filename[0])
    {
        platform_log("iCSFileOpen: empty path for 0x%08X", (unsigned)csn->Info->AssetID);
        return 0;
    }

    if (iFileOpen(filename, IFILE_OPEN_READ, &csn->File) != 0)
    {
        platform_log("iCSFileOpen: failed to open '%s' for 0x%08X", filename, (unsigned)csn->Info->AssetID);
        return 0;
    }

    U32 headerskip = ics_align(csn->Info->HeaderSize, 2048U);
    S32 fileOff = (S32)(headerskip + (ainfo.sector << 5) + ainfo.plus_offset);
    if (iFileSeek(&csn->File, fileOff, IFILE_SEEK_SET) < 0)
    {
        platform_log("iCSFileOpen: seek failed off=%d for '%s'", (int)fileOff, filename);
        iFileClose(&csn->File);
        return 0;
    }

    csn->File.ps.asynckey = -1;
    platform_log("iCSFileOpen: aid=0x%08X file='%s' off=%d numData=%u numTime=%u maxModel=%u even=%u odd=%u",
                 (unsigned)csn->Info->AssetID, filename, (int)fileOff,
                 (unsigned)csn->Info->NumData, (unsigned)csn->Info->NumTime,
                 (unsigned)csn->Info->MaxModel, (unsigned)csn->Info->MaxBufEven,
                 (unsigned)csn->Info->MaxBufOdd);
    return 1;
}

void iCSFileAsyncRead(xCutscene* csn, void* dest, U32 size)
{
    if (!csn || !dest) return;
    if (size == 0)
    {
        csn->Waiting = 0;
        return;
    }
    csn->Waiting = 1;
    if (iFileReadAsync(&csn->File, dest, size, iCSAsyncReadCB, 0) < 0)
        ics_read_failure(csn);
}

void iCSFileAsyncSkip(xCutscene* csn, U32 amount)
{
    if (!csn) return;
    if (amount > 0)
    {
        iFileSeek(&csn->File, (S32)amount, IFILE_SEEK_CUR);
    }
    // Synchronous seek on PSP: never leave csn->Waiting latched to 1.
    csn->Waiting = 0;
}

void iCSFileClose(xCutscene* csn)
{
    if (!csn) return;
    // Close is a per-file cancellation barrier; do not cancel HIP/HOP jobs.
    iFileClose(&csn->File);
    csn->Waiting = 0;
    if (s_failed_read_csn == csn) s_failed_read_csn = NULL;
    csn->Opened = 0;
}

extern "C" int psp_cutscene_is_active(void)
{
    xCutscene* csn = xCutscene_CurrentCutscene();
    return (csn && csn->Ready != 0) ? 1 : 0;
}

extern "C" int psp_talkbox_is_active(void);

extern "C" int psp_camera_is_convers(void)
{
    // Scripted zCamMarker shots (e.g. MNU3 title screen) also set zCameraGetConvers()=1.
    // Only drop near_z to 0.05m during actual dialogue so outdoor zCamMarker shots keep
    // 16-bit Z precision (near_z >= 0.35m) and avoid Z-fighting on MNU3's pineapple door.
    return (zCameraGetConvers() != 0 && psp_talkbox_is_active() != 0) ? 1 : 0;
}

S32 iCSLoadStep(xCutscene* csn)
{
    if (!csn || !csn->Info) return 1;

    if (csn->Waiting || psp_cutscene_read_failed(csn)) return 0;

    if (csn->DataLoading >= 0)
    {
        U32 skipAccum = 0;
        while (csn->DataLoading < (S32)csn->Info->NumData)
        {
            xCutsceneData* item = &csn->Data[csn->DataLoading];
            U32 dtype = item->DataType & 0x0FFFFFFFU;
            void* foundModel = NULL;
            if (dtype != XCUTSCENEDATA_TYPE_JDELTAMODEL)
            {
                U32 tmpSize = 0;
                foundModel = xSTFindAsset(item->AssetID, &tmpSize);
            }

            if (foundModel || item->ChunkSize == 0)
            {
                item->DataPtr = foundModel;
                skipAccum += ics_align(item->ChunkSize, 2048U);
                csn->DataLoading++;
            }
            else
            {
                if (skipAccum)
                {
                    iCSFileAsyncSkip(csn, skipAccum);
                    skipAccum = 0;
                }

                if (csn->GotData)
                {
                    if (dtype == XCUTSCENEDATA_TYPE_JDELTAMODEL)
                    {
                        item->DataPtr = RwMalloc(item->ChunkSize);
                        if (item->DataPtr)
                        {
                            memcpy(item->DataPtr, csn->AlignBuf, item->ChunkSize);
                        }
                    }
                    else
                    {
                        item->DataPtr = iModelFileNew(csn->AlignBuf, item->ChunkSize);
                    }
                    item->DataType |= 0x80000000U;
                    csn->DataLoading++;
                    csn->GotData = 0;
                }
                else
                {
                    iCSFileAsyncRead(csn, csn->AlignBuf, ics_align(item->ChunkSize, 2048U));
                    csn->GotData = 1;
                    return 0;
                }
            }
        }

        if (skipAccum)
        {
            iCSFileAsyncSkip(csn, skipAccum);
        }
        csn->DataLoading = -1;
    }

    if (csn->DataLoading == -1)
    {
        if (csn->GotData)
        {
            iCSSoundSetup(csn);
            if (csn->SndNumChannel != 0)
            {
                xSndPauseAll(1, 1);
                xSndUpdate();
                if (csn->SndNumChannel == 2)
                {
                    csn->SndHandle[0] = xSndPlay(csn->SndAssetID[0], 0.9f, -99999.0f, 255, 0x200, 0,
                                                 SND_CAT_CUTSCENE, 0.0f);
                    csn->SndHandle[1] = xSndPlay(csn->SndAssetID[1], 0.9f, -99999.0f, 255, 0x200, 0,
                                                 SND_CAT_CUTSCENE, 0.0f);
                }
                else
                {
                    csn->SndHandle[0] = xSndPlay(csn->SndAssetID[0], 0.9f, -99999.0f, 255, 0x200, 0,
                                                 SND_CAT_CUTSCENE, 0.0f);
                    csn->SndHandle[1] = 0;
                }
            }
            csn->GotData = 0;
            csn->DataLoading = -2;
        }
        else
        {
            U32 playSize = csn->TimeChunkOffs[1] - csn->TimeChunkOffs[0];
            iCSFileAsyncRead(csn, csn->Play, playSize);
            csn->GotData = 1;
            return 0;
        }
    }

    if (csn->DataLoading == -2)
    {
        if (csn->Info->NumTime > 1)
        {
            U32 streamSize = csn->TimeChunkOffs[2] - csn->TimeChunkOffs[1];
            iCSFileAsyncRead(csn, csn->Stream, streamSize);
        }
        csn->DataLoading = -3;
    }

    csn->Ready = 1;
    platform_log("iCSLoadStep: ready aid=0x%08X sndCh=%u t0=[%.2f..%.2f] numData0=%u",
                 (unsigned)csn->Info->AssetID, (unsigned)csn->SndNumChannel,
                 csn->Play ? csn->Play->StartTime : 0.0f,
                 csn->Play ? csn->Play->EndTime : 0.0f,
                 csn->Play ? (unsigned)csn->Play->NumData : 0U);
    return 1;
}

// ============================================================================
// iTRC (ROMFont / iTRCDisk / ResetButton)
// ============================================================================
namespace ROMFont
{
OSFontHeader* mFontData = NULL;
void* mXFBs[2] = { NULL, NULL };
void* mCurrentFrameBuffer = NULL;
GXRenderModeObj* mRenderMode = NULL;
bool mFirstFrame = true;

BOOL Init() { return TRUE; }
void InitDisplay(_GXRenderModeObj*) {}
void InitGX() {}
void InitVI() {}
void RenderBegin() {}
void RenderEnd() {}
void SwapBuffers() {}
void DrawCell(S32, S32, S32, S32) {}
void LoadSheet(void*) {}
S32 DrawString(S32, S32, char*) { return 0; }
S32 GetWidth(char*) { return 0; }
void DrawTextBox(S32, S32, S32, S32, char*) {}
} // namespace ROMFont

namespace iTRCDisk
{
char mMessage[256] = "";
void (*mSndSuspend)() = NULL;
void (*mSndResume)() = NULL;
void (*mPadStopRumbling)() = NULL;
void (*mSndKill)() = NULL;
void (*mMovieSuspendFunction)() = NULL;
void (*mMovieResumeFunction)() = NULL;

void SetPadStopRumblingFunction(void (*fn)(void)) { mPadStopRumbling = fn; }
void SetSndSuspendFunction(void (*fn)(void)) { mSndSuspend = fn; }
void SetSndResumeFunction(void (*fn)(void)) { mSndResume = fn; }
void SetSndKillFunction(void (*fn)(void)) { mSndKill = fn; }
void SetMovieSuspendFunction(void (*fn)(void)) { mMovieSuspendFunction = fn; }
void SetMovieResumeFunction(void (*fn)(void)) { mMovieResumeFunction = fn; }
bool CheckDVDAndResetState() { return false; }
void Init() { mMessage[0] = '\0'; }
void ResetMessage() { mMessage[0] = '\0'; }
void DisplayErrorMessage() {}
S32 SetDVDState() { return 0; }
void SetErrorMessage(const char* msg)
{
    if (msg)
    {
        strncpy(mMessage, msg, sizeof(mMessage) - 1);
        mMessage[sizeof(mMessage) - 1] = '\0';
    }
}
bool IsDiskIDed() { return true; }
} // namespace iTRCDisk

namespace ResetButton
{
bool mResetEnabled = false;
BOOL mWasResetButtonPressed = FALSE;
void (*mSndKill)() = NULL;

void EnableReset() { mResetEnabled = true; }
void DisableReset() { mResetEnabled = false; }
void SetSndKillFunction(void (*func)()) { mSndKill = func; }
void CheckResetButton() {}
} // namespace ResetButton
