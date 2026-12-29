#pragma once

#include <stdlib.h>
#include <ctype.h>
#include <math.h>
#include <string.h>

inline bool psp_draw_distance_scene(const char* scene)
{
    if (!scene || !scene[0] || !scene[1]) return false;
    // Exclude menus, intros, boss arenas, and small Hub interiors; allow HB01,
    // large outdoor/windowed Hub zones (HB05 Treedome, HB06..HB08 with huge exterior worlds),
    // and all adventure worlds.
    if (scene[0] == 'M' && scene[1] == 'N') return false;
    if (scene[0] == 'P' && scene[1] == 'G') return false;
    if (scene[0] == 'B' && (scene[1] == '1' || scene[1] == '2' || scene[1] == '3')) return false;
    if (strcmp(scene, "JF04") == 0 || strcmp(scene, "GY04") == 0 || strcmp(scene, "BC05") == 0 ||
        strcmp(scene, "DB01") == 0 || strcmp(scene, "DB03") == 0 || strcmp(scene, "DB06") == 0)
        return false;
    if (scene[0] == 'H' && scene[1] == 'B')
    {
        return strcmp(scene, "HB01") == 0 || strcmp(scene, "HB05") == 0 ||
               strcmp(scene, "HB06") == 0 || strcmp(scene, "HB07") == 0 ||
               strcmp(scene, "HB08") == 0;
    }
    return true;
}

// Underground Mermalair caves (BC01..BC04) have no open sky dome; use dark cave fog
// across the full backdrop instead of the daytime turquoise horizon gradient.
inline bool psp_draw_distance_is_cave_scene(const char* scene)
{
    return scene && scene[0] == 'B' && scene[1] == 'C' && strcmp(scene, "BC05") != 0;
}

// Dedicated slide courses need longer forward visibility (at least 120m) so upcoming
// ramps, gaps, and jump targets remain clearly readable at high speed. Users can still
// raise the cap further (125..160m or ORIGINAL) via QuickMenu; ordinary worlds keep the
// user's configured range untouched.
inline bool psp_draw_distance_is_slide_scene(const char* scene)
{
    if (!scene || !scene[0]) return false;
    return strcmp(scene, "SM02") == 0 || strcmp(scene, "SM03") == 0 ||
           strcmp(scene, "SM04") == 0 || strcmp(scene, "KF05") == 0 ||
           strcmp(scene, "DB02") == 0 || strcmp(scene, "RB03") == 0;
}

static const float PSP_DRAW_DISTANCE_MIN = 40.0f;
static const float PSP_DRAW_DISTANCE_MAX = 250.0f;
static const float PSP_DRAW_DISTANCE_SCENE_MAX = 250.0f;

inline float psp_draw_distance_scene_floor(const char* scene)
{
    return psp_draw_distance_is_slide_scene(scene) ? 120.0f : 0.0f;
}

// Per-scene default draw distance applied on scene load (for any global preset/ORIGINAL),
// until the user explicitly changes draw distance in QuickMenu while inside the scene.
// DB02 (Sandy's Dream): 250m default; DB04 (Mr. Krabs's Dream): 100m default;
// BB04 (Downtown Sea Needle): 190m default.
inline float psp_draw_distance_scene_default_cap(const char* scene)
{
    if (scene && strcmp(scene, "DB02") == 0) return 250.0f;
    if (scene && strcmp(scene, "DB04") == 0) return 100.0f;
    if (scene && strcmp(scene, "BB04") == 0) return 190.0f;
    return 0.0f;
}

// Apply an optional per-scene minimum draw distance floor without altering ORIGINAL (0.0)
// or higher user-selected caps (>= floor).
inline float psp_draw_distance_apply_floor(float configured, float scene_floor)
{
    if (configured <= 0.0f) return 0.0f; // ORIGINAL stays uncapped (> floor)
    if (scene_floor >= 40.0f && scene_floor <= PSP_DRAW_DISTANCE_SCENE_MAX && configured < scene_floor)
        return scene_floor;
    return configured;
}

enum { PSP_CAVE_FOG_ARGB = 0xFF0E1D2Bu };

inline float psp_parse_draw_distance(const char* text)
{
    if (!text) return 0.0f;
    char* end = 0;
    double value = strtod(text, &end);
    if (end == text || !(value >= (double)PSP_DRAW_DISTANCE_MIN && value <= (double)PSP_DRAW_DISTANCE_MAX)) return 0.0f;
    while (*end && isspace((unsigned char)*end)) ++end;
    return *end ? 0.0f : (float)value;
}

