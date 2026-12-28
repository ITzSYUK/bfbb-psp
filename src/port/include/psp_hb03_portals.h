#pragma once

#include <math.h>
#include <string.h>

// Conservative portal culling for Squidward's house interior (HB03).
// HB03.HOP embeds a 524x489m Bikini Bottom exterior diorama (59 JSP atomics,
// ~7765 tris) outside the 13x6x13m room. The only openings to the outside are
// two circular portholes along the diagonal (+X,+Z) wall. When the camera is
// inside the room, any exterior geometry beyond the window horizon or outside
// both conservative porthole view pyramids is occluded while keeping the exact
// view through both portholes intact.
struct PspHb03WindowPyramid
{
    // Plane 0: window front plane (normal along ray away from eye)
    // Planes 1..4: left, right, top, bottom inward-facing side planes through eye
    float nx[5], ny[5], nz[5], d[5];
    float anx[5], any[5], anz[5];
    bool active;

    void build(float ex, float ey, float ez, float wx, float wy, float wz, float win_r)
    {
        const float vx = wx - ex;
        const float vy = wy - ey;
        const float vz = wz - ez;
        const float dist = sqrtf(vx * vx + vy * vy + vz * vz);
        if (dist <= win_r + 0.15f)
        {
            // Camera right at the porthole: stay conservative (disable culling).
            active = false;
            return;
        }
        const float ux = vx / dist;
        const float uy = vy / dist;
        const float uz = vz / dist;

        // Orthonormal basis (rx,ry,rz) and (px,py,pz) perpendicular to u.
        float rx = uz;
        float ry = 0.0f;
        float rz = -ux;
        float rl = sqrtf(rx * rx + rz * rz);
        if (rl < 1e-4f)
        {
            active = false;
            return;
        }
        rx /= rl;
        rz /= rl;
        const float px = uy * rz - uz * ry;
        const float py = uz * rx - ux * rz;
        const float pz = ux * ry - uy * rx;

        const float sin_a = win_r / dist;
        const float cos_sq = 1.0f - sin_a * sin_a;
        if (cos_sq <= 1e-4f)
        {
            active = false;
            return;
        }
        const float tan_a = sin_a / sqrtf(cos_sq);

        // Plane 0: in front of window (depth >= dist - win_r)
        nx[0] = ux; ny[0] = uy; nz[0] = uz;
        d[0] = -(ux * ex + uy * ey + uz * ez) - (dist - win_r);

        // Planes 1..4: inward normals of square pyramid bounding the circular porthole
        const float raw[4][3] = {
            { tan_a * ux - rx, tan_a * uy - ry, tan_a * uz - rz },
            { tan_a * ux + rx, tan_a * uy + ry, tan_a * uz + rz },
            { tan_a * ux - px, tan_a * uy - py, tan_a * uz - pz },
            { tan_a * ux + px, tan_a * uy + py, tan_a * uz + pz },
        };
        for (int i = 0; i < 4; ++i)
        {
            const float lx = raw[i][0], ly = raw[i][1], lz = raw[i][2];
            const float l = sqrtf(lx * lx + ly * ly + lz * lz);
            const float inv = l > 1e-6f ? (1.0f / l) : 1.0f;
            nx[i + 1] = lx * inv;
            ny[i + 1] = ly * inv;
            nz[i + 1] = lz * inv;
            d[i + 1] = -(nx[i + 1] * ex + ny[i + 1] * ey + nz[i + 1] * ez);
        }
        for (int i = 0; i < 5; ++i)
        {
            anx[i] = fabsf(nx[i]);
            any[i] = fabsf(ny[i]);
            anz[i] = fabsf(nz[i]);
        }
        active = true;
    }

    bool intersects_sphere(float cx, float cy, float cz, float r) const
    {
        if (!active) return true;
        const float margin = r + 0.05f;
        for (int i = 0; i < 5; ++i)
        {
            if (nx[i] * cx + ny[i] * cy + nz[i] * cz + d[i] + margin < 0.0f)
                return false;
        }
        return true;
    }

    bool intersects_aabb(float cx, float cy, float cz, float ex, float ey, float ez) const
    {
        if (!active) return true;
        for (int i = 0; i < 5; ++i)
        {
            const float sup = anx[i] * ex + any[i] * ey + anz[i] * ez + 0.05f;
            if (nx[i] * cx + ny[i] * cy + nz[i] * cz + d[i] + sup < 0.0f)
                return false;
        }
        return true;
    }
};

struct PspHb03Portals
{
    PspHb03WindowPyramid windows[2];
    bool active;

    // Room bounds of Squidward's interior: X[-39.35..-25.88], Y[0.01..6.12], Z[0.50..13.45].
    static bool camera_in_room(float x, float y, float z)
    {
        return x >= -39.8f && x <= -25.4f &&
               y >= -0.4f && y <= 6.4f &&
               z >= 0.0f && z <= 14.0f;
    }

