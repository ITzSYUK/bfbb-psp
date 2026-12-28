#ifndef BFBB_PSP_CAM_REL_H
#define BFBB_PSP_CAM_REL_H

#include <math.h>
#include <stddef.h>

// Camera-relative (floating-origin) transform helpers for PSP GE 24-bit float hygiene.
// PSP GE truncates matrix entries and internal T&L math to 24-bit float (15-bit mantissa).
// Uploading world-space translation (~50-300 m) separately in GU_MODEL and -cam_pos in GU_VIEW
// causes +/-1..8 mm depth cancellation on close-up character faces (eyelids/lips vs eyes/mouth),
// invisible in 32-bit-float PPSSPP. Keeping GU_VIEW at (0,0,0) and subtracting cam_pos in
// 32-bit float on CPU reduces close-up GE ULP to ~0.015 mm.

// Snap a static world JSP atomic's centroid to a 64m sector grid anchor.
// Adjacent JSP chunks inside the same 64m cell share the exact same anchor (zero seams,
// zero extra GE matrix switches within the sector) while shrinking vertex magnitudes and
// GU_MODEL translation from up to ~700m (SM03/HB00/RB03/B303, 15.6mm GE step) to ~0..64m
// (0.5..2mm GE step), eliminating 24-bit GE Z-fighting on far-from-origin worlds.
inline bool psp_world_anchor_snap64(float cx, float cy, float cz,
                                    float& ax, float& ay, float& az)
{
    ax = floorf((cx + 32.0f) * (1.0f / 64.0f)) * 64.0f;
    ay = floorf((cy + 32.0f) * (1.0f / 64.0f)) * 64.0f;
    az = floorf((cz + 32.0f) * (1.0f / 64.0f)) * 64.0f;
    return (fabsf(ax) >= 64.0f) || (fabsf(ay) >= 64.0f) || (fabsf(az) >= 64.0f);
}

// Decide whether the scene-wide unified 64m JSP world anchor should rebase to the
// camera's current 64m grid cell. All identity PSP1 v5 JSP atomics in the active scene
// share this single anchor simultaneously so adjacent ground meshes quantize bit-identically
// in 24-bit PSP GE float (zero 1px crack seams), while keeping |cam - anchor| <= 80m
// (<= 32m immediately after rebase) for ~0.5..2mm GE depth precision on all 52 worlds.
inline bool psp_scene_anchor_needs_rebase(float cam_x, float cam_y, float cam_z,
                                          float cur_ax, float cur_ay, float cur_az,
                                          bool initialized,
                                          float& new_ax, float& new_ay, float& new_az)
{
    const float limit = initialized ? 80.0f : 32.0f;
    if (fabsf(cam_x - cur_ax) <= limit &&
        fabsf(cam_y - cur_ay) <= limit &&
        fabsf(cam_z - cur_az) <= limit)
    {
        new_ax = cur_ax;
        new_ay = cur_ay;
        new_az = cur_az;
        return false;
    }
    new_ax = floorf((cam_x + 32.0f) * (1.0f / 64.0f)) * 64.0f;
    new_ay = floorf((cam_y + 32.0f) * (1.0f / 64.0f)) * 64.0f;
    new_az = floorf((cam_z + 32.0f) * (1.0f / 64.0f)) * 64.0f;
    return (new_ax != cur_ax) || (new_ay != cur_ay) || (new_az != cur_az);
}

template <typename Mat4, typename Vec3>
inline void psp_make_world_anchor_mat(const Vec3& cam_pos,
                                      float ax, float ay, float az,
                                      Mat4& dst)
{
    dst.x.x = 1.0f; dst.x.y = 0.0f; dst.x.z = 0.0f; dst.x.w = 0.0f;
    dst.y.x = 0.0f; dst.y.y = 1.0f; dst.y.z = 0.0f; dst.y.w = 0.0f;
    dst.z.x = 0.0f; dst.z.y = 0.0f; dst.z.z = 1.0f; dst.z.w = 0.0f;
    dst.w.x = ax - cam_pos.x;
    dst.w.y = ay - cam_pos.y;
    dst.w.z = az - cam_pos.z;
    dst.w.w = 1.0f;
}

template <typename Plane>
inline void psp_shift_plane_by_anchor(const Plane& src,
                                      float ax, float ay, float az,
                                      Plane& dst)
{
    dst = src;
    dst.d = src.d + src.x * ax + src.y * ay + src.z * az;
}

template <typename Mat4, typename RwMat, typename Vec3>
inline void psp_rwmat_to_cam_rel(const RwMat& src, const Vec3& cam_pos, Mat4& dst)
{
    dst.x.x = src.right.x; dst.x.y = src.right.y; dst.x.z = src.right.z; dst.x.w = 0.0f;
    dst.y.x = src.up.x;    dst.y.y = src.up.y;    dst.y.z = src.up.z;    dst.y.w = 0.0f;
    dst.z.x = src.at.x;    dst.z.y = src.at.y;    dst.z.z = src.at.z;    dst.z.w = 0.0f;
    dst.w.x = src.pos.x - cam_pos.x;
    dst.w.y = src.pos.y - cam_pos.y;
    dst.w.z = src.pos.z - cam_pos.z;
    dst.w.w = 1.0f;
}

template <typename Mat4, typename Vec3>
inline void psp_make_world_origin_mat(const Vec3& cam_pos, Mat4& dst)
{
    dst.x.x = 1.0f; dst.x.y = 0.0f; dst.x.z = 0.0f; dst.x.w = 0.0f;
    dst.y.x = 0.0f; dst.y.y = 1.0f; dst.y.z = 0.0f; dst.y.w = 0.0f;
    dst.z.x = 0.0f; dst.z.y = 0.0f; dst.z.z = 1.0f; dst.z.w = 0.0f;
    dst.w.x = -cam_pos.x;
    dst.w.y = -cam_pos.y;
    dst.w.z = -cam_pos.z;
    dst.w.w = 1.0f;
}

template <typename Vertex, typename Vec3>
inline void psp_shift_verts_cam_rel(Vertex* verts, size_t count, const Vec3& cam_pos)
{
    const float cx = cam_pos.x;
    const float cy = cam_pos.y;
    const float cz = cam_pos.z;
    for (size_t i = 0; i < count; ++i)
    {
        verts[i].x -= cx;
        verts[i].y -= cy;
        verts[i].z -= cz;
    }
}

template <typename Vertex, typename Vec3>
inline void psp_copy_verts_cam_rel(Vertex* dst, const Vertex* src, size_t count, const Vec3& cam_pos)
{
    const float cx = cam_pos.x;
    const float cy = cam_pos.y;
    const float cz = cam_pos.z;
    for (size_t i = 0; i < count; ++i)
    {
        Vertex v = src[i];
        v.x -= cx;
        v.y -= cy;
        v.z -= cz;
        dst[i] = v;
    }
}

#endif // BFBB_PSP_CAM_REL_H
