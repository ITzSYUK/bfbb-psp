#pragma once

#include <string.h>

struct PspRoomBox
{
    float min_x, min_y, min_z;
    float max_x, max_y, max_z;

    bool contains(float x, float y, float z) const
    {
        return x >= min_x && x <= max_x &&
               y >= min_y && y <= max_y &&
               z >= min_z && z <= max_z;
    }

    bool intersects_sphere(float cx, float cy, float cz, float r) const
    {
        if (!(r > 0.0f)) return true; // conservative for zero/negative/NaN radius
        float dx = (cx < min_x) ? (min_x - cx) : ((cx > max_x) ? (cx - max_x) : 0.0f);
        float dy = (cy < min_y) ? (min_y - cy) : ((cy > max_y) ? (cy - max_y) : 0.0f);
        float dz = (cz < min_z) ? (min_z - cz) : ((cz > max_z) ? (cz - max_z) : 0.0f);
        return (dx * dx + dy * dy + dz * dz) <= (r * r);
    }
};

// Enclosed disjoint rooms connected only via intra-scene teleporters (PORT).
// Each box is padded generously inside the 12-40m empty voids separating the
// rooms so wall-hugging cameras stay inside while sibling rooms remain outside.
// Cameras outside every box (e.g. STARTCAM, TV Studio) fall back to active=false.
inline int psp_room_cull_lookup(const char* scene, float cam_x, float cam_y, float cam_z, PspRoomBox* out_box)
{
    if (!scene) return -1;
    if (strcmp(scene, "HB02") == 0)
    {
        static const PspRoomBox kHb02Rooms[3] = {
            // 0: Bedroom (actual X[-32.8..-21.7] Y[-0.8..10.0] Z[-16.5..-2.6])
            { -36.0f, -4.0f, -20.0f, -18.0f, 14.0f,  2.0f },
            // 1: Library / Attic (actual X[-22.2..3.6] Y[-1.0..30.0] Z[15.0..40.9])
            { -26.0f, -4.0f,  11.0f,   7.0f, 34.0f, 45.0f },
            // 2: Living Room + Kitchen + Bathroom (actual X[18.7..49.4] Y[-0.9..7.3] Z[-9.2..12.9])
            {  15.0f, -4.0f, -13.0f,  53.0f, 12.0f, 16.5f },
        };
        for (int i = 0; i < 3; ++i)
        {
            if (kHb02Rooms[i].contains(cam_x, cam_y, cam_z))
            {
                if (out_box) *out_box = kHb02Rooms[i];
                return i;
            }
        }
    }
    return -1;
}

struct PspRoomCull
{
    bool enabled;
    bool active;
    int zone_index;
    PspRoomBox box;

    bool begin(const char* scene, float cam_x, float cam_y, float cam_z,
               bool eligible, bool screen, bool cutscene)
    {
        active = false;
        zone_index = -1;
        if (!enabled || !eligible || !screen || cutscene) return false;
        const int idx = psp_room_cull_lookup(scene, cam_x, cam_y, cam_z, &box);
        if (idx < 0) return false;
        zone_index = idx;
        active = true;
        return true;
    }

    void end()
    {
        active = false;
        zone_index = -1;
    }

    bool sphere_visible(float cx, float cy, float cz, float r) const
    {
        return !active || box.intersects_sphere(cx, cy, cz, r);
    }
};
