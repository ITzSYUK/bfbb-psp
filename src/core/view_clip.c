#include "view_clip.h"
#include <limits.h>
#include <math.h>
#include <string.h>

typedef char vertex_size_must_be_24[(sizeof(BfVertex) == 24) ? 1 : -1];

static float distance(const BfPlane *plane, const BfVertex *v)
{
    return plane->x * v->x + plane->y * v->y + plane->z * v->z + plane->d;
}
static void plane(BfPlane *p, float x, float y, float z, const float eye[3], float extra)
{
    p->x = x; p->y = y; p->z = z;
    p->d = extra - (x * eye[0] + y * eye[1] + z * eye[2]);
}
void bf_camera_planes(BfPlane out[6], const float eye[3], float yaw, float pitch,
                      float tan_x, float tan_y, float near_z, float far_z)
{
    float sy = sinf(yaw), cy = cosf(yaw), sp = sinf(pitch), cp = cosf(pitch);
    float basis[9]={cy,0,-sy,-sy*sp,cp,-cy*sp,sy*cp,sp,cy*cp};
    bf_camera_basis_planes(out,eye,basis,tan_x,tan_y,near_z,far_z);
}
void bf_camera_basis_planes(BfPlane out[6],const float eye[3],const float basis[9],
                            float tan_x,float tan_y,float near_z,float far_z)
{
    float fx=basis[6],fy=basis[7],fz=basis[8];
    float rx=-basis[0],ry=-basis[1],rz=-basis[2],ux=basis[3],uy=basis[4],uz=basis[5];
    plane(&out[0], fx, fy, fz, eye, -near_z);
    plane(&out[1], -fx, -fy, -fz, eye, far_z);
    plane(&out[2], rx + tan_x * fx, ry + tan_x * fy, rz + tan_x * fz, eye, 0);
    plane(&out[3], -rx + tan_x * fx, -ry + tan_x * fy, -rz + tan_x * fz, eye, 0);
    plane(&out[4], ux + tan_y * fx, uy + tan_y * fy, uz + tan_y * fz, eye, 0);
    plane(&out[5], -ux + tan_y * fx, -uy + tan_y * fy, -uz + tan_y * fz, eye, 0);
}
int bf_vertex_bounds(const BfVertex *vertices, size_t count, BfBounds *bounds)
{
    size_t i;
    if (!vertices || !bounds || !count) return -1;
    bounds->min[0] = bounds->max[0] = vertices[0].x;
    bounds->min[1] = bounds->max[1] = vertices[0].y;
    bounds->min[2] = bounds->max[2] = vertices[0].z;
    for (i = 0; i < count; ++i) {
        const BfVertex *v = vertices + i;
        if (!isfinite(v->x) || !isfinite(v->y) || !isfinite(v->z)) return -1;
        if (v->x < bounds->min[0]) bounds->min[0] = v->x;
        if (v->x > bounds->max[0]) bounds->max[0] = v->x;
        if (v->y < bounds->min[1]) bounds->min[1] = v->y;
        if (v->y > bounds->max[1]) bounds->max[1] = v->y;
        if (v->z < bounds->min[2]) bounds->min[2] = v->z;
        if (v->z > bounds->max[2]) bounds->max[2] = v->z;
    }
    return 0;
}
int bf_bounds_classify_mask(const BfPlane planes[6], const BfBounds *bounds, unsigned *out_mask)
{
    unsigned i, mask = 0;
    float cx = (bounds->min[0] + bounds->max[0]) * 0.5f;
    float cy = (bounds->min[1] + bounds->max[1]) * 0.5f;
    float cz = (bounds->min[2] + bounds->max[2]) * 0.5f;
    float ex = (bounds->max[0] - bounds->min[0]) * 0.5f;
    float ey = (bounds->max[1] - bounds->min[1]) * 0.5f;
    float ez = (bounds->max[2] - bounds->min[2]) * 0.5f;
    for (i = 0; i < 6; ++i) {
        const BfPlane *p = planes + i;
        float center = p->x * cx + p->y * cy + p->z * cz + p->d;
        float radius = fabsf(p->x) * ex + fabsf(p->y) * ey + fabsf(p->z) * ez;
        if (center + radius < 0) {
            if (out_mask) *out_mask = 0;
            return -1;
        }
        if (center - radius < 0) mask |= (1u << i);
    }
    if (out_mask) *out_mask = mask;
    return mask ? 0 : 1;
}
int bf_bounds_classify(const BfPlane planes[6], const BfBounds *bounds)
{
    return bf_bounds_classify_mask(planes, bounds, NULL);
}
static inline unsigned code_masked(const BfPlane planes[6], unsigned plane_mask, const BfVertex *v)
{
    unsigned result = 0;
    const float vx = v->x, vy = v->y, vz = v->z;
    if (plane_mask == 1u) {
        return (planes[0].x * vx + planes[0].y * vy + planes[0].z * vz + planes[0].d < 0.0f) ? 1u : 0u;
    }
    if ((plane_mask & 1u)  && planes[0].x * vx + planes[0].y * vy + planes[0].z * vz + planes[0].d < 0.0f) result |= 1u;
    if ((plane_mask & 2u)  && planes[1].x * vx + planes[1].y * vy + planes[1].z * vz + planes[1].d < 0.0f) result |= 2u;
    if ((plane_mask & 4u)  && planes[2].x * vx + planes[2].y * vy + planes[2].z * vz + planes[2].d < 0.0f) result |= 4u;
    if ((plane_mask & 8u)  && planes[3].x * vx + planes[3].y * vy + planes[3].z * vz + planes[3].d < 0.0f) result |= 8u;
    if ((plane_mask & 16u) && planes[4].x * vx + planes[4].y * vy + planes[4].z * vz + planes[4].d < 0.0f) result |= 16u;
    if ((plane_mask & 32u) && planes[5].x * vx + planes[5].y * vy + planes[5].z * vz + planes[5].d < 0.0f) result |= 32u;
    return result;
}
static inline BfVertex interpolate(const BfVertex *a, const BfVertex *b, float t)
{
    BfVertex result;
    unsigned w, inv_w;
    uint32_t ca, cb, r, g, bl, al;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    result.u = a->u + (b->u - a->u) * t;
    result.v = a->v + (b->v - a->v) * t;
    result.x = a->x + (b->x - a->x) * t;
    result.y = a->y + (b->y - a->y) * t;
    result.z = a->z + (b->z - a->z) * t;
    ca = a->color;
    cb = b->color;
    if (ca == cb) {
        result.color = ca;
        return result;
    }
    w = (unsigned)(t * 256.0f + 0.5f);
    if (w > 256u) w = 256u;
    inv_w = 256u - w;
    r  = (((ca & 0xFFu) * inv_w + (cb & 0xFFu) * w + 128u) >> 8);
    g  = ((((ca >> 8) & 0xFFu) * inv_w + ((cb >> 8) & 0xFFu) * w + 128u) >> 8);
    bl = ((((ca >> 16) & 0xFFu) * inv_w + ((cb >> 16) & 0xFFu) * w + 128u) >> 8);
    al = ((((ca >> 24) & 0xFFu) * inv_w + ((cb >> 24) & 0xFFu) * w + 128u) >> 8);
    if (r > 255u) r = 255u;
    if (g > 255u) g = 255u;
    if (bl > 255u) bl = 255u;
    if (al > 255u) al = 255u;
    result.color = r | (g << 8) | (bl << 16) | (al << 24);
    return result;
}
static inline int same_position(const BfVertex *a, const BfVertex *b)
{
    return a->x == b->x && a->y == b->y && a->z == b->z;
}
static inline int append(BfVertex output[12], int count, BfVertex v)
{
    if (count && same_position(output + count - 1, &v)) return count;
    if (count >= 12) return -1;
    output[count] = v;
    return count + 1;
}
static int polygon(const BfPlane *p, const BfVertex *input, int count, BfVertex output[12])
{
    BfVertex previous = input[count - 1];
    float pd = distance(p, &previous);
    int i, n = 0;
    for (i = 0; i < count; ++i) {
        BfVertex current = input[i];
        float cd = distance(p, &current);
        if ((pd < 0) != (cd < 0)) {
            float denominator = pd - cd;
            BfVertex v;
            if (!isfinite(denominator) || denominator == 0) return -1;
            /* Shared edges use the same arithmetic direction to avoid tiny cracks. */
            if (previous.x > current.x || (previous.x == current.x && previous.y > current.y) ||
                (previous.x == current.x && previous.y == current.y && previous.z > current.z))
                v = interpolate(&current, &previous, cd / (cd - pd));
            else v = interpolate(&previous, &current, pd / denominator);
            n = append(output, n, v);
            if (n < 0) return -1;
        }
        if (cd >= 0) {
            n = append(output, n, current);
            if (n < 0) return -1;
        }
        previous = current; pd = cd;
    }
    if (n > 1 && same_position(output, output + n - 1)) --n;
    return n;
}
int bf_clip_triangles_masked(const BfPlane planes[6], unsigned plane_mask,
                             const BfVertex *vertices, size_t count,
                             BfVertex *output, size_t capacity, BfClipStats *stats)
{
    size_t i, used = 0;
    BfClipStats local = {0, 0, 0};
    if (!planes || !vertices || !output || count % 3 || capacity > INT_MAX) return -1;
    plane_mask &= 0x3Fu;
    if (!plane_mask) {
        if (capacity < count) return -1;
        memcpy(output, vertices, count * sizeof(BfVertex));
        local.source = (unsigned)(count / 3);
        if (stats) *stats = local;
        return (int)count;
    }
    if ((plane_mask & (plane_mask - 1u)) == 0u) {
        /* Single-plane fast path (most common: near plane bit 0). */
        unsigned pi = 0;
        while (((plane_mask >> pi) & 1u) == 0u) ++pi;
        const BfPlane *pl = planes + pi;
        const float px = pl->x, py = pl->y, pz = pl->z, pd = pl->d;
        for (i = 0; i < count; i += 3) {
            const BfVertex *v0 = vertices + i;
            const BfVertex *v1 = vertices + i + 1;
            const BfVertex *v2 = vertices + i + 2;
            float d0 = px * v0->x + py * v0->y + pz * v0->z + pd;
            float d1 = px * v1->x + py * v1->y + pz * v1->z + pd;
            float d2 = px * v2->x + py * v2->y + pz * v2->z + pd;
            unsigned out0 = d0 < 0.0f;
            unsigned out1 = d1 < 0.0f;
            unsigned out2 = d2 < 0.0f;
            ++local.source;
            if (out0 & out1 & out2) { ++local.rejected; continue; }
            if (!(out0 | out1 | out2)) {
                if (capacity - used < 3) return -1;
                output[used + 0] = *v0;
                output[used + 1] = *v1;
                output[used + 2] = *v2;
                used += 3;
            } else {
                BfVertex poly[12];
                int n;
                ++local.clipped;
                n = polygon(pl, v0, 3, poly);
                if (n < 0) return -1;
                if (n < 3) { ++local.rejected; continue; }
                if (n > 9 || capacity - used < (size_t)(n - 2) * 3) return -1;
                for (n = n - 1; n > 1; --n) {
                    output[used++] = poly[0];
                    output[used++] = poly[n - 1];
                    output[used++] = poly[n];
                }
            }
        }
        if (stats) *stats = local;
        return (int)used;
    }
    for (i = 0; i < count; i += 3) {
        unsigned a = code_masked(planes, plane_mask, vertices + i);
        unsigned b = code_masked(planes, plane_mask, vertices + i + 1);
        unsigned c = code_masked(planes, plane_mask, vertices + i + 2);
        unsigned clip_mask;
        ++local.source;
        if (a & b & c) { ++local.rejected; continue; }
        clip_mask = a | b | c;
        if (!clip_mask) {
            if (capacity - used < 3) return -1;
            output[used + 0] = vertices[i + 0];
            output[used + 1] = vertices[i + 1];
            output[used + 2] = vertices[i + 2];
            used += 3;
        } else {
            BfVertex buffers[2][12];
            int n = 3, side = 0;
            unsigned p;
            ++local.clipped;
            buffers[0][0] = vertices[i + 0];
            buffers[0][1] = vertices[i + 1];
            buffers[0][2] = vertices[i + 2];
            for (p = 0; p < 6 && n >= 3; ++p) {
                if (!(clip_mask & (1u << p))) continue;
                n = polygon(planes + p, buffers[side], n, buffers[side ^ 1]);
                if (n < 0) return -1;
                side ^= 1;
            }
            if (n < 3) { ++local.rejected; continue; }
            if (n > 9 || capacity - used < (size_t)(n - 2) * 3) return -1;
            for (n = n - 1; n > 1; --n) {
                output[used++] = buffers[side][0];
                output[used++] = buffers[side][n - 1];
                output[used++] = buffers[side][n];
            }
        }
    }
    if (stats) *stats = local;
    return (int)used;
}
int bf_clip_triangles(const BfPlane planes[6], const BfVertex *vertices, size_t count,
                      BfVertex *output, size_t capacity, BfClipStats *stats)
{
    return bf_clip_triangles_masked(planes, 0x3Fu, vertices, count, output, capacity, stats);
}
