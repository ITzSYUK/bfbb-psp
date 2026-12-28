#ifndef BFBB_PSP_CSN_NEAR_H
#define BFBB_PSP_CSN_NEAR_H

#include <math.h>
#include <stdint.h>

// Exact frustum-clipped minimum-Z probe for cutscene adaptive near_z.
//
// In cutscenes where the camera sits right above/beside ground or cover geometry
// (e.g. JF04 cin_jf_kingjelly_open as SpongeBob peeks over the grassy hill),
// coarse AABB tracking ignores chunks overlapping the camera (z_min <= 0.12m)
// and skips guard-clipped chunks altogether. That lets s_csn_near_z climb to
// the character's distance (~1.2m), slicing a clean hole right through the
// foreground hill so the character behind it shows through.
//
// Clipping each triangle of those few near-camera chunks against the fixed
// minimum plane (z >= min_z, independent of the current s_active_near_z) and
// the 4 side frustum planes yields the exact visible foreground depth without
// oscillation, while still ignoring back/side room walls outside the view.

struct PspCsnVec3
{
    float x, y, z;
};

inline int psp_csn_clip_poly_plane(const PspCsnVec3* in_pts, int in_count,
                                   PspCsnVec3* out_pts, int max_out,
                                   float nx, float ny, float nz, float d)
{
    if (in_count < 3) return 0;
    int out_count = 0;
    PspCsnVec3 prev = in_pts[in_count - 1];
    float prev_d = nx * prev.x + ny * prev.y + nz * prev.z + d;
    bool prev_in = (prev_d >= 0.0f);

    for (int i = 0; i < in_count; ++i)
    {
        const PspCsnVec3 curr = in_pts[i];
        const float curr_d = nx * curr.x + ny * curr.y + nz * curr.z + d;
        const bool curr_in = (curr_d >= 0.0f);

        if (curr_in != prev_in)
        {
            const float denom = prev_d - curr_d;
            float t = (fabsf(denom) > 1e-8f) ? (prev_d / denom) : 0.0f;
            if (t < 0.0f) t = 0.0f;
            else if (t > 1.0f) t = 1.0f;
            if (out_count < max_out)
            {
                out_pts[out_count].x = prev.x + (curr.x - prev.x) * t;
                out_pts[out_count].y = prev.y + (curr.y - prev.y) * t;
                out_pts[out_count].z = prev.z + (curr.z - prev.z) * t;
                ++out_count;
            }
        }
        if (curr_in && out_count < max_out)
        {
            out_pts[out_count++] = curr;
        }
        prev = curr;
        prev_d = curr_d;
        prev_in = curr_in;
    }
    return out_count;
}

// Compute the minimum visible camera-space Z of a single triangle (already in
// camera space: x=right, y=up, z=forward) clipped to [z >= min_z, |x| <= tan_x*z,
// |y| <= tan_y*z]. Updates io_best_z only if the visible polygon comes closer.
inline void psp_csn_track_cam_triangle(const PspCsnVec3& a, const PspCsnVec3& b, const PspCsnVec3& c,
                                       float tan_x, float tan_y, float min_z,
                                       float& io_best_z)
{
    if (a.z <= min_z && b.z <= min_z && c.z <= min_z) return;
    if (a.z >= io_best_z && b.z >= io_best_z && c.z >= io_best_z) return;

    // Quick outcode reject against the 4 side planes before full clipping.
    if (a.x < -tan_x * a.z && b.x < -tan_x * b.z && c.x < -tan_x * c.z) return;
    if (a.x >  tan_x * a.z && b.x >  tan_x * b.z && c.x >  tan_x * c.z) return;
    if (a.y < -tan_y * a.z && b.y < -tan_y * b.z && c.y < -tan_y * c.z) return;
    if (a.y >  tan_y * a.z && b.y >  tan_y * b.z && c.y >  tan_y * c.z) return;

    PspCsnVec3 buf0[10];
    PspCsnVec3 buf1[10];
    buf0[0] = a;
    buf0[1] = b;
    buf0[2] = c;
    int n = 3;

    // 1. Fixed near plane: z - min_z >= 0
    if (a.z < min_z || b.z < min_z || c.z < min_z)
    {
        n = psp_csn_clip_poly_plane(buf0, n, buf1, 10, 0.0f, 0.0f, 1.0f, -min_z);
        if (n < 3) return;
    }
    else
    {
        for (int i = 0; i < 3; ++i) buf1[i] = buf0[i];
    }

    // 2. Left:   x + tan_x * z >= 0
    n = psp_csn_clip_poly_plane(buf1, n, buf0, 10, 1.0f, 0.0f, tan_x, 0.0f);
    if (n < 3) return;
    // 3. Right: -x + tan_x * z >= 0
    n = psp_csn_clip_poly_plane(buf0, n, buf1, 10, -1.0f, 0.0f, tan_x, 0.0f);
    if (n < 3) return;
    // 4. Bottom: y + tan_y * z >= 0
    n = psp_csn_clip_poly_plane(buf1, n, buf0, 10, 0.0f, 1.0f, tan_y, 0.0f);
    if (n < 3) return;
    // 5. Top:   -y + tan_y * z >= 0
    n = psp_csn_clip_poly_plane(buf0, n, buf1, 10, 0.0f, -1.0f, tan_y, 0.0f);
    if (n < 3) return;

    float tri_min = io_best_z;
    for (int i = 0; i < n; ++i)
    {
        if (buf1[i].z < tri_min) tri_min = buf1[i].z;
    }
    if (tri_min < io_best_z)
    {
        io_best_z = tri_min;
    }
}

