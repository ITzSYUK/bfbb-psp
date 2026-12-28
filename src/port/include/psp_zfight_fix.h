#ifndef BFBB_PSP_ZFIGHT_FIX_H
#define BFBB_PSP_ZFIGHT_FIX_H

#include "psp_static_geometry.h"
#include <math.h>
#include <stdint.h>
#include <string.h>

// Pull thin wall-mounted museum paintings (0.4 mm .. 4 cm off building_chum_7 in RB02),
// flush snow-edge transition strips (ground_day_edgetrans at d=0.000m on rock_sand_mtn_purple
// in SM01..SM04), and Sand Mountain slide decals (sm_start_line at d=0.6cm on sand_jfflds,
// rockcrked3_rock3_trans transition strips) forward by +8 reversed 16-bit depth units
// so they never Z-fight at medium/far range.
inline unsigned int psp_wall_decal_depth_offset(const char* tex_name, bool ztest, bool zwrite)
{
    if (!tex_name || !ztest || !zwrite) return 0u;
    if (tex_name[0] == 'r' &&
        (strncmp(tex_name, "rb02_painting", 13) == 0 ||
         strcmp(tex_name, "rockcrked3_rock3_trans") == 0))
        return 8u;
    if (tex_name[0] == 'g' && strcmp(tex_name, "ground_day_edgetrans") == 0)
        return 8u;
    if (tex_name[0] == 's' && strcmp(tex_name, "sm_start_line") == 0)
        return 8u;
    return 0u;
}

// Compute a safe gameplay near clip plane for PSP's 16-bit Z-buffer based on
// camera-to-player distance. Raising near_z from 0.35m to 0.60m (ordinary worlds)
// or 0.75m (open slide courses) when the camera is well behind the player improves
// 16-bit Z resolution at 20..120m by 1.71x..2.14x while dropping back smoothly to
// 0.35m whenever the camera pulls close to SpongeBob/Patrick/Sandy or detaches far
// away (e.g. Cruise Bubble / scripted camera).
inline float psp_gameplay_near_z(float cam_near, float cam_player_dist, bool is_slide_scene)
{
    const float base = (cam_near > 0.35f) ? cam_near : 0.35f;
    if (!(cam_player_dist > 2.4f)) return base;

    const float cap = is_slide_scene ? 0.75f : 0.60f;
    const float full_dist = is_slide_scene ? 4.0f : 3.6f;

    float target;
    if (cam_player_dist > 18.0f)
    {
        // Detached camera (e.g. Cruise Bubble missile ~1.5m ahead of camera): stay conservative.
        target = 0.45f;
    }
    else if (cam_player_dist >= full_dist)
    {
        target = cap;
    }
    else
    {
        const float t = (cam_player_dist - 2.4f) / (full_dist - 2.4f);
        target = 0.35f + (cap - 0.35f) * t;
    }
    return (base > target) ? base : target;
}

// Pull frozen goo/water ice overlay triangles forward by +8 reversed 16-bit depth units.
// Combined with matching the base atomic's GE matrix path (world_model for identity meshes)
// and disabling Z-write on the overlay, this eliminates Z-fighting on both horizontal lakes
// (where the GC +0.02m Y lift falls below 1 LSB of PSP 16-bit Z / 24-bit GE quantization)
// and vertical/sloped waterfalls (where +Y shifts in-plane with 0 normal separation).
inline unsigned int psp_goo_ice_depth_offset(bool ztest)
{
    return ztest ? 8u : 0u;
}

inline bool psp_is_duplicate_face_sign_texture(const char* tex_name)
{
    return tex_name && tex_name[0] == 's' && strcmp(tex_name, "sign_gl") == 0;
}

inline void psp_zfight_read_xyz(const uint8_t* vbase, uint32_t stride, uint32_t idx,
                                float& x, float& y, float& z)
{
    const uint8_t* vp = vbase + (size_t)idx * stride;
    const float* p = (const float*)(vp + (stride == sizeof(PspGuVertex24) ? 12u : 16u));
    x = p[0];
    y = p[1];
    z = p[2];
}

inline void psp_zfight_write_z(uint8_t* vbase, uint32_t stride, uint32_t idx, float z)
{
    uint8_t* vp = vbase + (size_t)idx * stride;
    float* p = (float*)(vp + (stride == sizeof(PspGuVertex24) ? 12u : 16u));
    p[2] = z;
}

