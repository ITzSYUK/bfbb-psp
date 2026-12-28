#ifndef BFBB_PSP_PTANK_FAST_H
#define BFBB_PSP_PTANK_FAST_H

#include <math.h>
#include <stdint.h>

// Fast single-pass particle sphere classification against 6 frustum planes
// and 5 GE guardband planes (far Z plane index 1 is clipped by PSP GE hardware).
// Returns:
//   -1 : strictly outside the view frustum (reject)
//    0 : visible but straddling at least one guardband plane (CPU clip path)
//    1 : visible and safely inside all 5 guardband planes (direct GE fast path)
template <typename PlaneT>
inline int psp_ptank_classify_sphere_5plus1(
    const PlaneT clip6[6],
    const PlaneT guard6[6],
    float x, float y, float z, float r)
{
    if ((clip6[0].x * x + clip6[0].y * y + clip6[0].z * z + clip6[0].d + r) < 0.0f) return -1;
    if ((clip6[2].x * x + clip6[2].y * y + clip6[2].z * z + clip6[2].d + r) < 0.0f) return -1;
    if ((clip6[3].x * x + clip6[3].y * y + clip6[3].z * z + clip6[3].d + r) < 0.0f) return -1;
    if ((clip6[4].x * x + clip6[4].y * y + clip6[4].z * z + clip6[4].d + r) < 0.0f) return -1;
    if ((clip6[5].x * x + clip6[5].y * y + clip6[5].z * z + clip6[5].d + r) < 0.0f) return -1;
    if ((clip6[1].x * x + clip6[1].y * y + clip6[1].z * z + clip6[1].d + r) < 0.0f) return -1;

    if ((guard6[0].x * x + guard6[0].y * y + guard6[0].z * z + guard6[0].d) < r) return 0;
    if ((guard6[2].x * x + guard6[2].y * y + guard6[2].z * z + guard6[2].d) < r) return 0;
    if ((guard6[3].x * x + guard6[3].y * y + guard6[3].z * z + guard6[3].d) < r) return 0;
    if ((guard6[4].x * x + guard6[4].y * y + guard6[4].z * z + guard6[4].d) < r) return 0;
    if ((guard6[5].x * x + guard6[5].y * y + guard6[5].z * z + guard6[5].d) < r) return 0;
    return 1;
}

inline float psp_ptank_guard_radius(float hx, float hy, float ccx, float ccy)
{
    return ((hx > hy ? hx : hy) * 1.42f) + fabsf(ccx) + fabsf(ccy);
}

inline float psp_ptank_quad_radius(float hx, float hy)
{
    return (hx > hy ? hx : hy) * 1.42f;
}

inline uint32_t psp_ptank_pack_rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

#endif // BFBB_PSP_PTANK_FAST_H