// Cutscene skinned models (e.g. B3_open Plankton at bind-pose center (39.97, 1.11, 0.76)
// and Robot Plankton at (-0.18, 80.95, 0.28)) often store bind-pose vertices far from the
// skeleton root while inverse-bind + hierarchy bone matrices place them in front of the camera.
// xCutscene_Render intentionally ignores iModelCull() and submits every active cutscene model,
// so coarse bind-pose sphere pre-culling and guard-band shortcuts must be skipped during
// cutscenes (exact bone-box and skinned-vertex frustum culling still run downstream).
inline bool psp_csn_allow_skin_bind_sphere_cull(bool cutscene_active)
{
    return !cutscene_active;
}

// Conservative frustum rejection for cutscene dynamic-morph (JDelta) skinned models
// whose bind-pose boundingSphere cannot be trusted and whose precomputed skin_bone_bounds
// were dropped on RpGeometryUnlock. Uses the live world-space bone joint positions with a
// generous padding radius so off-camera cutscene characters skip full CPU vertex skinning
// while characters with offset bind poses (e.g. B3_open Plankton) are never falsely culled.
inline bool psp_csn_bones_aabb_outside_planes(const PspCsnVec3* bone_world_pos, int num_bones,
                                              float pad,
                                              const float px[6], const float py[6],
                                              const float pz[6], const float pd[6])
{
    if (!bone_world_pos || num_bones <= 0 || !(pad >= 0.0f)) return false;
    float min_x = bone_world_pos[0].x;
    float min_y = bone_world_pos[0].y;
    float min_z = bone_world_pos[0].z;
    if (!(min_x == min_x && min_y == min_y && min_z == min_z) ||
        fabsf(min_x) > 1e6f || fabsf(min_y) > 1e6f || fabsf(min_z) > 1e6f)
        return false;
    float max_x = min_x;
    float max_y = min_y;
    float max_z = min_z;
    for (int i = 1; i < num_bones; ++i)
    {
        const float x = bone_world_pos[i].x;
        const float y = bone_world_pos[i].y;
        const float z = bone_world_pos[i].z;
        if (!(x == x && y == y && z == z) ||
            fabsf(x) > 1e6f || fabsf(y) > 1e6f || fabsf(z) > 1e6f)
            return false;
        if (x < min_x) min_x = x;
        if (x > max_x) max_x = x;
        if (y < min_y) min_y = y;
        if (y > max_y) max_y = y;
        if (z < min_z) min_z = z;
        if (z > max_z) max_z = z;
    }
    const float cx = 0.5f * (min_x + max_x);
    const float cy = 0.5f * (min_y + max_y);
    const float cz = 0.5f * (min_z + max_z);
    const float ex = 0.5f * (max_x - min_x) + pad;
    const float ey = 0.5f * (max_y - min_y) + pad;
    const float ez = 0.5f * (max_z - min_z) + pad;
    for (int p = 0; p < 6; ++p)
    {
        const float dist = px[p] * cx + py[p] * cy + pz[p] * cz + pd[p];
        const float rad = fabsf(px[p]) * ex + fabsf(py[p]) * ey + fabsf(pz[p]) * ez;
        if (dist + rad < 0.0f) return true;
    }
    return false;
}

#endif // BFBB_PSP_CSN_NEAR_H
