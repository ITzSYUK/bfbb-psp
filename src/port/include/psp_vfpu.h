#ifndef BFBB_PSP_VFPU_H
#define BFBB_PSP_VFPU_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Safe Allegrex VFPU math for physical PSP-3000 hardware.
// Hard hardware rules enforced throughout this header:
//   - NEVER emit ulv.q / lvl.q / lvr.q / usv.q (always guard 16-byte alignment and use lv.q / sv.q).
//   - NEVER emit vcmp -> mfvc (export float4 results via sv.q and test IEEE-754 sign bits in GPR).
//   - NEVER alias vd with vs or vt in vmmul.q (strictly separate M000, M100, M200 banks).
//   - ALWAYS overwrite row 3 of RwMatrix/xMat4x3 (R003/R103) via vzero.t + vone.s before vmmul.q
//     so non-float flags/pad bits (including NaN patterns) never contaminate arithmetic.
//   - Full scalar C++98 fallback on host/ASan/UBSan, unaligned inputs, or when vfpu-off.txt is set.

#ifdef __cplusplus
extern "C" {
#endif

extern int g_psp_vfpu_enabled;
void psp_vfpu_configure(int enable);
int psp_vfpu_self_test(float* out_max_err);
int psp_vfpu_xmat4x3_mul(void* o, const void* a, const void* b);

#ifdef __cplusplus
}
#endif

#if defined(PSP) && defined(__mips__) && !defined(BFBB_DISABLE_VFPU)
#define BFBB_HAS_PSP_VFPU 1
#else
#define BFBB_HAS_PSP_VFPU 0
#endif

// 16-byte aligned 4-plane SoA packet (7 x float4 = 112 B) for 4-wide AABB culling.
// Lane order across the codebase: 0=near(plane 0), 1=left(plane 2), 2=right(plane 3), 3=top(plane 4).
struct PspSimdPlane4
{
    float px[4];
    float py[4];
    float pz[4];
    float pd[4];
    float ax[4];
    float ay[4];
    float az[4];
} __attribute__((aligned(16)));

typedef char psp_simd_plane4_size_ok[(sizeof(PspSimdPlane4) == 112u) ? 1 : -1];

#ifdef __cplusplus

static inline bool psp_is_aligned16(const void* p)
{
    return (((uintptr_t)p) & 15u) == 0u;
}

static inline uint32_t psp_float_sign_bit(float x)
{
    uint32_t u = 0u;
    memcpy(&u, &x, sizeof(u));
    return u & 0x80000000u;
}

template <typename FastPlaneT>
static inline void psp_pack_simd_plane4(PspSimdPlane4& out, const FastPlaneT planes[6])
{
    static const int kIdx[4] = { 0, 2, 3, 4 };
    for (int i = 0; i < 4; ++i)
    {
        const FastPlaneT& p = planes[kIdx[i]];
        out.px[i] = p.x;
        out.py[i] = p.y;
        out.pz[i] = p.z;
        out.pd[i] = p.d;
        out.ax[i] = p.ax;
        out.ay[i] = p.ay;
        out.az[i] = p.az;
    }
}

#if BFBB_HAS_PSP_VFPU

// Column-vector 4x3 affine matrix multiply: dst = a * b (both inputs are 16B-aligned RwMatrix-layout,
// bottom row implicitly (0, 0, 0, 1); dst is 16B-aligned ScePspFMatrix4).
static inline void psp_vfpu_mul_rw_rw_to_psp_raw(const void* a, const void* b, void* dst)
{
    __asm__ __volatile__(
        "lv.q C000, 0(%0)\n\t"
        "lv.q C010, 16(%0)\n\t"
        "lv.q C020, 32(%0)\n\t"
        "lv.q C030, 48(%0)\n\t"
        "vzero.t R003\n\t"
        "vone.s S033\n\t"
        "lv.q C100, 0(%1)\n\t"
        "lv.q C110, 16(%1)\n\t"
        "lv.q C120, 32(%1)\n\t"
        "lv.q C130, 48(%1)\n\t"
        "vzero.t R103\n\t"
        "vone.s S133\n\t"
        "vmmul.q M200, M000, M100\n\t"
        "sv.q C200, 0(%2)\n\t"
        "sv.q C210, 16(%2)\n\t"
        "sv.q C220, 32(%2)\n\t"
        "sv.q C230, 48(%2)\n\t"
        :
        : "r"(a), "r"(b), "r"(dst)
        : "memory");
}

