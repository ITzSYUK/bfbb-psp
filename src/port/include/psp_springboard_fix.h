#ifndef BFBB_PSP_SPRINGBOARD_FIX_H
#define BFBB_PSP_SPRINGBOARD_FIX_H

#include <math.h>

// Framerate-independent locked springboard helpers for PSP (20..60 FPS).
//
// In retail BFBB (60 Hz), zEntPlayerUpdate substeps xEntApplyPhysics (2..6x)
// while zEntPlayerJumpUpdate updates Jump_ChangeTimer/Jump_CurrGravity/vel.y
// once per frame (including immediately on Frame 0 after do_bounce). At PSP
// 20..40 FPS, that coarse Euler step introduces 0.5..3.2 m of trajectory
// shortfall on high-speed springboards such as B303 SPRING_09. Furthermore,
// SPRING_08 (r=1.88 m) is wider than INV PLATFORM TRIG_05 (+-1.5 m), and
// SPRING_09's center arc passes within 0.45 m of the solid Brain Shell JSP
// mesh (b303_boss3_stage30 g=26), so launching from an outer rim deflects
// SpongeBob off PLATFORM_B301_BOSS 04 or leaves SPRING_09 disabled.

static inline int psp_springboard_recenter_launch(
    float* pos_x, float* pos_z,
    float* sph_x, float* sph_z,
    float plat_x, float plat_z,
    float max_offset = 0.15f,
    float max_snap_radius = 3.6f)
{
    if (!pos_x || !pos_z) return 0;
    const float dx = *pos_x - plat_x;
    const float dz = *pos_z - plat_z;
    const float dist2 = dx * dx + dz * dz;
    if (dist2 <= max_offset * max_offset || dist2 > max_snap_radius * max_snap_radius)
    {
        return 0;
    }
    const float dist = sqrtf(dist2);
    const float scale = (dist > 1e-6f) ? (max_offset / dist) : 0.0f;
    const float new_x = plat_x + dx * scale;
    const float new_z = plat_z + dz * scale;
    const float shift_x = new_x - *pos_x;
    const float shift_z = new_z - *pos_z;
    *pos_x = new_x;
    *pos_z = new_z;
    if (sph_x) *sph_x += shift_x;
    if (sph_z) *sph_z += shift_z;
    return 1;
}

static inline int psp_springboard_substeps(float frame_dt, int base_num_updates)
{
    int n = (base_num_updates > 1) ? base_num_updates : 1;
    if (frame_dt > 0.0f)
    {
        int needed = (int)ceilf(frame_dt * 60.0f - 1e-4f);
        if (needed > 8) needed = 8;
        if (needed > n) n = needed;
    }
    return n;
}

static inline void psp_springboard_step_gravity(
    float* change_timer,
    float* curr_gravity,
    float* vel_y,
    float jump_gravity,
    float full_gravity,
    float grav_smooth,
    float dt)
{
    if (!change_timer || !curr_gravity || !vel_y || dt <= 0.0f) return;
    if (*change_timer != 0.0f)
    {
        *change_timer -= dt;
        if (*change_timer == 0.0f)
        {
            *change_timer = 1e-07f;
        }
        if (*change_timer <= -grav_smooth)
        {
            *change_timer = 0.0f;
            *curr_gravity = full_gravity;
        }
        else if (*change_timer < 0.0f && grav_smooth > 1e-6f)
        {
            const float lerp = -(*change_timer) / grav_smooth;
            *curr_gravity = (1.0f - lerp) * jump_gravity + lerp * full_gravity;
        }
    }
    *vel_y -= (*curr_gravity) * dt;
}

#endif // BFBB_PSP_SPRINGBOARD_FIX_H
