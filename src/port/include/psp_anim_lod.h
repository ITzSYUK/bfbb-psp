#ifndef BFBB_PSP_ANIM_LOD_H
#define BFBB_PSP_ANIM_LOD_H

#include <stdint.h>
#include <string.h>

// Off-screen and distant skeletal evaluation (xModelEval) deferral.
// Entities completely outside a generously padded camera frustum skip xModelEval
// during zSceneUpdate and are recorded in a 256-slot epoch table; if the camera
// snaps onto one before render, xModelRenderSingle lazily evaluates its pose
// right before iModelRender so no stale pose is ever drawn.
// Distant visible entities (>26m / >50m) throttle xModelEval to 1/2 / 1/4 rate
// staggered by entity_id while xModelUpdate still advances timers normally.

struct PspAnimLodState
{
    float px[6], py[6], pz[6], pd[6];
    float cam_x, cam_y, cam_z;
    uint32_t frame_num;
    uint32_t epoch;
    bool active;
    bool crowd_mode;
    bool last_eval_throttled;
    const void* slots[256];
    uint32_t slot_epoch[256];
    const void* skipped_hier[64];
    uint32_t skipped_hier_epoch[64];
    const void* throttled_hier[64];
    uint32_t throttled_hier_epoch[64];

    void reset()
    {
        memset(this, 0, sizeof(*this));
        epoch = 1u;
    }

    template <typename PlaneT>
    void update_camera(const PlaneT* planes, float cx, float cy, float cz,
                       uint32_t frame, bool enable, bool crowd = false)
    {
        active = enable && (planes != 0);
        crowd_mode = active && crowd;
        last_eval_throttled = false;
        if (!active) return;
        for (int i = 0; i < 6; ++i)
        {
            px[i] = planes[i].x;
            py[i] = planes[i].y;
            pz[i] = planes[i].z;
            pd[i] = planes[i].d;
        }
        cam_x = cx;
        cam_y = cy;
        cam_z = cz;
        frame_num = frame;
    }

    void end_frame()
    {
        if (++epoch == 0u)
        {
            memset(slot_epoch, 0, sizeof(slot_epoch));
            memset(skipped_hier_epoch, 0, sizeof(skipped_hier_epoch));
            memset(throttled_hier_epoch, 0, sizeof(throttled_hier_epoch));
            epoch = 1u;
        }
    }

    void mark_throttled_hier(const void* hier)
    {
        if (!hier) return;
        const unsigned base = (unsigned)(((uintptr_t)hier >> 6) & 63u);
        for (unsigned k = 0; k < 4u; ++k)
        {
            const unsigned idx = (base + k) & 63u;
            if (throttled_hier_epoch[idx] != epoch || throttled_hier[idx] == hier)
            {
                throttled_hier[idx] = hier;
                throttled_hier_epoch[idx] = epoch;
                return;
            }
        }
        throttled_hier[base] = hier;
        throttled_hier_epoch[base] = epoch;
    }

    bool was_hier_throttled(const void* hier) const
    {
        if (!hier) return false;
        const unsigned base = (unsigned)(((uintptr_t)hier >> 6) & 63u);
        for (unsigned k = 0; k < 4u; ++k)
        {
            const unsigned idx = (base + k) & 63u;
            if (throttled_hier_epoch[idx] == epoch && throttled_hier[idx] == hier)
                return true;
        }
        return false;
    }

    void mark_skipped_hier(const void* hier)
    {
        if (!hier) return;
        const unsigned base = (unsigned)(((uintptr_t)hier >> 6) & 63u);
        for (unsigned k = 0; k < 4u; ++k)
        {
            const unsigned idx = (base + k) & 63u;
            if (skipped_hier_epoch[idx] != epoch || skipped_hier[idx] == hier)
            {
                skipped_hier[idx] = hier;
                skipped_hier_epoch[idx] = epoch;
                return;
            }
        }
        skipped_hier[base] = hier;
        skipped_hier_epoch[base] = epoch;
    }

