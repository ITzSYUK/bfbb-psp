#pragma once

#include <math.h>
#include <string.h>

// Software Occlusion Culling (Approach A: Conservative 3D Vertical Occluder Quads / Umbra Frusta).
// Each quad is a double-sided vertical wall (x0,z0)-(x1,z1) with Y in [y0, y1],
// strictly verified against full opaque JSP geometry (0 leak pixels, 0 false culls
// with 0.4m safety inset on ends and top, including +4m elevated jump cameras).
struct PspOccluderQuad
{
    float x0, z0;
    float x1, z1;
    float y0, y1;
};

struct PspOccluderUmbra
{
    // Plane 0: quad plane (ny == 0, oriented away from camera into shadow volume)
    float fx, fz, fd, afx, afz;
    // Planes 1-2: left/right vertical silhouette planes through eye (ny == 0)
    float lx, lz, ld, alx, alz;
    float rx, rz, rd, arx, arz;
    // Planes 3-4: top/bottom silhouette planes through eye
    float tx, ty, tz, td, atx, aty, atz;
    float bx, by, bz, bd, abx, aby, abz;
    float score;
};

enum { PSP_OCCLUDER_MAX_ACTIVE = 6 };

inline const PspOccluderQuad* psp_occluder_cull_lookup(const char* scene, unsigned int* out_count)
{
    if (out_count) *out_count = 0;
    if (!scene) return 0;

    if (strcmp(scene, "HB01") == 0)
    {
        // 21 verified 0-leak / 0-false-cull vertical occluder quads (Chum Bucket,
        // SpongeBob/Squidward houses, hills & rock ridges separating Hub zones,
        // including 5 large 21-direction inscribed solid occluders).
        static const PspOccluderQuad kHb01Quads[21] = {
            {  -3.60f, -35.80f,   2.60f, -35.80f,  4.84f, 15.80f },
            { -56.75f,  -5.65f, -56.75f,   4.05f, -0.35f,  7.70f },
            {  22.99f,  -3.56f,  36.01f,   9.46f, -5.00f,  5.50f },
            { -44.16f,  -3.21f, -36.84f,   4.11f,  1.62f,  4.80f },
            {  18.25f, -63.65f,  18.25f, -32.95f,  0.95f,  6.20f },
            { -66.75f,  18.35f, -66.75f,  65.05f, -4.44f,  3.40f },
            { -41.30f,  -7.85f, -34.70f,  -1.25f, -0.74f,  4.10f },
            {  28.34f,   1.79f,  33.16f,   6.61f,  1.78f,  9.80f },
            {  29.78f,  15.17f,  36.72f,   8.23f,  0.00f,  6.90f },
            { -70.22f,   2.67f, -63.28f,  -4.27f, -0.13f, 12.60f },
            { -56.75f,  -1.15f, -56.75f,   2.05f,  0.00f, 17.20f },
            {  12.40f, -35.80f,  24.10f, -35.80f,  3.98f,  7.60f },
            {  33.25f,   4.35f,  33.25f,   9.05f,  1.07f, 11.20f },
            { -66.60f,  -0.80f, -54.40f,  -0.80f, -5.00f, 17.20f },
            {  -1.75f, -40.65f,  -1.75f, -33.45f,  4.84f, 17.20f },
            {  78.25f, -11.15f,  78.25f,  -7.95f,  1.11f,  6.20f },
            { -67.39f,  -0.74f, -54.59f,  -0.74f,  0.55f, 13.35f },
            {  -1.99f, -40.14f,  -1.99f, -33.34f,  6.55f, 17.35f },
            { -43.39f,   5.26f, -36.59f,   5.26f,  2.55f, 11.35f },
            { -28.99f, -46.14f, -28.99f, -35.34f,  6.55f, 11.35f },
            { -43.99f,  17.86f, -43.99f,  24.66f,  4.55f, 11.35f },
        };
        if (out_count) *out_count = 21;
        return kHb01Quads;
    }

    if (strcmp(scene, "GL01") == 0)
    {
        // 9 strictly verified 0-leak solid sand-cliff/structure occluders in Goo Lagoon Beach
        // (8 21-direction inscribed hill-core quads + 1 planar wall).
        static const PspOccluderQuad kGl01Quads[9] = {
            { -13.73f, -28.18f, -13.73f, -16.58f, 12.74f, 24.34f },
            { -14.53f, -28.38f,  -4.93f, -28.38f, 12.74f, 24.34f },
            {  -4.73f, -28.18f,  -4.73f, -18.58f, 16.74f, 24.34f },
            {  31.27f, -22.18f,  31.27f, -10.58f,  6.74f, 12.34f },
            {   3.47f,  10.62f,  13.07f,  10.62f,  6.74f, 12.34f },
            {   1.27f, -68.18f,   1.27f, -60.58f,  8.74f, 14.34f },
            {  22.27f, -56.18f,  22.27f, -46.58f, 10.74f, 14.34f },
            {  31.47f, -10.38f,  37.07f, -10.38f,  8.74f, 14.34f },
            {  23.60f,  32.00f,  28.40f,  32.00f,  4.25f,  7.40f },
        };
        if (out_count) *out_count = 9;
        return kGl01Quads;
    }

    if (strcmp(scene, "BB01") == 0)
    {
        // 30 strictly verified 0-leak / 0-false-cull vertical occluder quads inside
        // Downtown Bikini Bottom skyscrapers & street-corner buildings (0.6m fine-grid
        // 15-angle ray-verified, >=0.6m edge/top inset, clear of all playable entities).
        static const PspOccluderQuad kBb01Quads[30] = {
            {   37.05f,  -59.68f,   29.42f,  -52.04f,   0.25f,  41.40f },
            {    0.00f,  -78.40f,    0.00f,  -71.60f,   0.25f,  41.40f },
            {   -8.77f,  -51.19f,   -2.55f,  -44.97f,   0.25f,  31.40f },
            {   -5.37f,  -51.19f,  -11.60f,  -44.97f,   0.25f,  31.40f },
            {   18.00f,  -60.40f,   18.00f,  -55.60f,   0.25f,  41.40f },
            {  -11.60f,    8.20f,   -6.79f,   13.01f,   0.25f,  27.40f },
            {   26.00f,   49.60f,   26.00f,   72.40f,   0.25f,   7.40f },
            {    1.70f,  -29.98f,   -3.11f,  -25.17f,   2.25f,  25.40f },
            {  -12.00f,  -50.40f,  -12.00f,  -45.60f,   0.25f,  31.40f },
            {  -10.40f,  -18.00f,   -5.60f,  -18.00f,   0.25f,  31.40f },
            {  -28.40f,   48.00f,  -13.60f,   48.00f,   0.25f,   9.40f },
            {   37.60f,   12.00f,   42.40f,   12.00f,   2.25f,  29.40f },
            {   38.00f,  -30.40f,   38.00f,  -25.60f,   0.25f,  27.40f },
            {   -4.00f,  -30.40f,   -4.00f,  -25.60f,   4.25f,  25.40f },
            {  -49.78f,  -18.67f,  -42.14f,  -11.03f,   0.25f,   9.40f },
            {  -48.40f,  -12.00f,  -41.60f,  -12.00f,   0.25f,   9.40f },
            {   25.60f,  -12.00f,   32.40f,  -12.00f,   0.25f,   9.40f },
            {   28.00f,  -17.25f,   32.81f,  -12.45f,   0.25f,   9.40f },
            {   26.00f,  -16.40f,   26.00f,   -9.60f,   0.25f,   9.40f },
            {   35.07f,   18.10f,   42.71f,   25.74f,   0.25f,   5.40f },
            {  -34.40f,   20.00f,  -27.60f,   20.00f,   2.25f,   9.40f },
            // Previously verified mid-street building cores retained for cross-angle coverage
            {  -11.33f,   13.27f,   -6.83f,   13.27f,  -0.32f,  15.60f },
            {   -1.58f,  -33.28f,   -1.58f,  -25.18f,  -0.53f,  17.10f },
            {   28.42f,    9.12f,   28.42f,   12.42f,  -4.61f,  15.10f },
            {   25.42f,  -29.73f,   28.92f,  -26.23f,  -0.51f,  15.10f },
            {  -21.58f,   44.92f,  -21.58f,   54.12f,  -1.38f,   7.60f },
            {  -31.58f,   19.82f,  -31.58f,   26.72f,  -0.26f,   5.60f },
            {   39.87f,  -16.73f,   44.47f,  -16.73f,  -0.27f,   8.60f },
            {  -35.80f,  -30.95f,  -29.86f,  -25.01f,  -0.36f,  13.60f },
            {  -39.53f,    8.27f,  -36.13f,    8.27f,  -0.29f,   8.10f },
        };
        if (out_count) *out_count = 30;
        return kBb01Quads;
    }

    if (strcmp(scene, "RB02") == 0)
    {
        // 4 strictly verified 0-leak cliff/building walls in Rock Bottom Museum.
        static const PspOccluderQuad kRb02Quads[4] = {
            {   18.67f,   37.90f,    5.37f,   51.19f,   0.25f,  17.40f },
            {  -14.42f,   42.14f,   -5.37f,   51.19f,   0.25f,  17.40f },
            {  -20.00f,   15.60f,  -20.00f,   34.40f,  14.25f,  25.40f },
            {  -20.00f,  -40.40f,  -20.00f,  -25.60f,   4.25f,  17.40f },
        };
        if (out_count) *out_count = 4;
        return kRb02Quads;
    }

    if (strcmp(scene, "GL03") == 0)
    {
        // 10 strictly verified 0-leak solid cliff/structure walls in Goo Lagoon Pier.
        static const PspOccluderQuad kGl03Quads[10] = {
            {  -32.81f,   26.59f,  -22.34f,   37.05f,  12.25f,  17.40f },
            {   37.60f,   44.00f,   46.40f,   44.00f,  14.25f,  21.40f },
            {  -26.40f,   32.00f,  -21.60f,   32.00f,  12.25f,  23.40f },
            {   -9.62f, -109.18f,  -14.42f, -104.37f,   0.25f,   5.40f },
            {  -29.42f,   23.76f,  -32.81f,   27.15f,  12.25f,  19.40f },
            {  -56.00f,  -18.40f,  -56.00f,   -7.60f,   8.25f,  11.40f },
            {    0.00f,  -32.40f,    0.00f,  -25.60f,  18.25f,  21.40f },
            {   -2.55f,  -28.57f,   -7.35f,  -23.76f,  18.25f,  21.40f },
            {    1.13f,  -32.81f,    5.94f,  -28.00f,  18.25f,  21.40f },
            {    8.77f,   -3.11f,    5.37f,    0.28f,  18.25f,  21.40f },
        };
        if (out_count) *out_count = 10;
        return kGl03Quads;
    }

    if (strcmp(scene, "JF01") == 0)
    {
        // 11 strictly verified 0-leak canyon/rock ridge occluders in Jellyfish Rock.
        static const PspOccluderQuad kJf01Quads[11] = {
            {   29.42f,  -41.30f,   35.64f,  -35.07f,  -1.75f,   7.40f },
            {  -28.57f, -124.73f,  -20.93f, -117.10f,  34.25f,  41.40f },
            {   28.00f,  -68.17f,   32.81f,  -63.36f,  -1.75f,   9.40f },
            {   47.60f,  -64.00f,   52.40f,  -64.00f,  -1.75f,  11.40f },
            {   71.60f,  -34.00f,   78.40f,  -34.00f,   0.25f,   7.40f },
            {   64.00f,    1.60f,   64.00f,    8.40f,  12.25f,  17.40f },
            {   38.00f,  -38.40f,   38.00f,  -33.60f,  -3.75f,   3.40f },
            {  -14.40f,  -98.00f,   -9.60f,  -98.00f,  32.25f,  39.40f },
            {   14.00f,  -56.40f,   14.00f,  -51.60f,   2.25f,   7.40f },
            {   82.00f,  -34.40f,   82.00f,  -29.60f,  -1.75f,   3.40f },
            {   46.00f,  -64.40f,   46.00f,  -57.60f,  -1.75f,   1.40f },
        };
        if (out_count) *out_count = 11;
        return kJf01Quads;
    }

    return 0;
}

