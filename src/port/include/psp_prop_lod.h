#ifndef PSP_PROP_LOD_H
#define PSP_PROP_LOD_H

#include <math.h>

enum { PSP_PROP_EARLY_LOD = 1, PSP_PROP_CULL_SUBPIXEL = 2 };

// Screen-space prop culling for PSP 480x272 with perspective margin and hysteresis.
// Hides tiny distant decorative props (<7.5 px diameter, re-enters at 9.5 px) past 24m,
// preserving nearby detail and large landmarks.
inline bool psp_prop_subpixel(float x, float y, float z, float radius,
                              float tan_x, float tan_y, bool was_hidden)
{
    const float limit = was_hidden ? 9.5f : 7.5f;
    if (!(radius > 0.0f && z > 24.0f + radius)) return false;
    const float edge = limit * (z - radius) * z;
    return 480.0f * radius * (z + x) < edge * tan_x &&
           272.0f * radius * (z + y) < edge * tan_y;
}

// Keep the first authored transition for nearby or large silhouettes. For
// smaller distant props, enter at 70% of the authored distance and use a
// slightly nearer exit threshold to avoid alternating at the boundary.
inline bool psp_prop_use_early_lod(float distance_sq, float authored_sq,
                                   float radius, bool previous_lod)
{
    const float minimum_sq = 14.0f * 14.0f;
    const float radius_limit_sq = (4.0f * radius) * (4.0f * radius);
    const float transition = previous_lod ? 0.65f : 0.70f;
    return distance_sq > minimum_sq && distance_sq > radius_limit_sq &&
           distance_sq > authored_sq * transition * transition;
}

// Scale authored noRenderDist (already squared) for small/medium decorative props
// so they smoothly fade out 25% earlier on 480x272 while preserving large landmarks.
inline float psp_prop_scaled_norender_dist(float authored_dist_sq, float radius)
{
    if (!(authored_dist_sq > 0.0f && authored_dist_sq <= 100.0f * 100.0f &&
          radius > 0.0f && radius <= 2.0f))
        return 0.0f;
    float scaled_sq = authored_dist_sq * (0.75f * 0.75f);
    const float floor_sq = 26.0f * 26.0f;
    if (scaled_sq < floor_sq) scaled_sq = floor_sq;
    return scaled_sq < authored_dist_sq ? scaled_sq : 0.0f;
}

// Default smooth fade-out distance (squared) for purely decorative rigid SIMP props
// on open draw-distance scenes that have no authored noRenderDist (lodDist[3] == 1e38f),
// such as dozens of small stones and foliage props sitting at 45-80m inside fog.
inline float psp_prop_default_norender_dist(float authored_dist_sq, float radius, bool has_collision)
{
    if (!(authored_dist_sq > 10000.0f && radius > 0.0f)) return 0.0f;
    if (radius <= 0.65f) return 38.0f * 38.0f;
    if (radius <= 1.25f) return 54.0f * 54.0f;
    if (!has_collision && radius <= 2.20f) return 66.0f * 66.0f;
    return 0.0f;
}

// Whole-game render distance cap (squared) for pickups (shinies, underwear, socks, spatulas).
// Only skips rendering; pickup collection, logic, and reward flight remain untouched.
inline float psp_pickup_max_dist_sq(unsigned pickup_type, unsigned pickup_index,
                                    bool full_health_alpha)
{
    if (pickup_type == 0u) return 28.0f * 28.0f; // shiny objects
    if (pickup_type == 1u)
    {
        if (pickup_index == 1u) return full_health_alpha ? (24.0f * 24.0f) : (32.0f * 32.0f); // underwear
        if (pickup_index == 6u) return 35.0f * 35.0f; // Patrick's sock
        if (pickup_index == 0u || pickup_index == 2u) return 45.0f * 45.0f; // golden spatula / golden underwear
    }
    return 40.0f * 40.0f;
}

inline bool psp_pickup_cull(float dx, float dy, float dz,
                            unsigned pickup_type, unsigned pickup_index,
                            unsigned state, unsigned flyflags,
                            bool full_health_alpha)
{
    if ((state & 0x4u) || flyflags != 0u) return false;
    const float max_d2 = psp_pickup_max_dist_sq(pickup_type, pickup_index, full_health_alpha);
    return (dx * dx + dy * dy + dz * dz) > max_d2;
}

// Smooth far fade-out for distant skinned tikis on open DrawDistance scenes (inside
// the 40-80m fog band): fades 1.0 -> 0.0 across 50-58m and skips render/skin/shadow
// past 58m. Gameplay physics, collision, stacking and explosions stay untouched.
inline bool psp_tiki_far_alpha(float dist_sq, float* out_alpha)
{
    const float kFadeStartSq = 50.0f * 50.0f;
    const float kFadeEndSq = 58.0f * 58.0f;
    if (dist_sq >= kFadeEndSq)
    {
        if (out_alpha) *out_alpha = 0.0f;
        return false;
    }
    if (dist_sq > kFadeStartSq)
    {
        const float a = (58.0f - sqrtf(dist_sq)) * 0.125f;
        if (out_alpha) *out_alpha = (a > 0.0f) ? a : 0.0f;
        return true;
    }
    if (out_alpha) *out_alpha = 1.0f;
    return true;
}

#endif
