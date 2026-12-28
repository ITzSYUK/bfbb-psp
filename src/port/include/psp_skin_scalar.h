#ifndef BFBB_PSP_SKIN_SCALAR_H
#define BFBB_PSP_SKIN_SCALAR_H

// Affine 4x3 bone matrix and skinning math with optional safe 16B-aligned Allegrex VFPU
// acceleration (lv.q / sv.q, separate M000/M100/M200 banks, R003/R103 reset before vmmul.q).
// Falls back cleanly to scalar MIPS FPU when vfpu-off.txt is active, on unaligned inputs,
// or on host builds.

#include "psp_vfpu.h"

template <typename RwMatT, typename PspMatT>
inline void psp_rwmat_to_psp_scalar(const RwMatT& src, PspMatT& dst)
{
    dst.x.x = src.right.x; dst.x.y = src.right.y; dst.x.z = src.right.z; dst.x.w = 0.0f;
    dst.y.x = src.up.x;    dst.y.y = src.up.y;    dst.y.z = src.up.z;    dst.y.w = 0.0f;
    dst.z.x = src.at.x;    dst.z.y = src.at.y;    dst.z.z = src.at.z;    dst.z.w = 0.0f;
    dst.w.x = src.pos.x;   dst.w.y = src.pos.y;   dst.w.z = src.pos.z;   dst.w.w = 1.0f;
}

template <typename PspMatT>
inline void psp_mat4_identity_scalar(PspMatT& dst)
{
    dst.x.x = 1.0f; dst.x.y = 0.0f; dst.x.z = 0.0f; dst.x.w = 0.0f;
    dst.y.x = 0.0f; dst.y.y = 1.0f; dst.y.z = 0.0f; dst.y.w = 0.0f;
    dst.z.x = 0.0f; dst.z.y = 0.0f; dst.z.z = 1.0f; dst.z.w = 0.0f;
    dst.w.x = 0.0f; dst.w.y = 0.0f; dst.w.z = 0.0f; dst.w.w = 1.0f;
}

// Compute dst = a * b where columns are (right, up, at, pos) and bottom row is (0, 0, 0, 1).
template <typename RwMatT, typename PspMatT>
inline void psp_mul_rw_rw_to_psp(const RwMatT& a, const RwMatT& b, PspMatT& dst)
{
#if BFBB_HAS_PSP_VFPU
    if (g_psp_vfpu_enabled && sizeof(RwMatT) == 64u && sizeof(PspMatT) == 64u &&
        psp_is_aligned16(&a) && psp_is_aligned16(&b) && psp_is_aligned16(&dst))
    {
        psp_vfpu_mul_rw_rw_to_psp_raw(&a, &b, &dst);
        return;
    }
#endif
    const float arx = a.right.x, ary = a.right.y, arz = a.right.z;
    const float aux = a.up.x,    auy = a.up.y,    auz = a.up.z;
    const float aax = a.at.x,    aay = a.at.y,    aaz = a.at.z;
    const float apx = a.pos.x,   apy = a.pos.y,   apz = a.pos.z;

    dst.x.x = arx * b.right.x + aux * b.right.y + aax * b.right.z;
    dst.x.y = ary * b.right.x + auy * b.right.y + aay * b.right.z;
    dst.x.z = arz * b.right.x + auz * b.right.y + aaz * b.right.z;
    dst.x.w = 0.0f;

    dst.y.x = arx * b.up.x + aux * b.up.y + aax * b.up.z;
    dst.y.y = ary * b.up.x + auy * b.up.y + aay * b.up.z;
    dst.y.z = arz * b.up.x + auz * b.up.y + aaz * b.up.z;
    dst.y.w = 0.0f;

    dst.z.x = arx * b.at.x + aux * b.at.y + aax * b.at.z;
    dst.z.y = ary * b.at.x + auy * b.at.y + aay * b.at.z;
    dst.z.z = arz * b.at.x + auz * b.at.y + aaz * b.at.z;
    dst.z.w = 0.0f;

    dst.w.x = arx * b.pos.x + aux * b.pos.y + aax * b.pos.z + apx;
    dst.w.y = ary * b.pos.x + auy * b.pos.y + aay * b.pos.z + apy;
    dst.w.z = arz * b.pos.x + auz * b.pos.y + aaz * b.pos.z + apz;
    dst.w.w = 1.0f;
}

// Compute dst = m * b where m is RwMatrix and b is already an affine ScePspFMatrix4.
template <typename RwMatT, typename PspMatT>
inline void psp_mul_rw_psp_to_psp(const RwMatT& m, const PspMatT& b, PspMatT& dst)
{
#if BFBB_HAS_PSP_VFPU
    if (g_psp_vfpu_enabled && sizeof(RwMatT) == 64u && sizeof(PspMatT) == 64u &&
        psp_is_aligned16(&m) && psp_is_aligned16(&b) && psp_is_aligned16(&dst))
    {
        psp_vfpu_mul_rw_psp_to_psp_raw(&m, &b, &dst);
        return;
    }
#endif
    const float mrx = m.right.x, mry = m.right.y, mrz = m.right.z;
    const float mux = m.up.x,    muy = m.up.y,    muz = m.up.z;
    const float max = m.at.x,    may = m.at.y,    maz = m.at.z;
    const float mpx = m.pos.x,   mpy = m.pos.y,   mpz = m.pos.z;

    dst.x.x = mrx * b.x.x + mux * b.x.y + max * b.x.z;
    dst.x.y = mry * b.x.x + muy * b.x.y + may * b.x.z;
    dst.x.z = mrz * b.x.x + muz * b.x.y + maz * b.x.z;
    dst.x.w = 0.0f;

    dst.y.x = mrx * b.y.x + mux * b.y.y + max * b.y.z;
    dst.y.y = mry * b.y.x + muy * b.y.y + may * b.y.z;
    dst.y.z = mrz * b.y.x + muz * b.y.y + maz * b.y.z;
    dst.y.w = 0.0f;

    dst.z.x = mrx * b.z.x + mux * b.z.y + max * b.z.z;
    dst.z.y = mry * b.z.x + muy * b.z.y + may * b.z.z;
    dst.z.z = mrz * b.z.x + muz * b.z.y + maz * b.z.z;
    dst.z.w = 0.0f;

    dst.w.x = mrx * b.w.x + mux * b.w.y + max * b.w.z + mpx;
    dst.w.y = mry * b.w.x + muy * b.w.y + may * b.w.z + mpy;
    dst.w.z = mrz * b.w.x + muz * b.w.y + maz * b.w.z + mpz;
    dst.w.w = 1.0f;
}

template <typename PspMatT>
inline void psp_skin_xform_point(const PspMatT& m, float px, float py, float pz,
                                 float& ox, float& oy, float& oz)
{
    ox = m.x.x * px + m.y.x * py + m.z.x * pz + m.w.x;
    oy = m.x.y * px + m.y.y * py + m.z.y * pz + m.w.y;
    oz = m.x.z * px + m.y.z * py + m.z.z * pz + m.w.z;
}

#endif
