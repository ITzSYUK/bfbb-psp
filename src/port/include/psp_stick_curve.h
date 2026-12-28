#pragma once

#include <math.h>
#include <stdint.h>

// Smooth radial stick shaping for PSP-3000's short analog nub in gameplay.
//
// In BFBB (SB.INI + zEntPlayer.cpp DampenControls):
//   G.AnalogMin = 32  (deadzone)
//   G.AnalogMax = 110 (full run)
//   SB.MoveSpeed[3] = 0.1 (start moving)
//   SB.MoveSpeed[4] = 0.8 (Walk/Sneak -> Run transition, raw ~= 94.4 linear)
//
// Problem on PSP-3000: physical nub travel is ~2.5 mm, so raw 33..94 is easy to overshoot.
// Solution (SOFT mode, default in gameplay only, never applied in menus):
//   - Preserve exact direction angle via Chebyshev radius r = max(|x|, |y|).
//   - Preserve exact deadzone (r <= 32) and exact full run (r >= 110).
//   - Apply smooth monotonic curve f(u) = u * (0.50f + 0.50f * u) on u = (r - 32) / 78:
//       * half slope right outside deadzone (2x wider tiptoe/sneak zone)
//       * Run transition shifts from r=94.4 -> r=99.6
//       * Strictly monotonic, C^inf smooth, 100% continuous at 32 and 110.

enum PspStickCurveMode
{
    PSP_STICK_SOFT   = 0,
    PSP_STICK_LINEAR = 1,
    PSP_STICK_COUNT  = 2
};

static inline void psp_apply_stick_curve(float raw_x, float raw_y,
                                         int mode, bool in_menu,
                                         float* out_x, float* out_y)
{
    if (!out_x || !out_y) return;
    if (in_menu || mode != PSP_STICK_SOFT)
    {
        *out_x = raw_x;
        *out_y = raw_y;
        return;
    }

    const float ax = fabsf(raw_x);
    const float ay = fabsf(raw_y);
    const float r = (ax > ay) ? ax : ay;
    const float kMin = 32.0f;
    const float kMax = 110.0f;
    if (r <= kMin || r >= kMax)
    {
        *out_x = raw_x;
        *out_y = raw_y;
        return;
    }

    const float u = (r - kMin) / (kMax - kMin);
    const float u_soft = u * (0.50f + 0.50f * u);
    const float r_out = kMin + u_soft * (kMax - kMin);
    const float scale = r_out / r;
    *out_x = raw_x * scale;
    *out_y = raw_y * scale;
}