inline bool psp_occluder_build_umbra(float px, float py, float pz,
                                     float atx, float aty, float atz,
                                     float near_z, const PspOccluderQuad& q,
                                     PspOccluderUmbra& out)
{
    const float midy = 0.5f * (q.y0 + q.y1);
    const float v0z = (q.x0 - px) * atx + (midy - py) * aty + (q.z0 - pz) * atz;
    const float v1z = (q.x1 - px) * atx + (midy - py) * aty + (q.z1 - pz) * atz;
    if (v0z <= near_z || v1z <= near_z) return false;

    const float dx = q.x1 - q.x0;
    const float dz = q.z1 - q.z0;
    const float len = sqrtf(dx * dx + dz * dz);
    if (len < 1e-3f) return false;

    float nx = -dz / len;
    float nz = dx / len;
    float d = -(nx * q.x0 + nz * q.z0);
    const float cam_side = nx * px + nz * pz + d;
    const float abs_side = fabsf(cam_side);
    if (abs_side < 0.35f) return false; // edge-on

    float ax0 = q.x0, az0 = q.z0, ax1 = q.x1, az1 = q.z1;
    if (cam_side > 0.0f)
    {
        nx = -nx;
        nz = -nz;
        d = -d;
        ax0 = q.x1; az0 = q.z1;
        ax1 = q.x0; az1 = q.z0;
    }
    out.fx = nx;
    out.fz = nz;
    out.fd = d;
    out.afx = fabsf(nx);
    out.afz = fabsf(nz);

    const float midx = 0.5f * (ax0 + ax1);
    const float midz = 0.5f * (az0 + az1);
    const float bx = midx + (midx - px);
    const float by = midy + (midy - py);
    const float bz = midz + (midz - pz);

    // Left vertical silhouette plane (ny == 0)
    {
        const float vx = ax0 - px, vz = az0 - pz;
        const float vl = sqrtf(vx * vx + vz * vz);
        if (vl < 1e-4f) return false;
        float sx = -vz / vl, sz = vx / vl;
        float sd = -(sx * px + sz * pz);
        if (sx * bx + sz * bz + sd < 0.0f) { sx = -sx; sz = -sz; sd = -sd; }
        out.lx = sx; out.lz = sz; out.ld = sd;
        out.alx = fabsf(sx); out.alz = fabsf(sz);
    }
    // Right vertical silhouette plane (ny == 0)
    {
        const float vx = ax1 - px, vz = az1 - pz;
        const float vl = sqrtf(vx * vx + vz * vz);
        if (vl < 1e-4f) return false;
        float sx = -vz / vl, sz = vx / vl;
        float sd = -(sx * px + sz * pz);
        if (sx * bx + sz * bz + sd < 0.0f) { sx = -sx; sz = -sz; sd = -sd; }
        out.rx = sx; out.rz = sz; out.rd = sd;
        out.arx = fabsf(sx); out.arz = fabsf(sz);
    }
    // Top silhouette plane through eye, (ax0, y1, az0), (ax1, y1, az1)
    {
        const float ux = ax0 - px, uy = q.y1 - py, uz = az0 - pz;
        const float vx = ax1 - px, vy = q.y1 - py, vz = az1 - pz;
        float cx = uy * vz - uz * vy;
        float cy = uz * vx - ux * vz;
        float cz = ux * vy - uy * vx;
        const float l = sqrtf(cx * cx + cy * cy + cz * cz);
        if (l < 1e-5f) return false;
        cx /= l; cy /= l; cz /= l;
        float cd = -(cx * px + cy * py + cz * pz);
        if (cx * bx + cy * by + cz * bz + cd < 0.0f) { cx = -cx; cy = -cy; cz = -cz; cd = -cd; }
        out.tx = cx; out.ty = cy; out.tz = cz; out.td = cd;
        out.atx = fabsf(cx); out.aty = fabsf(cy); out.atz = fabsf(cz);
    }
    // Bottom silhouette plane through eye, (ax0, y0, az0), (ax1, y0, az1)
    {
        const float ux = ax0 - px, uy = q.y0 - py, uz = az0 - pz;
        const float vx = ax1 - px, vy = q.y0 - py, vz = az1 - pz;
        float cx = uy * vz - uz * vy;
        float cy = uz * vx - ux * vz;
        float cz = ux * vy - uy * vx;
        const float l = sqrtf(cx * cx + cy * cy + cz * cz);
        if (l < 1e-5f) return false;
        cx /= l; cy /= l; cz /= l;
        float cd = -(cx * px + cy * py + cz * pz);
        if (cx * bx + cy * by + cz * bz + cd < 0.0f) { cx = -cx; cy = -cy; cz = -cz; cd = -cd; }
        out.bx = cx; out.by = cy; out.bz = cz; out.bd = cd;
        out.abx = fabsf(cx); out.aby = fabsf(cy); out.abz = fabsf(cz);
    }

    const float dmx = midx - px, dmy = midy - py, dmz = midz - pz;
    const float dist2 = dmx * dmx + dmy * dmy + dmz * dmz;
    const float dist = sqrtf(dist2);
    out.score = len * (q.y1 - q.y0) * abs_side / ((dist + 0.1f) * (dist2 + 1.0f));
    return out.score > 0.015f;
}

