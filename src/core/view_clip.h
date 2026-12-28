#ifndef BFBB_VIEW_CLIP_H
#define BFBB_VIEW_CLIP_H
#include <stddef.h>
#include <stdint.h>

typedef struct { float u, v; uint32_t color; float x, y, z; } BfVertex;
typedef struct { float x, y, z, d; } BfPlane;
typedef struct { float min[3], max[3]; } BfBounds;
typedef struct { unsigned source, clipped, rejected; } BfClipStats;
/* The caller owns the output buffer until the GPU has finished reading it. */
void bf_camera_planes(BfPlane out[6], const float eye[3], float yaw, float pitch,
                      float tan_x, float tan_y, float near_z, float far_z);
/* Orthonormal RW basis: right/up/forward, including camera roll. */
void bf_camera_basis_planes(BfPlane out[6],const float eye[3],const float basis[9],
                            float tan_x,float tan_y,float near_z,float far_z);
int bf_vertex_bounds(const BfVertex *vertices, size_t count, BfBounds *bounds);
/* -1: outside, 0: intersects, 1: inside. */
int bf_bounds_classify(const BfPlane planes[6], const BfBounds *bounds);
/* Same as bf_bounds_classify, also writes 6-bit mask of intersected planes when returning 0. */
int bf_bounds_classify_mask(const BfPlane planes[6], const BfBounds *bounds, unsigned *out_mask);
/* Returns a triangle-list vertex count or -1 on insufficient space/invalid input. */
int bf_clip_triangles(const BfPlane planes[6], const BfVertex *vertices, size_t count,
                      BfVertex *output, size_t capacity, BfClipStats *stats);
/* Clip triangles testing only planes present in plane_mask (bits 0..5). */
int bf_clip_triangles_masked(const BfPlane planes[6], unsigned plane_mask,
                             const BfVertex *vertices, size_t count,
                             BfVertex *output, size_t capacity, BfClipStats *stats);
#endif