// Column-vector 4x3 affine matrix multiply: dst = a * b where a is 16B-aligned RwMatrix-layout
// and b is already a clean 16B-aligned affine ScePspFMatrix4 (bottom row already (0, 0, 0, 1)).
static inline void psp_vfpu_mul_rw_psp_to_psp_raw(const void* a, const void* b, void* dst)
{
    __asm__ __volatile__(
        "lv.q C000, 0(%0)\n\t"
        "lv.q C010, 16(%0)\n\t"
        "lv.q C020, 32(%0)\n\t"
        "lv.q C030, 48(%0)\n\t"
        "vzero.t R003\n\t"
        "vone.s S033\n\t"
        "lv.q C100, 0(%1)\n\t"
        "lv.q C110, 16(%1)\n\t"
        "lv.q C120, 32(%1)\n\t"
        "lv.q C130, 48(%1)\n\t"
        "vmmul.q M200, M000, M100\n\t"
        "sv.q C200, 0(%2)\n\t"
        "sv.q C210, 16(%2)\n\t"
        "sv.q C220, 32(%2)\n\t"
        "sv.q C230, 48(%2)\n\t"
        :
        : "r"(a), "r"(b), "r"(dst)
        : "memory");
}

static inline void psp_vfpu_load_aabb4_planes(const PspSimdPlane4* p4)
{
    __asm__ __volatile__(
        "lv.q C000, 0(%0)\n\t"
        "lv.q C010, 16(%0)\n\t"
        "lv.q C020, 32(%0)\n\t"
        "lv.q C030, 48(%0)\n\t"
        "lv.q C300, 64(%0)\n\t"
        "lv.q C310, 80(%0)\n\t"
        "lv.q C320, 96(%0)\n\t"
        :
        : "r"(p4)
        : "memory");
}

static inline void psp_vfpu_eval_aabb4_loaded_raw(float cx, float cy, float cz,
                                                  float ex, float ey, float ez,
                                                  uint32_t out_cpr[4], uint32_t out_cmr[4])
{
    __asm__ __volatile__(
        "mtv %0, S200\n\t"
        "mtv %1, S201\n\t"
        "mtv %2, S202\n\t"
        "vscl.q C100, C000, S200\n\t"
        "vscl.q C110, C010, S201\n\t"
        "vadd.q C100, C100, C110\n\t"
        "vscl.q C120, C020, S202\n\t"
        "vadd.q C100, C100, C120\n\t"
        "vadd.q C100, C100, C030\n\t"
        "mtv %3, S200\n\t"
        "mtv %4, S201\n\t"
        "mtv %5, S202\n\t"
        "vscl.q C110, C300, S200\n\t"
        "vscl.q C120, C310, S201\n\t"
        "vadd.q C110, C110, C120\n\t"
        "vscl.q C130, C320, S202\n\t"
        "vadd.q C110, C110, C130\n\t"
        "vadd.q C120, C100, C110\n\t"
        "vsub.q C130, C100, C110\n\t"
        "sv.q C120, 0(%6)\n\t"
        "sv.q C130, 0(%7)\n\t"
        :
        : "r"(cx), "r"(cy), "r"(cz), "r"(ex), "r"(ey), "r"(ez),
          "r"(out_cpr), "r"(out_cmr)
        : "memory");
}

static inline void psp_vfpu_eval_aabb4_raw(const PspSimdPlane4* p4,
                                           float cx, float cy, float cz,
                                           float ex, float ey, float ez,
                                           uint32_t out_cpr[4], uint32_t out_cmr[4])
{
    psp_vfpu_load_aabb4_planes(p4);
    psp_vfpu_eval_aabb4_loaded_raw(cx, cy, cz, ex, ey, ez, out_cpr, out_cmr);
}