    static bool aabb_in_room(float cx, float cy, float cz, float ex, float ey, float ez)
    {
        // Exclude giant exterior street terrain sitting below Squidward's floor (Y <= 0.15, span > 20m).
        if (cy + ey <= 0.15f && (ex > 10.0f || ez > 10.0f)) return false;
        return (cx + ex >= -39.6f && cx - ex <= -25.6f &&
                cy + ey >= -0.1f && cy - ey <= 6.3f &&
                cz + ez >= 0.2f && cz - ez <= 13.8f);
    }

    static bool sphere_in_room(float cx, float cy, float cz, float r)
    {
        // Large exterior street slabs have radius > 12m; let AABB-level mesh test decide them.
        if (r > 12.0f) return false;
        const float dx = (cx < -39.6f) ? (-39.6f - cx) : ((cx > -25.6f) ? (cx - -25.6f) : 0.0f);
        const float dy = (cy < -0.1f) ? (-0.1f - cy) : ((cy > 6.3f) ? (cy - 6.3f) : 0.0f);
        const float dz = (cz < 0.2f) ? (0.2f - cz) : ((cz > 13.8f) ? (cz - 13.8f) : 0.0f);
        return (dx * dx + dy * dy + dz * dz) <= (r * r);
    }

    // Beyond 55m from Squidward's room center (-32.6, 2.0, 7.0), exterior HB01 street
    // geometry is unseen through the small portholes (only nearby sand + sky are visible).
    static bool exterior_too_far_sphere(float cx, float cy, float cz, float r)
    {
        const float dx = cx - (-32.6f);
        const float dy = cy - 2.0f;
        const float dz = cz - 7.0f;
        const float limit = 55.0f + r;
        return (dx * dx + dy * dy + dz * dz) > (limit * limit);
    }

    static bool exterior_too_far_aabb(float cx, float cy, float cz, float ex, float ey, float ez)
    {
        const float minx = cx - ex, maxx = cx + ex;
        const float miny = cy - ey, maxy = cy + ey;
        const float minz = cz - ez, maxz = cz + ez;
        const float dx = (-32.6f < minx) ? (minx - (-32.6f)) : ((-32.6f > maxx) ? (-32.6f - maxx) : 0.0f);
        const float dy = (2.0f < miny) ? (miny - 2.0f) : ((2.0f > maxy) ? (2.0f - maxy) : 0.0f);
        const float dz = (7.0f < minz) ? (minz - 7.0f) : ((7.0f > maxz) ? (7.0f - maxz) : 0.0f);
        return (dx * dx + dy * dy + dz * dz) > (55.0f * 55.0f);
    }

    bool begin(const char* scene, float ex, float ey, float ez, bool enabled, bool eligible)
    {
        active = false;
        if (!enabled || !eligible || !scene || strcmp(scene, "HB03") != 0) return false;
        if (!camera_in_room(ex, ey, ez)) return false;
        // Exact porthole centers from HB03.HOP with generous radius (1.45m > glass opening ~1.1m).
        windows[0].build(ex, ey, ez, -31.447f, 2.400f, 10.966f, 1.45f);
        windows[1].build(ex, ey, ez, -28.354f, 2.420f,  7.779f, 1.45f);
        if (!windows[0].active || !windows[1].active) return false;
        active = true;
        return true;
    }

    void end() { active = false; }

    bool occludes_sphere(float cx, float cy, float cz, float r) const
    {
        if (!active || !(r > 0.0f)) return false;
        if (sphere_in_room(cx, cy, cz, r)) return false;
        // Large interior meshes (r > 12m) that intersect the room box must defer to AABB tests.
        if (r > 12.0f)
        {
            const float dx = (cx < -39.6f) ? (-39.6f - cx) : ((cx > -25.6f) ? (cx - -25.6f) : 0.0f);
            const float dy = (cy < -0.1f) ? (-0.1f - cy) : ((cy > 6.3f) ? (cy - 6.3f) : 0.0f);
            const float dz = (cz < 0.2f) ? (0.2f - cz) : ((cz > 13.8f) ? (cz - 13.8f) : 0.0f);
            if ((dx * dx + dy * dy + dz * dz) <= (r * r)) return false;
        }
        if (exterior_too_far_sphere(cx, cy, cz, r)) return true;
        return !windows[0].intersects_sphere(cx, cy, cz, r) &&
               !windows[1].intersects_sphere(cx, cy, cz, r);
    }

    bool occludes_aabb(float cx, float cy, float cz, float ex, float ey, float ez) const
    {
        if (!active) return false;
        if (aabb_in_room(cx, cy, cz, ex, ey, ez)) return false;
        if (exterior_too_far_aabb(cx, cy, cz, ex, ey, ez)) return true;
        return !windows[0].intersects_aabb(cx, cy, cz, ex, ey, ez) &&
               !windows[1].intersects_aabb(cx, cy, cz, ex, ey, ez);
    }
};