// Parse either a fixed value ("90") or an adaptive range ("70-90").
// Returns true on valid config with 40 <= out_min <= out_max <= 250.
inline bool psp_parse_draw_distance_range(const char* text, float& out_min, float& out_max)
{
    out_min = 0.0f;
    out_max = 0.0f;
    if (!text) return false;
    char* end1 = 0;
    double v1 = strtod(text, &end1);
    if (end1 == text || !(v1 >= (double)PSP_DRAW_DISTANCE_MIN && v1 <= (double)PSP_DRAW_DISTANCE_MAX)) return false;
    while (*end1 && isspace((unsigned char)*end1)) ++end1;
    if (*end1 == '\0')
    {
        out_min = (float)v1;
        out_max = (float)v1;
        return true;
    }
    if (*end1 != '-') return false;
    ++end1;
    char* end2 = 0;
    double v2 = strtod(end1, &end2);
    if (end2 == end1 || !(v2 >= v1 && v2 <= (double)PSP_DRAW_DISTANCE_MAX)) return false;
    while (*end2 && isspace((unsigned char)*end2)) ++end2;
    if (*end2 != '\0') return false;
    out_min = (float)v1;
    out_max = (float)v2;
    return true;
}

// Smooth EMA-driven adaptive draw-distance controller (Step 3.3):
// pulls far cap smoothly down toward min_dist only when rolling cpu+gpuw
// approaches the 33.3 ms 30 FPS cliff, and relaxes more slowly when headroom returns.
struct PspAdaptiveDrawDistance
{
    float min_dist;
    float max_dist;
    float current;
    float ema_us;
    unsigned warmup;

    void configure(float dmin, float dmax)
    {
        if (dmin >= PSP_DRAW_DISTANCE_MIN && dmax >= dmin && dmax <= PSP_DRAW_DISTANCE_MAX)
        {
            min_dist = dmin;
            max_dist = dmax;
            current = dmax;
        }
        else
        {
            min_dist = 0.0f;
            max_dist = 0.0f;
            current = 0.0f;
        }
        ema_us = 30000.0f;
        warmup = 5u;
    }

    bool is_adaptive() const
    {
        return min_dist >= 40.0f && max_dist > min_dist + 0.01f;
    }

    void on_scene_change()
    {
        current = max_dist;
        ema_us = 30000.0f;
        warmup = 5u;
    }

    float update(unsigned frame_work_us)
    {
        if (!is_adaptive()) return max_dist;
        // Ignore scene-load / pause spikes (>120 ms) and initial scene warmup frames.
        if (frame_work_us == 0u || frame_work_us > 120000u) return current;
        if (warmup > 0u)
        {
            --warmup;
            ema_us = (float)frame_work_us;
            return current;
        }
        ema_us = ema_us * 0.85f + (float)frame_work_us * 0.15f;
        // Pull back before the 32..33.3 ms VBlank cliff (where >50% of double-buffered frames drop to 20 FPS).
        if (ema_us > 30500.0f)
        {
            const float step = (ema_us > 33500.0f) ? 1.0f : 0.5f;
            current -= step;
            if (current < min_dist) current = min_dist;
        }
        else if (ema_us < 27500.0f)
        {
            current += 0.25f;
            if (current > max_dist) current = max_dist;
        }
        return current;
    }
};

struct PspDrawDistance
{
    float configured, far_z, scene_floor;
    bool active;
    float scene_default_cap;

    float effective_configured() const
    {
        if (scene_default_cap >= PSP_DRAW_DISTANCE_MIN &&
            scene_default_cap <= PSP_DRAW_DISTANCE_SCENE_MAX)
        {
            return scene_default_cap;
        }
        return psp_draw_distance_apply_floor(configured, scene_floor);
    }

    static float fog_near(float far_dist)
    {
        return far_dist * 0.40f;
    }

    static float fog_far(float far_dist)
    {
        // Reach 100% fog before the radial cull boundary even at wide-FOV screen edges
        // (cos(40 deg) * 1.05 = 0.804 >= 0.80), so meshes dissolve cleanly before culling.
        return far_dist * 0.80f;
    }

    static float projection_far(float far_dist, float original_far)
    {
        // Keep the GE hardware projection far plane at original_far (while CPU
        // frustum/chunk/sphere culling stays at cull_far) so straddling terrain
        // triangles are never dropped by PSP GE before fading into full fog.
        const float cf = cull_far(far_dist);
        return (original_far > cf) ? original_far : cf;
    }

    static float radial_cull_radius(float far_dist)
    {
        return far_dist * 1.05f;
    }

    static float particle_cull_radius(float far_dist)
    {
        return far_dist * 0.96f;
    }

    static float cull_far(float far_dist, float at_y = 0.0f, float original_far = 400.0f)
    {
        // Match the planar frustum far plane to the radial radius for normal pitch;
        // expand when looking steeply up/down so cylindrical XZ culling never cuts
        // a hole in ground directly beneath or towers directly above the camera.
        const float r = radial_cull_radius(far_dist);
        if (fabsf(at_y) <= 0.65f) return r;
        const float h2 = 1.0f - at_y * at_y;
        const float horiz = (h2 > 0.1225f) ? sqrtf(h2) : 0.35f;
        const float expanded = r / horiz;
        const float capped = (expanded < original_far) ? expanded : original_far;
        return (capped > r) ? capped : r;
    }