struct PspOccluderCull
{
    bool enabled;
    unsigned int active_count;
    PspOccluderUmbra umbras[PSP_OCCLUDER_MAX_ACTIVE];

    unsigned int begin_with_quads(const PspOccluderQuad* quads, unsigned int quad_count,
                                  float px, float py, float pz,
                                  float atx, float aty, float atz,
                                  float near_z, bool eligible, bool screen,
                                  bool cutscene, bool room_cull_active)
    {
        active_count = 0;
        if (!enabled || !eligible || !screen || cutscene || room_cull_active || !quads || !quad_count)
        {
            return 0;
        }
        for (unsigned int i = 0; i < quad_count; ++i)
        {
            PspOccluderUmbra u;
            if (!psp_occluder_build_umbra(px, py, pz, atx, aty, atz, near_z, quads[i], u))
            {
                continue;
            }
            if (active_count < PSP_OCCLUDER_MAX_ACTIVE)
            {
                umbras[active_count++] = u;
            }
            else
            {
                // Keep top PSP_OCCLUDER_MAX_ACTIVE by projected area score
                unsigned int worst = 0;
                for (unsigned int k = 1; k < PSP_OCCLUDER_MAX_ACTIVE; ++k)
                {
                    if (umbras[k].score < umbras[worst].score) worst = k;
                }
                if (u.score > umbras[worst].score)
                {
                    umbras[worst] = u;
                }
            }
        }
        // Insertion sort descending by score so largest occluders test first for earliest reject
        for (unsigned int i = 1; i < active_count; ++i)
        {
            PspOccluderUmbra key = umbras[i];
            unsigned int j = i;
            while (j > 0 && umbras[j - 1].score < key.score)
            {
                umbras[j] = umbras[j - 1];
                --j;
            }
            umbras[j] = key;
        }
        return active_count;
    }