    bool was_hier_skipped(const void* hier) const
    {
        if (!hier) return false;
        const unsigned base = (unsigned)(((uintptr_t)hier >> 6) & 63u);
        for (unsigned k = 0; k < 4u; ++k)
        {
            const unsigned idx = (base + k) & 63u;
            if (skipped_hier_epoch[idx] == epoch && skipped_hier[idx] == hier)
                return true;
        }
        return false;
    }

    void mark_deferred(const void* model_ptr)
    {
        const unsigned base = (unsigned)(((uintptr_t)model_ptr >> 4) & 255u);
        for (unsigned k = 0; k < 4u; ++k)
        {
            const unsigned idx = (base + k) & 255u;
            if (slot_epoch[idx] != epoch || slots[idx] == model_ptr)
            {
                slots[idx] = model_ptr;
                slot_epoch[idx] = epoch;
                return;
            }
        }
        // Fallback overwrite on extreme collision.
        slots[base] = model_ptr;
        slot_epoch[base] = epoch;
    }

    bool consume_deferred(const void* model_ptr)
    {
        if (!model_ptr) return false;
        const unsigned base = (unsigned)(((uintptr_t)model_ptr >> 4) & 255u);
        for (unsigned k = 0; k < 4u; ++k)
        {
            const unsigned idx = (base + k) & 255u;
            if (slot_epoch[idx] == epoch && slots[idx] == model_ptr)
            {
                slot_epoch[idx] = 0u;
                return true;
            }
        }
        return false;
    }

    // Returns:
    //   0 = evaluate normally
    //   1 = skip due to distant visible LOD throttling (1/2 or 1/4 rate)
    //   2 = skip due to off-screen culling (recorded in deferred table for lazy eval on snap)
    int should_skip_eval_mode(const void* model_ptr, float x, float y, float z,
                              float radius, uint32_t entity_id,
                              bool allow_distant_throttle = true)
    {
        last_eval_throttled = false;
        if (!active || !model_ptr) return 0;
        // Never defer or throttle large bosses/sub-bosses (radius >= 5m, e.g. King Jellyfish
        // in JF04 or Flying Dutchman in GY04) so bone queries stay live even off-screen.
        if (radius >= 5.0f) return 0;
        const float r = (radius > 2.0f ? radius : 2.0f) * 1.6f + 3.0f;
        for (int i = 0; i < 6; ++i)
        {
            const float d = px[i] * x + py[i] * y + pz[i] * z + pd[i];
            if (d + r < 0.0f)
            {
                mark_deferred(model_ptr);
                return 2;
            }
        }
        // Disable visible 1/2..1/4 throttling during severe stalls so animations do not stutter.
        if (!allow_distant_throttle) return 0;
        const float dx = x - cam_x;
        const float dy = y - cam_y;
        const float dz = z - cam_z;
        const float d2 = dx * dx + dy * dy + dz * dz;
        const float r_pad = (radius > 0.0f) ? radius : 0.0f;
        // Under heavy robot crowds (>=12 visible skinned models, e.g. DB04), keep nearby
        // enemies (<=10m) at full 1:1 animation while staggering mid (10..22m, 1/2-rate)
        // and far (>22m, 1/4-rate) visual bone pose evaluation (zero AI/physics change).
        const float far_thr = (crowd_mode ? 22.0f : 36.0f) + r_pad;
        if (d2 > far_thr * far_thr)
        {
            last_eval_throttled = true;
            return (((frame_num + entity_id) & 3u) != 0u) ? 1 : 0;
        }
        const float mid_thr = (crowd_mode ? 10.0f : 18.0f) + r_pad;
        if (d2 > mid_thr * mid_thr)
        {
            last_eval_throttled = true;
            return (((frame_num + entity_id) & 1u) != 0u) ? 1 : 0;
        }
        return 0;
    }

    bool should_skip_eval(const void* model_ptr, float x, float y, float z,
                          float radius, uint32_t entity_id,
                          bool allow_distant_throttle = true)
    {
        return should_skip_eval_mode(model_ptr, x, y, z, radius, entity_id, allow_distant_throttle) != 0;
    }
};

#endif // BFBB_PSP_ANIM_LOD_H