    static bool aabb_outside_radial_xz(float cam_x, float cam_z,
                                       float cx, float cz, float ex, float ez, float r_sq)
    {
        float dx = fabsf(cx - cam_x) - ex;
        if (dx < 0.0f) dx = 0.0f;
        float dz = fabsf(cz - cam_z) - ez;
        if (dz < 0.0f) dz = 0.0f;
        return dx * dx + dz * dz > r_sq;
    }

    static bool aabb_inside_radial_xz(float cam_x, float cam_z,
                                      float cx, float cz, float ex, float ez, float r_sq)
    {
        const float dx = fabsf(cx - cam_x) + ex;
        const float dz = fabsf(cz - cam_z) + ez;
        return dx * dx + dz * dz <= r_sq;
    }

    bool sphere_outside_radial(float cam_x, float cam_y, float cam_z,
                               float cx, float cy, float cz, float r) const
    {
        (void)cam_y;
        (void)cy;
        const float limit = radial_cull_radius(far_z) + r;
        const float dx = cx - cam_x;
        const float dz = cz - cam_z;
        return dx * dx + dz * dz > limit * limit;
    }

    bool sphere_outside_radial_limit(float cam_x, float cam_z,
                                     float cx, float cz, float r, float base_radius) const
    {
        const float limit = base_radius + r;
        const float dx = cx - cam_x;
        const float dz = cz - cam_z;
        return dx * dx + dz * dz > limit * limit;
    }

    bool sphere_inside_radial(float cam_x, float cam_y, float cam_z,
                              float cx, float cy, float cz, float r) const
    {
        (void)cam_y;
        (void)cy;
        const float inner = radial_cull_radius(far_z) - r;
        if (inner <= 0.0f) return false;
        const float dx = cx - cam_x;
        const float dz = cz - cam_z;
        return dx * dx + dz * dz <= inner * inner;
    }

    bool begin(float original_far, bool eligible, bool screen, bool cutscene)
    {
        const float eff = effective_configured();
        active = eligible && screen && !cutscene && eff >= 40.0f &&
                 eff <= PSP_DRAW_DISTANCE_SCENE_MAX && eff < original_far;
        far_z = active ? eff : original_far;
        return active;
    }
    void end() { active = false; }
};

inline float psp_horizon_eval_alpha(float y, float y0, float y1, float y2)
{
    if (y <= y0) return 0.0f;
    if (y >= y2) return 255.0f;
    if (y <= y1) return 85.0f * (y - y0) / (y1 - y0);
    return 85.0f + 170.0f * (y - y1) / (y2 - y1);
}

// Compute 4 monotonically increasing screen-space rows in [0, height] and their
// fog alpha [0..255] to blend the sky dome smoothly into fog_color at and below
// the horizon, hiding the far-plane seam without affecting the upper sky.
inline bool psp_horizon_fog_bands(float cam_at_y, float cam_up_y, float tan_y,
                                  float height, float out_y[4], unsigned char out_a[4])
{
    if (!(height > 0.0f) || !(tan_y > 0.01f)) return false;
    const float z_h = 1.0f - cam_at_y * cam_at_y;
    if (z_h <= 0.02f)
    {
        if (cam_at_y >= 0.0f) return false;
        out_y[0] = 0.0f; out_y[1] = 0.0f; out_y[2] = height; out_y[3] = height;
        out_a[0] = 255; out_a[1] = 255; out_a[2] = 255; out_a[3] = 255;
        return true;
    }
    const float ndc_y = (-cam_at_y * cam_up_y) / (z_h * tan_y);
    const float y_h = (0.5f - 0.5f * ndc_y) * height;
    const float y0 = y_h - height * 0.30f;
    const float y1 = y_h - height * 0.15f;
    const float y2 = y_h - height * 0.02f;
    if (y0 >= height) return false;
    if (y2 <= 0.0f)
    {
        out_y[0] = 0.0f; out_y[1] = 0.0f; out_y[2] = height; out_y[3] = height;
        out_a[0] = 255; out_a[1] = 255; out_a[2] = 255; out_a[3] = 255;
        return true;
    }
    const float raw[4] = { y0, y1, y2, height };
    for (int i = 0; i < 4; ++i)
    {
        float yc = raw[i];
        if (yc < 0.0f) yc = 0.0f;
        if (yc > height) yc = height;
        out_y[i] = yc;
        float af = psp_horizon_eval_alpha(yc, y0, y1, y2);
        int ai = (int)(af + 0.5f);
        if (ai < 0) ai = 0;
        if (ai > 255) ai = 255;
        out_a[i] = (unsigned char)ai;
    }
    return true;
}