static inline void psp_vfpu_eval_aabb4_cmr_raw(const PspSimdPlane4* p4,
                                               float cx, float cy, float cz,
                                               float ex, float ey, float ez,
                                               uint32_t out_cmr[4])
{
    __asm__ __volatile__(
        "lv.q C000, 0(%0)\n\t"
        "lv.q C010, 16(%0)\n\t"
        "lv.q C020, 32(%0)\n\t"
        "lv.q C030, 48(%0)\n\t"
        "mtv %1, S200\n\t"
        "mtv %2, S201\n\t"
        "mtv %3, S202\n\t"
        "vscl.q C100, C000, S200\n\t"
        "vscl.q C110, C010, S201\n\t"
        "vadd.q C100, C100, C110\n\t"
        "vscl.q C120, C020, S202\n\t"
        "vadd.q C100, C100, C120\n\t"
        "vadd.q C100, C100, C030\n\t"
        "lv.q C000, 64(%0)\n\t"
        "lv.q C010, 80(%0)\n\t"
        "lv.q C020, 96(%0)\n\t"
        "mtv %4, S200\n\t"
        "mtv %5, S201\n\t"
        "mtv %6, S202\n\t"
        "vscl.q C110, C000, S200\n\t"
        "vscl.q C120, C010, S201\n\t"
        "vadd.q C110, C110, C120\n\t"
        "vscl.q C130, C020, S202\n\t"
        "vadd.q C110, C110, C130\n\t"
        "vsub.q C130, C100, C110\n\t"
        "sv.q C130, 0(%7)\n\t"
        :
        : "r"(p4), "r"(cx), "r"(cy), "r"(cz), "r"(ex), "r"(ey), "r"(ez),
          "r"(out_cmr)
        : "memory");
}

static inline int psp_vfpu_cull_aabb4_loaded(float cx, float cy, float cz,
                                             float ex, float ey, float ez,
                                             unsigned& out_cmask4)
{
    uint32_t cpr[4] __attribute__((aligned(16)));
    uint32_t cmr[4] __attribute__((aligned(16)));
    psp_vfpu_eval_aabb4_loaded_raw(cx, cy, cz, ex, ey, ez, cpr, cmr);
    if (((cpr[0] | cpr[1] | cpr[2] | cpr[3]) & 0x80000000u) != 0u)
        return -1;
    unsigned mask = 0u;
    if ((cmr[0] & 0x80000000u) != 0u) mask |= 1u;
    if ((cmr[1] & 0x80000000u) != 0u) mask |= 4u;
    if ((cmr[2] & 0x80000000u) != 0u) mask |= 8u;
    if ((cmr[3] & 0x80000000u) != 0u) mask |= 16u;
    out_cmask4 = mask;
    return 0;
}

#endif // BFBB_HAS_PSP_VFPU

// Cold scalar fallbacks kept out-of-line so hot callers stay within PSP-3000 16 KiB I-cache.
#if defined(__GNUC__)
__attribute__((noinline, cold, optimize("Os")))
#endif
static int psp_scalar_cull_aabb4_cold(const PspSimdPlane4& p4,
                                      float cx, float cy, float cz,
                                      float ex, float ey, float ez,
                                      unsigned& out_cmask4)
{
    static const unsigned kBits[4] = { 1u, 4u, 8u, 16u };
    unsigned mask = 0u;
    for (int i = 0; i < 4; ++i)
    {
        const float c = p4.px[i] * cx + p4.py[i] * cy + p4.pz[i] * cz + p4.pd[i];
        const float r = p4.ax[i] * ex + p4.ay[i] * ey + p4.az[i] * ez;
        if (c + r < 0.0f) return -1;
        if (c - r < 0.0f) mask |= kBits[i];
    }
    out_cmask4 = mask;
    return 0;
}