    unsigned int begin(const char* scene,
                       float px, float py, float pz,
                       float atx, float aty, float atz,
                       float near_z, bool eligible, bool screen,
                       bool cutscene, bool room_cull_active)
    {
        unsigned int count = 0;
        const PspOccluderQuad* quads = psp_occluder_cull_lookup(scene, &count);
        return begin_with_quads(quads, count, px, py, pz, atx, aty, atz, near_z,
                                eligible, screen, cutscene, room_cull_active);
    }

    void end()
    {
        active_count = 0;
    }

    bool sphere_visible(float cx, float cy, float cz, float r) const
    {
        if (active_count == 0 || !(r > 0.0f)) return true; // conservative for zero/neg/NaN radius
        for (unsigned int i = 0; i < active_count; ++i)
        {
            const PspOccluderUmbra& u = umbras[i];
            if (!(u.fx * cx + u.fz * cz + u.fd >= r)) continue;
            if (!(u.lx * cx + u.lz * cz + u.ld >= r)) continue;
            if (!(u.rx * cx + u.rz * cz + u.rd >= r)) continue;
            if (!(u.tx * cx + u.ty * cy + u.tz * cz + u.td >= r)) continue;
            if (!(u.bx * cx + u.by * cy + u.bz * cz + u.bd >= r)) continue;
            return false;
        }
        return true;
    }

    bool aabb_visible(float cx, float cy, float cz, float ex, float ey, float ez) const
    {
        if (active_count == 0) return true;
        for (unsigned int i = 0; i < active_count; ++i)
        {
            const PspOccluderUmbra& u = umbras[i];
            if (!(u.fx * cx + u.fz * cz + u.fd >= u.afx * ex + u.afz * ez)) continue;
            if (!(u.lx * cx + u.lz * cz + u.ld >= u.alx * ex + u.alz * ez)) continue;
            if (!(u.rx * cx + u.rz * cz + u.rd >= u.arx * ex + u.arz * ez)) continue;
            if (!(u.tx * cx + u.ty * cy + u.tz * cz + u.td >= u.atx * ex + u.aty * ey + u.atz * ez)) continue;
            if (!(u.bx * cx + u.by * cy + u.bz * cz + u.bd >= u.abx * ex + u.aby * ey + u.abz * ez)) continue;
            return false;
        }
        return true;
    }
};