// Collapse occluded inner duplicate signboard faces (1..4.5 cm behind the outer face
// on the exact same side in sign_goo_lagoon / LOD1 / LOD2) and ensure the remaining
// front/back board faces stay well separated inside the bamboo frame for PSP 16-bit Z.
// Returns the number of collapsed duplicate triangles.
inline uint32_t psp_fix_shadowed_coplanar_sign_faces(PspGuGeomData* gu, uint32_t gu_size)
{
    if (!gu || !psp_gu_is_float_geom(gu)) return 0u;
    const uint32_t stride = gu->vertex_stride;
    if (stride != sizeof(PspGuVertex24) && stride != sizeof(PspGuVertex28)) return 0u;
    const uint32_t table_end = (uint32_t)sizeof(PspGuGeomData) + gu->mesh_count * (uint32_t)sizeof(PspGuMeshEntry);
    if (table_end > gu_size) return 0u;

    uint8_t* base = (uint8_t*)gu;
    const PspGuMeshEntry* entries = (const PspGuMeshEntry*)(base + sizeof(PspGuGeomData));

    bool has_pos = false;
    bool has_neg = false;
    float max_pos_z = -1e9f;
    float min_neg_z = 1e9f;

    // Pass 1: find outermost +Z and -Z large flat signboard faces across all meshes.
    for (uint32_t mi = 0; mi < gu->mesh_count; ++mi)
    {
        const PspGuMeshEntry& e = entries[mi];
        if (e.vertex_count < 3u) continue;
        const uint32_t uniq = psp_gu_unique_vertices(e);
        const uint32_t stored = psp_gu_stored_vertices(e);
        if (e.vertex_offset < table_end || e.vertex_offset > gu_size ||
            stored > (gu_size - e.vertex_offset) / stride)
            continue;
        const uint16_t* indices = NULL;
        if (uniq > 0u)
        {
            const uint32_t ioff = psp_gu_index_offset_stride(e, stride);
            if (ioff > gu_size || e.vertex_count > (gu_size - ioff) / sizeof(uint16_t))
                continue;
            indices = (const uint16_t*)(base + ioff);
        }
        const uint8_t* vbase = base + e.vertex_offset;
        const uint32_t n_tris = e.vertex_count / 3u;
        for (uint32_t ti = 0; ti < n_tris; ++ti)
        {
            const uint32_t i0 = indices ? (uint32_t)indices[ti * 3u + 0u] : (ti * 3u + 0u);
            const uint32_t i1 = indices ? (uint32_t)indices[ti * 3u + 1u] : (ti * 3u + 1u);
            const uint32_t i2 = indices ? (uint32_t)indices[ti * 3u + 2u] : (ti * 3u + 2u);
            if (i0 >= stored || i1 >= stored || i2 >= stored) continue;
            float x0, y0, z0, x1, y1, z1, x2, y2, z2;
            psp_zfight_read_xyz(vbase, stride, i0, x0, y0, z0);
            psp_zfight_read_xyz(vbase, stride, i1, x1, y1, z1);
            psp_zfight_read_xyz(vbase, stride, i2, x2, y2, z2);
            if (fabsf(z0 - z1) > 0.02f || fabsf(z0 - z2) > 0.02f) continue;
            float xmin = x0 < x1 ? (x0 < x2 ? x0 : x2) : (x1 < x2 ? x1 : x2);
            float xmax = x0 > x1 ? (x0 > x2 ? x0 : x2) : (x1 > x2 ? x1 : x2);
            if (xmax - xmin < 2.0f) continue;
            const float ax = x1 - x0, ay = y1 - y0, az = z1 - z0;
            const float bx = x2 - x0, by = y2 - y0, bz = z2 - z0;
            const float nx = ay * bz - az * by;
            const float ny = az * bx - ax * bz;
            const float nz = ax * by - ay * bx;
            const float len = sqrtf(nx * nx + ny * ny + nz * nz);
            if (len < 4.0f) continue; // area = 0.5 * len > 2.0
            const float cz = (z0 + z1 + z2) * (1.0f / 3.0f);
            if (nz > 0.9f * len)
            {
                if (!has_pos || cz > max_pos_z) { max_pos_z = cz; has_pos = true; }
            }
            else if (nz < -0.9f * len)
            {
                if (!has_neg || cz < min_neg_z) { min_neg_z = cz; has_neg = true; }
            }
        }
    }

    if (!has_pos && !has_neg) return 0u;

    const bool widen = has_pos && has_neg && (max_pos_z - min_neg_z < 0.14f);
    const float target_pos_z = (max_pos_z < 0.105f) ? 0.105f : max_pos_z;
    const float target_neg_z = (min_neg_z > -0.038f) ? -0.038f : min_neg_z;

    uint32_t collapsed = 0u;
    // Pass 2: collapse occluded same-side duplicates and widen outer faces within frame.
    for (uint32_t mi = 0; mi < gu->mesh_count; ++mi)
    {
        const PspGuMeshEntry& e = entries[mi];
        if (e.vertex_count < 3u) continue;
        const uint32_t uniq = psp_gu_unique_vertices(e);
        const uint32_t stored = psp_gu_stored_vertices(e);
        if (e.vertex_offset < table_end || e.vertex_offset > gu_size ||
            stored > (gu_size - e.vertex_offset) / stride)
            continue;
        uint16_t* indices = NULL;
        if (uniq > 0u)
        {
            const uint32_t ioff = psp_gu_index_offset_stride(e, stride);
            if (ioff > gu_size || e.vertex_count > (gu_size - ioff) / sizeof(uint16_t))
                continue;
            indices = (uint16_t*)(base + ioff);
        }
        uint8_t* vbase = base + e.vertex_offset;
        const uint32_t n_tris = e.vertex_count / 3u;
        for (uint32_t ti = 0; ti < n_tris; ++ti)
        {
            const uint32_t i0 = indices ? (uint32_t)indices[ti * 3u + 0u] : (ti * 3u + 0u);
            const uint32_t i1 = indices ? (uint32_t)indices[ti * 3u + 1u] : (ti * 3u + 1u);
            const uint32_t i2 = indices ? (uint32_t)indices[ti * 3u + 2u] : (ti * 3u + 2u);
            if (i0 >= stored || i1 >= stored || i2 >= stored) continue;
            float x0, y0, z0, x1, y1, z1, x2, y2, z2;
            psp_zfight_read_xyz(vbase, stride, i0, x0, y0, z0);
            psp_zfight_read_xyz(vbase, stride, i1, x1, y1, z1);
            psp_zfight_read_xyz(vbase, stride, i2, x2, y2, z2);
            if (fabsf(z0 - z1) > 0.02f || fabsf(z0 - z2) > 0.02f) continue;
            float xmin = x0 < x1 ? (x0 < x2 ? x0 : x2) : (x1 < x2 ? x1 : x2);
            float xmax = x0 > x1 ? (x0 > x2 ? x0 : x2) : (x1 > x2 ? x1 : x2);
            if (xmax - xmin < 2.0f) continue;
            const float ax = x1 - x0, ay = y1 - y0, az = z1 - z0;
            const float bx = x2 - x0, by = y2 - y0, bz = z2 - z0;
            const float nx = ay * bz - az * by;
            const float ny = az * bx - ax * bz;
            const float nz = ax * by - ay * bx;
            const float len = sqrtf(nx * nx + ny * ny + nz * nz);
            if (len < 4.0f) continue;
            const float cz = (z0 + z1 + z2) * (1.0f / 3.0f);

            const bool shadowed_pos = has_pos && (nz > 0.9f * len) &&
                                      (cz < max_pos_z - 0.002f) && (cz > max_pos_z - 0.08f);
            const bool shadowed_neg = has_neg && (nz < -0.9f * len) &&
                                      (cz > min_neg_z + 0.002f) && (cz < min_neg_z + 0.08f);
            if (shadowed_pos || shadowed_neg)
            {
                if (indices)
                {
                    indices[ti * 3u + 1u] = indices[ti * 3u + 0u];
                    indices[ti * 3u + 2u] = indices[ti * 3u + 0u];
                }
                else
                {
                    memcpy(vbase + (size_t)i1 * stride, vbase + (size_t)i0 * stride, stride);
                    memcpy(vbase + (size_t)i2 * stride, vbase + (size_t)i0 * stride, stride);
                }
                ++collapsed;
            }
            else if (widen && !indices)
            {
                if (has_pos && (nz > 0.9f * len) && fabsf(cz - max_pos_z) < 0.005f)
                {
                    psp_zfight_write_z(vbase, stride, i0, target_pos_z);
                    psp_zfight_write_z(vbase, stride, i1, target_pos_z);
                    psp_zfight_write_z(vbase, stride, i2, target_pos_z);
                }
                else if (has_neg && (nz < -0.9f * len) && fabsf(cz - min_neg_z) < 0.005f)
                {
                    psp_zfight_write_z(vbase, stride, i0, target_neg_z);
                    psp_zfight_write_z(vbase, stride, i1, target_neg_z);
                    psp_zfight_write_z(vbase, stride, i2, target_neg_z);
                }
            }
        }
    }
    return collapsed;
}

#endif