#if defined(__GNUC__)
__attribute__((noinline, cold, optimize("Os")))
#endif
static bool psp_scalar_inside4_cold(const PspSimdPlane4& p4,
                                    float cx, float cy, float cz,
                                    float ex, float ey, float ez)
{
    for (int i = 0; i < 4; ++i)
    {
        const float c = p4.px[i] * cx + p4.py[i] * cy + p4.pz[i] * cz + p4.pd[i];
        const float r = p4.ax[i] * ex + p4.ay[i] * ey + p4.az[i] * ez;
        if (c - r < 0.0f) return false;
    }
    return true;
}

// 4-plane AABB test against planes (0=near, 2=left, 3=right, 4=top).
// Returns -1 if outside any of the 4 planes; otherwise returns 0 and sets
// out_cmask4 using the standard plane bits: near=1, left=4, right=8, top=16.
static inline int psp_vfpu_cull_aabb4(const PspSimdPlane4& p4,
                                      float cx, float cy, float cz,
                                      float ex, float ey, float ez,
                                      unsigned& out_cmask4)
{
#if BFBB_HAS_PSP_VFPU
    if (__builtin_expect(g_psp_vfpu_enabled && psp_is_aligned16(&p4), 1))
    {
        psp_vfpu_load_aabb4_planes(&p4);
        return psp_vfpu_cull_aabb4_loaded(cx, cy, cz, ex, ey, ez, out_cmask4);
    }
#endif
    return psp_scalar_cull_aabb4_cold(p4, cx, cy, cz, ex, ey, ez, out_cmask4);
}

// Guard-only 4-plane test for planes (0=near, 2=left, 3=right, 4=top).
// Returns true iff c - r >= 0 on all 4 planes.
static inline bool psp_vfpu_aabb_inside4(const PspSimdPlane4& p4,
                                         float cx, float cy, float cz,
                                         float ex, float ey, float ez)
{
#if BFBB_HAS_PSP_VFPU
    if (__builtin_expect(g_psp_vfpu_enabled && psp_is_aligned16(&p4), 1))
    {
        uint32_t cmr[4] __attribute__((aligned(16)));
        psp_vfpu_eval_aabb4_cmr_raw(&p4, cx, cy, cz, ex, ey, ez, cmr);
        return ((cmr[0] | cmr[1] | cmr[2] | cmr[3]) & 0x80000000u) == 0u;
    }
#endif
    return psp_scalar_inside4_cold(p4, cx, cy, cz, ex, ey, ez);
}

// Scalar reference helper shared by self-test and host fallback for row-vector xMat4x3Mul:
// v' = (v * a) * b, preserving output flags/pad words at offsets 12, 28, 44, 60.
static inline void psp_scalar_xmat4x3_mul(float out[16], const float a[16], const float b[16])
{
    const float arx = a[0],  ary = a[1],  arz = a[2];
    const float aux = a[4],  auy = a[5],  auz = a[6];
    const float aax = a[8],  aay = a[9],  aaz = a[10];
    const float apx = a[12], apy = a[13], apz = a[14];

    const float brx = b[0],  bry = b[1],  brz = b[2];
    const float bux = b[4],  buy = b[5],  buz = b[6];
    const float bax = b[8],  bay = b[9],  baz = b[10];
    const float bpx = b[12], bpy = b[13], bpz = b[14];

    out[0]  = arx * brx + ary * bux + arz * bax;
    out[1]  = arx * bry + ary * buy + arz * bay;
    out[2]  = arx * brz + ary * buz + arz * baz;

    out[4]  = aux * brx + auy * bux + auz * bax;
    out[5]  = aux * bry + auy * buy + auz * bay;
    out[6]  = aux * brz + auy * buz + auz * baz;

    out[8]  = aax * brx + aay * bux + aaz * bax;
    out[9]  = aax * bry + aay * buy + aaz * bay;
    out[10] = aax * brz + aay * buz + aaz * baz;

    out[12] = apx * brx + apy * bux + apz * bax + bpx;
    out[13] = apx * bry + apy * buy + apz * bay + bpy;
    out[14] = apx * brz + apy * buz + apz * baz + bpz;
}

#endif // __cplusplus

#endif // BFBB_PSP_VFPU_H
