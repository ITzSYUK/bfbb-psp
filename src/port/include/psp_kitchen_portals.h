#pragma once

#include <math.h>

// Each rectangular aperture overestimates the opening in one opaque kitchen
// wall. The outer rectangle is inset into that wall. Rays that might pass an
// edge of the wall or the aperture stay visible.
struct PspKitchenPortal
{
    unsigned axis; // 0 = X wall (horizontal coordinate Z), 2 = Z wall (coordinate X)
    float direction, position;
    float wall_min, wall_max, opening_min, opening_max;
};

static const PspKitchenPortal PSP_KITCHEN_PORTALS[] = {
    {0, -1.0f, 32.889f, -8.95f, 3.40f, 0.50f, 2.92f},
    {2,  1.0f,  3.551f, 33.15f, 46.25f, 33.65f, 36.20f},
};
static const float PSP_KITCHEN_WALL_BOTTOM = 0.12f;
static const float PSP_KITCHEN_WALL_TOP = 5.90f;
static const float PSP_KITCHEN_OPENING_TOP = 3.23f;

struct PspPortalPlane
{
    float normal[3], distance;
};

struct PspPortalWall
{
    PspPortalPlane solid[5], opening[3];
    bool active;

    void begin(const PspKitchenPortal& wall, const float eye[3], float near_reach)
    {
        const unsigned axis = wall.axis;
        const unsigned across = 2u - axis;
        const float gap = (wall.position - eye[axis]) * wall.direction;
        active = gap > near_reach + 0.10f;
        if (!active) return;

        solid[0] = PspPortalPlane();
        solid[0].normal[axis] = wall.direction;
        solid[0].distance = -wall.position * wall.direction;
        solid[1] = edge(wall, eye, gap, across, wall.wall_min, 1.0f);
        solid[2] = edge(wall, eye, gap, across, wall.wall_max, -1.0f);
        solid[3] = edge(wall, eye, gap, 1, PSP_KITCHEN_WALL_BOTTOM, 1.0f);
        solid[4] = edge(wall, eye, gap, 1, PSP_KITCHEN_WALL_TOP, -1.0f);
        opening[0] = edge(wall, eye, gap, across, wall.opening_min, 1.0f);
        opening[1] = edge(wall, eye, gap, across, wall.opening_max, -1.0f);
        opening[2] = edge(wall, eye, gap, 1, PSP_KITCHEN_OPENING_TOP, -1.0f);
    }

    static PspPortalPlane edge(const PspKitchenPortal& wall, const float eye[3],
                               float gap, unsigned axis, float edge_pos, float sign)
    {
        PspPortalPlane plane = {};
        plane.normal[axis] = sign * gap;
        plane.normal[wall.axis] = -sign * (edge_pos - eye[axis]) * wall.direction;
        const float scale = 1.0f / sqrtf(plane.normal[axis] * plane.normal[axis] +
                                        plane.normal[wall.axis] * plane.normal[wall.axis]);
        plane.normal[axis] *= scale;
        plane.normal[wall.axis] *= scale;
        plane.distance = -plane.normal[axis] * eye[axis] - plane.normal[wall.axis] * eye[wall.axis];
        return plane;
    }

    static float evaluate(const PspPortalPlane& plane, const float center[3])
    {
        return plane.normal[0] * center[0] + plane.normal[1] * center[1] +
               plane.normal[2] * center[2] + plane.distance;
    }

    static float support(const PspPortalPlane& plane, const float extent[3], float radius)
    {
        if (!extent) return radius;
        return fabsf(plane.normal[0]) * extent[0] + fabsf(plane.normal[1]) * extent[1] +
               fabsf(plane.normal[2]) * extent[2];
    }

    bool occludes(const float center[3], const float extent[3], float radius) const
    {
        if (!active) return false;
        for (unsigned i = 0; i < 5; ++i)
        {
            if (!(evaluate(solid[i], center) > support(solid[i], extent, radius) + 0.025f))
                return false;
        }
        for (unsigned i = 0; i < 3; ++i)
        {
            if (evaluate(opening[i], center) < -support(opening[i], extent, radius) - 0.025f)
                return true;
        }
        return false;
    }
};

struct PspKitchenPortals
{
    PspPortalWall walls[2];
    bool active;

    void begin(float x, float y, float z, float near_reach)
    {
        // Start on the kitchen side of both walls. Other rooms, elevated
        // cameras and doorway transitions use the original visibility path.
        active = x > 33.80f && x < 45.35f && y > 0.20f && y < 5.75f &&
                 z > -8.45f && z < 2.65f && near_reach > 0.0f;
        if (!active) return;
        const float eye[] = { x, y, z };
        walls[0].begin(PSP_KITCHEN_PORTALS[0], eye, near_reach);
        walls[1].begin(PSP_KITCHEN_PORTALS[1], eye, near_reach);
        active = walls[0].active || walls[1].active;
    }

    bool occludes(float x, float y, float z, const float extent[3], float radius) const
    {
        if (!active) return false;
        const float center[] = { x, y, z };
        return walls[0].occludes(center, extent, radius) || walls[1].occludes(center, extent, radius);
    }
};
