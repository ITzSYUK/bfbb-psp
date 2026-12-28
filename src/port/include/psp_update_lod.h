#ifndef BFBB_PSP_UPDATE_LOD_H
#define BFBB_PSP_UPDATE_LOD_H

#include <stdint.h>

// Safe distant off-screen entity update throttling for open worlds.
//
// Return values for psp_npc_update_mode():
//   0 = run normal full-rate update (dt)
//   1 = skip update this frame
//   2 = run 1/2-rate update (pass accumulated 2-frame dt)
//   4 = run 1/4-rate update (deep off-screen >54m)
//
// Safety invariants:
// - Never throttles newly spawned/reset NPCs (num_updates < 4).
// - Never throttles within 30m of either player OR camera (protects melee,
//   bubble bowl, aggro, and Cruise Bubble targeting).
// - Never throttles visible on-screen NPCs within 46m.
// - Never throttles during cutscenes, camera fly-ins, or boss arenas (caller gates).
inline bool psp_is_boss_scene_id(uint32_t scene_id)
{
    return scene_id == 0x42313031u || // 'B101' (Robo-Sandy)
           scene_id == 0x42323031u || // 'B201' (Robo-Patrick)
           scene_id == 0x42333031u || // 'B301' (Robo-SpongeBob)
           scene_id == 0x42333032u || // 'B302' (Plankton)
           scene_id == 0x42333033u || // 'B303' (Final boss phase)
           scene_id == 0x42433035u || // 'BC05' (Prawn)
           scene_id == 0x4A463034u || // 'JF04' (King Jellyfish)
           scene_id == 0x47593034u;   // 'GY04' (Flying Dutchman)
}

inline bool psp_npc_is_vertically_moving(float vel_y, float oldvel_y)
{
    return vel_y < -0.25f || vel_y > 0.25f || oldvel_y < -0.25f || oldvel_y > 0.25f;
}

inline int psp_npc_update_mode(float nx, float ny, float nz, float radius,
                               float px, float py, float pz,
                               float cx, float cy, float cz,
                               const float* plane_x, const float* plane_y,
                               const float* plane_z, const float* plane_d,
                               bool planes_valid, uint32_t frame_num,
                               uint32_t entity_id, uint32_t num_updates,
                               bool is_culled, bool allow_throttle,
                               bool allow_quad = true)
{
    if (!allow_throttle || num_updates < 4u || radius >= 5.0f) return 0;

    const float pdx = nx - px, pdy = ny - py, pdz = nz - pz;
    const float pd2 = pdx * pdx + pdy * pdy + pdz * pdz;
    if (pd2 <= 30.0f * 30.0f) return 0;

    const float cdx = nx - cx, cdy = ny - cy, cdz = nz - cz;
    const float cd2 = cdx * cdx + cdy * cdy + cdz * cdz;
    if (cd2 <= 30.0f * 30.0f) return 0;

    bool offscreen = is_culled;
    if (!offscreen && planes_valid && plane_x && plane_y && plane_z && plane_d)
    {
        const float r = (radius > 2.0f ? radius : 2.0f) * 1.5f + 5.0f;
        for (int i = 0; i < 6; ++i)
        {
            const float d = plane_x[i] * nx + plane_y[i] * ny + plane_z[i] * nz + plane_d[i];
            if (d + r < 0.0f)
            {
                offscreen = true;
                break;
            }
        }
    }

    if (allow_quad && offscreen && pd2 > 54.0f * 54.0f && cd2 > 54.0f * 54.0f)
    {
        return (((frame_num + entity_id) & 3u) == 0u) ? 4 : 1;
    }

    if (offscreen || (pd2 > 46.0f * 46.0f && cd2 > 46.0f * 46.0f))
    {
        return (((frame_num + entity_id) & 1u) == 0u) ? 2 : 1;
    }

    return 0;
}

inline bool psp_pickup_skip_idle_update(float mx, float my, float mz,
                                        float px, float py, float pz,
                                        bool render_culled,
                                        unsigned state, bool has_follow,
                                        float shake_timer, unsigned flyflags,
                                        bool spongeball_active)
{
    if (!render_culled) return false;
    if ((state & 0x3Fu) != 0x1u) return false;
    if (has_follow || shake_timer != 0.0f || flyflags != 0u || spongeball_active) return false;
    const float dx = mx - px, dy = my - py, dz = mz - pz;
    return (dx * dx + dy * dy + dz * dz) > (12.0f * 12.0f);
}

#endif // BFBB_PSP_UPDATE_LOD_H
