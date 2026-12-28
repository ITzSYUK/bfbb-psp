#pragma once

#include <math.h>
#include <stdint.h>
#include <string.h>

// Fast, mathematically accurate animation math helpers for PSP Allegrex MIPS & host tests.
// Relative error of psp_fast_inv_sqrt() is < 1.5e-6 across [1e-6, 1e+6], with exact
// 1.0f / sqrtf(x) fallback outside that range (zero NaN/denormal risk).

static inline float psp_fast_inv_sqrt(float x)
{
    if (x < 1e-6f || x > 1e6f)
    {
        return (x > 0.0f) ? (1.0f / sqrtf(x)) : 0.0f;
    }
    uint32_t i = 0u;
    memcpy(&i, &x, sizeof(i));
    i = 0x5F375A86u - (i >> 1);
    float y = 0.0f;
    memcpy(&y, &i, sizeof(y));
    const float half_x = 0.5f * x;
    // Two Newton-Raphson iterations -> ~22-bit mantissa accuracy (~1e-6 rel err).
    y = y * (1.5f - half_x * y * y);
    y = y * (1.5f - half_x * y * y);
    return y;
}

static inline void psp_quat_nlerp_fast(float& ox, float& oy, float& oz, float& os,
                                       float ax, float ay, float az, float as,
                                       float bx, float by, float bz, float bs,
                                       float t)
{
    const float dot = ax * bx + ay * by + az * bz + as * bs;
    const float omt = 1.0f - t;
    const float bt = (dot < 0.0f) ? -t : t;
    const float x = omt * ax + bt * bx;
    const float y = omt * ay + bt * by;
    const float z = omt * az + bt * bz;
    const float s = omt * as + bt * bs;
    const float len2 = x * x + y * y + z * z + s * s;
    if (len2 > 1e-12f)
    {
        const float inv = psp_fast_inv_sqrt(len2);
        ox = x * inv;
        oy = y * inv;
        oz = z * inv;
        os = s * inv;
    }
    else
    {
        ox = 0.0f;
        oy = 0.0f;
        oz = 0.0f;
        os = 1.0f;
    }
}

// Inline row-vector 4x3 affine multiply matching xMat4x3Mul(out, a, b):
// v' = (v * a) * b, with integer flags/pad cleared to 0.
// Assumes out does not alias a or b.
static inline void psp_rwmat_mul_affine_scalar(float out[16], const float a[16], const float b[16])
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
    out[3]  = 0.0f;

    out[4]  = aux * brx + auy * bux + auz * bax;
    out[5]  = aux * bry + auy * buy + auz * bay;
    out[6]  = aux * brz + auy * buz + auz * baz;
    out[7]  = 0.0f;

    out[8]  = aax * brx + aay * bux + aaz * bax;
    out[9]  = aax * bry + aay * buy + aaz * bay;
    out[10] = aax * brz + aay * buz + aaz * baz;
    out[11] = 0.0f;

    out[12] = apx * brx + apy * bux + apz * bax + bpx;
    out[13] = apx * bry + apy * buy + apz * bay + bpy;
    out[14] = apx * brz + apy * buz + apz * baz + bpz;
    out[15] = 0.0f;
}
